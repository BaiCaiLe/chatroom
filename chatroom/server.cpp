#include "common.h"
#include "globals.h"
#include "client_manager.h"
#include "room_manager.h"
#include "command_handler.h"
#include <sys/select.h>
#include <arpa/inet.h>
#include "json.hpp"
#include <iostream>
#include <signal.h>
#include <fcntl.h>
#include <vector>

using json = nlohmann::json;

void handle_error(int val, const char *msg) {
    if (val < 0) {
        perror(msg);
        exit(EXIT_FAILURE);
    }
}

void signal_handler(int sig) {
    if (sig == SIGINT || sig == SIGTERM) {
        std::cout << "\n[系统] 收到退出信号，保存状态..." << std::endl;
        save_users();
        save_rooms();
        exit(0);
    }
}

// 设置 fd 为非阻塞模式：即使出现极小概率的时序错位（某 fd 在本轮 select
// 之后、真正 recv 之前其实已经没有新数据了），recv 也只会返回
// EWOULDBLOCK/EAGAIN，而不会把整个单线程服务器阻塞死。
// 这是配合下面"合并循环"修复方案的第二道保险。
static void set_nonblocking(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) {
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
}

// 关闭并彻底清理一个已认证连接（fd <-> uid 映射、房间成员、持久化状态）
static void cleanup_authed_fd(int fd, int uid) {
    close(fd);
    fd_to_uid.erase(fd);
    uid_to_fd.erase(uid);
    auto client_it = clients.find(uid);
    if (client_it != clients.end()) {
        client_it->second.state = WAITING_FOR_USERNAME;
        client_it->second.recv_buffer.clear();
    }
    for (auto &room_pair : rooms) {
        room_pair.second.members_uid.erase(uid);
    }
}

// 处理一个未认证连接的一行输入（认证逻辑）。
// 返回 true 表示该 fd 已经被关闭，调用方不应再访问 pending_buffers[fd]。
static bool process_auth_line(int fd, const std::string &line) {
    try {
        json j = json::parse(line);
        std::string type = j.value("type", "");
        if (type != "auth") {
            send(fd, "ERR 请先认证\n", 20, 0);
            close(fd);
            pending_buffers.erase(fd);
            return true;
        }

        std::string username = j.value("username", "");
        std::string password = j.value("password", "");

        if (!is_valid_username(username) || !is_valid_password(password)) {
            send(fd, "ERR 用户名或密码格式不合法\n", 25, 0);
            close(fd);
            pending_buffers.erase(fd);
            return true;
        }

        auto name_it = name_to_uid.find(username);
        if (name_it == name_to_uid.end()) {
            send(fd, "ERR 用户名不存在\n", 20, 0);
            close(fd);
            pending_buffers.erase(fd);
            return true;
        }

        int uid = name_it->second;
        auto client_it = clients.find(uid);
        if (client_it == clients.end()) {
            send(fd, "ERR 数据异常\n", 20, 0);
            close(fd);
            pending_buffers.erase(fd);
            return true;
        }

        Client &user = client_it->second;
        if (user.password != password) {
            send(fd, "ERR 密码错误\n", 20, 0);
            close(fd);
            pending_buffers.erase(fd);
            return true;
        }

        // ===== 认证成功，转移会话 =====
        // 顶号：如果该用户已在别处登录，关闭旧连接
        auto old_fd_it = uid_to_fd.find(uid);
        if (old_fd_it != uid_to_fd.end() && old_fd_it->second != fd) {
            close(old_fd_it->second);
            fd_to_uid.erase(old_fd_it->second);
        }

        uid_to_fd[uid] = fd;
        fd_to_uid[fd] = uid;

        user.state = CONNECTED;
        user.recv_buffer.clear();

        int room_id = user.current_room_id;
        if (rooms.find(room_id) == rooms.end()) {
            room_id = defaultRoomId;
            user.current_room_id = defaultRoomId;
        }
        rooms[room_id].members_uid.insert(uid);

        std::string join_msg = ">>> " + user.name + " 回到了房间 <<<\n";
        broadcast_to_room(room_id, join_msg, uid);

        std::string msg = "欢迎回到 " + rooms[room_id].name + "\n";
        send(fd, msg.c_str(), msg.size(), 0);

        pending_buffers.erase(fd);
        printf("用户 %s (UID=%d) 登录，fd=%d\n", user.name.c_str(), uid, fd);
        return false; // fd 没有被关闭，只是从 pending 转移到了已认证表

    } catch (const std::exception &e) {
        send(fd, "ERR 数据格式错误\n", 20, 0);
        close(fd);
        pending_buffers.erase(fd);
        return true;
    }
}

int main() {
    signal(SIGINT, signal_handler);
    signal(SIGTERM, signal_handler);
    signal(SIGPIPE, SIG_IGN);

    struct sockaddr_in server_addr, client_addr;
    socklen_t client_len = sizeof(client_addr);

    int serverfd = socket(AF_INET, SOCK_STREAM, 0);
    handle_error(serverfd, "socket");

    int opt = 1;
    setsockopt(serverfd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    memset(&server_addr, 0, sizeof(server_addr));
    server_addr.sin_family = AF_INET;
    server_addr.sin_port = htons(8009);
    server_addr.sin_addr.s_addr = INADDR_ANY;

    handle_error(bind(serverfd, (struct sockaddr*)&server_addr, sizeof(server_addr)), "bind");
    handle_error(listen(serverfd, 5), "listen");

    printf("聊天室服务器启动，端口 8009，等待连接...\n");

    init_commands();
    load_users();
    load_rooms();
    if (rooms.empty()) {
        init_default_room();
        save_rooms();
    }

    fd_set read_fds;
    int max_fd;

    while (1) {
        FD_ZERO(&read_fds);
        FD_SET(serverfd, &read_fds);
        max_fd = serverfd;

        // 收集本轮要监听的所有 fd（未认证 + 已认证），方便下面只遍历一次，
        // 而不是像之前那样分两个先后循环。
        std::vector<int> watch_fds;
        watch_fds.reserve(pending_buffers.size() + uid_to_fd.size());

        for (auto &pair : pending_buffers) {
            int fd = pair.first;
            FD_SET(fd, &read_fds);
            if (fd > max_fd) max_fd = fd;
            watch_fds.push_back(fd);
        }
        for (auto &pair : uid_to_fd) {
            int fd = pair.second;
            FD_SET(fd, &read_fds);
            if (fd > max_fd) max_fd = fd;
            watch_fds.push_back(fd);
        }

        int activity = select(max_fd + 1, &read_fds, NULL, NULL, NULL);
        if (activity < 0) {
            if (errno == EINTR) continue;
            perror("select");
            break;
        }

        // ====== 处理新连接 ======
        if (FD_ISSET(serverfd, &read_fds)) {
            int client_fd = accept(serverfd, (struct sockaddr*)&client_addr, &client_len);
            if (client_fd < 0) {
                perror("accept");
                continue;
            }
            if (pending_buffers.size() + uid_to_fd.size() >= MAX_CLIENTS) {
                std::string msg = "聊天室已满，请稍后再试。\n";
                send(client_fd, msg.c_str(), msg.size(), 0);
                close(client_fd);
                continue;
            }
            set_nonblocking(client_fd);
            int ret = add_client(client_fd); // 放入 pending_buffers
            if (ret >= 0) {
                printf("新客户端连接，fd = %d（待认证）\n", client_fd);
            } else {
                close(client_fd);
            }
        }

        // ====== 合并循环：每个 fd 在本轮只会被处理一次 ======
        // 这是修复旧 bug 的核心：以前未认证/已认证分两个 for 循环依次跑，
        // 刚认证成功、从 pending 转移到已认证表的 fd 会在同一轮里被第二个
        // 循环用同一份（已经过期的）read_fds 再次判定为"可读"，进而对一个
        // 其实没有新数据的 fd 调用阻塞 recv，把整个服务器卡死。
        // 现在统一只走一遍，天然不存在"先处理一次、又被第二个循环重复处理"
        // 的情况；再加上非阻塞 socket 兜底，万一未来又出现类似竞争，也只是
        // 一次 EWOULDBLOCK，不会卡死。
        for (int fd : watch_fds) {
            if (!FD_ISSET(fd, &read_fds)) continue;

            bool is_authed = (fd_to_uid.find(fd) != fd_to_uid.end());

            char buffer[BUFFER_SIZE];
            int bytes = recv(fd, buffer, sizeof(buffer) - 1, 0);

            if (bytes < 0) {
                if (errno == EWOULDBLOCK || errno == EAGAIN) {
                    // 非阻塞模式下的正常情况：本轮其实没有数据可读，跳过即可。
                    continue;
                }
                perror("recv");
                bytes = 0; // 当作对端断开处理
            }

            if (bytes == 0) {
                // 对端断开（或出错）
                if (is_authed) {
                    int uid = fd_to_uid[fd];
                    printf("客户端 fd=%d (UID=%d) 断开连接\n", fd, uid);
                    cleanup_authed_fd(fd, uid);
                } else {
                    printf("客户端 fd=%d 在认证前断开\n", fd);
                    close(fd);
                    pending_buffers.erase(fd);
                }
                continue;
            }

            buffer[bytes] = '\0';

            if (!is_authed) {
                // ---------- 未认证连接：只处理认证逻辑 ----------
                pending_buffers[fd].append(buffer, bytes);
                bool fd_closed = false;
                size_t pos;
                while (!fd_closed && (pos = pending_buffers[fd].find('\n')) != std::string::npos) {
                    std::string line = pending_buffers[fd].substr(0, pos);
                    pending_buffers[fd].erase(0, pos + 1);
                    fd_closed = process_auth_line(fd, line);
                    if (!fd_closed) {
                        // 认证成功：fd 已转移到 uid_to_fd/fd_to_uid。
                        // 若粘包里还有剩余数据，留给下一轮 select 当作
                        // "已认证连接"处理，这里不再继续按未认证逻辑解析。
                        break;
                    }
                }
            } else {
                // ---------- 已认证连接：正常聊天/命令 ----------
                int uid = fd_to_uid[fd];
                auto client_it = clients.find(uid);
                if (client_it == clients.end()) {
                    cleanup_authed_fd(fd, uid);
                    continue;
                }
                Client &client = client_it->second;
                client.recv_buffer.append(buffer, bytes);

                size_t pos;
                bool disconnected = false;
                while (!disconnected && (pos = client.recv_buffer.find('\n')) != std::string::npos) {
                    std::string line = client.recv_buffer.substr(0, pos);
                    client.recv_buffer.erase(0, pos + 1);

                    try {
                        json j = json::parse(line);
                        std::string type = j.value("type", "");

                        if (type == "chat") {
                            std::string message = j.value("message", "");
                            if (message == "exit") {
                                printf("客户端 %s 发送 exit，断开连接\n", client.name.c_str());
                                cleanup_authed_fd(fd, uid);
                                disconnected = true;
                                break;
                            }
                            std::string msg = "[" + client.name + "]: " + message + "\n";
                            broadcast_to_room(client.current_room_id, msg, uid);
                        } else {
                            json args = j.value("args", json::object());
                            handle_cmd(uid, type, args);
                        }
                    } catch (const std::exception &e) {
                        std::cerr << "消息解析错误: " << e.what() << std::endl;
                    }
                }
            }
        }
    }

    save_users();
    save_rooms();
    close(serverfd);
    return 0;
}
