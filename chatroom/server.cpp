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

        // ====== 添加未认证连接（pending） ======
        for (auto &pair : pending_clients) {
            int fd = pair.first;
            printf("添加未认证链接，fd=%d\n",fd);
            FD_SET(fd, &read_fds);
            if (fd > max_fd) max_fd = fd;
        }

        // ====== 添加已认证连接（从 uid_to_fd 取） ======
        for (auto &pair : uid_to_fd) {
            int fd = pair.second;
            printf("添加已认证链接，fd=%d\n",fd);
            FD_SET(fd, &read_fds);
            if (fd > max_fd) max_fd = fd;
        }

        int activity = select(max_fd + 1, &read_fds, NULL, NULL, NULL);
        if (activity < 0) {
            if (errno == EINTR) continue;
            perror("select");
            break;
        }

        // ====== 处理新连接 ======
        if (FD_ISSET(serverfd, &read_fds)) {
            printf("处理新的连接--if (FD_ISSET(serverfd, &read_fds)) \n");
            int client_fd = accept(serverfd, (struct sockaddr*)&client_addr, &client_len);
            if (client_fd < 0) {
                perror("accept");
                continue;
            }
            if (pending_clients.size() + uid_to_fd.size() >= MAX_CLIENTS) {
                std::string msg = "聊天室已满，请稍后再试。\n";
                send(client_fd, msg.c_str(), msg.size(), 0);
                close(client_fd);
                continue;
            }
            int ret = add_client(client_fd); // 放入 pending_clients
            if (ret >= 0) {
                printf("新客户端连接，fd = %d（待认证）\n", client_fd);
            } else {
                close(client_fd);
            }
        }

        // ====== 处理未认证连接（认证） ======
        for (auto it = pending_clients.begin(); it != pending_clients.end(); ) {
            printf("处理未认证连接--for (auto it = pending_clients.begin(); it != pending_clients.end(); ) \n");
            int fd = it->first;
            if (!FD_ISSET(fd, &read_fds)) {
                ++it;
                continue;
            }
            printf("处理未认证的连接（认证）fd = %d\n", fd);

            char buffer[BUFFER_SIZE];
            int bytes = recv(fd, buffer, sizeof(buffer)-1, 0);
            if (bytes <= 0) {
                if (bytes == 0) printf("客户端 %d 在认证前断开\n", fd);
                else perror("recv");
                close(fd);
                it = pending_clients.erase(it);
                continue;
            }
            buffer[bytes] = '\0';
            it->second.recv_buffer.append(buffer, bytes);

            bool erased = false;
            size_t pos;
            while ((pos = it->second.recv_buffer.find('\n')) != std::string::npos) {
                std::string line = it->second.recv_buffer.substr(0, pos);
                printf("处理未认证连接--while ((pos = it->second.recv_buffer.find('\n')) != std::string::npos) \n");
                printf("line = %s\n", line.c_str());
                it->second.recv_buffer.erase(0, pos + 1);

                try {
                    json j = json::parse(line);
                    std::string type = j.value("type", "");
                    if (type != "auth") {
                        send(fd, "ERR 请先认证\n", 20, 0);
                        close(fd);
                        it = pending_clients.erase(it);
                        erased = true;
                        break;
                    }

                    std::string username = j.value("username", "");
                    std::string password = j.value("password", "");

                    if (!is_valid_username(username) || !is_valid_password(password)) {
                        send(fd, "ERR 用户名或密码格式不合法\n", 25, 0);
                        printf("ERR 用户名或密码格式不合法\n");
                        close(fd);
                        it = pending_clients.erase(it);
                        erased = true;
                        break;
                    }

                    auto name_it = name_to_uid.find(username);
                    if (name_it == name_to_uid.end()) {
                        send(fd, "ERR 用户名不存在\n", 20, 0);
                        close(fd);
                        it = pending_clients.erase(it);
                        erased = true;
                        break;
                    }
                    printf("name_it->second = %d\n",name_it->second);
                    int uid = name_it->second;
                    auto client_it = clients.find(uid);
                    if (client_it == clients.end()) {
                        send(fd, "ERR 数据异常\n", 20, 0);
                        close(fd);
                        it = pending_clients.erase(it);
                        erased = true;
                        break;
                    }

                    Client &user = client_it->second;
                    if (user.password != password) {
                        send(fd, "ERR 密码错误\n", 20, 0);
                        close(fd);
                        it = pending_clients.erase(it);
                        erased = true;
                        break;
                    }

                    // ===== 认证成功，转移会话 =====
                    // 如果该用户已在别处登录（顶号）
                    auto old_fd_it = uid_to_fd.find(uid);
                    if (old_fd_it != uid_to_fd.end() && old_fd_it->second != fd) {
                        close(old_fd_it->second);
                        fd_to_uid.erase(old_fd_it->second);
                    }
                    printf("转移会话--if (old_fd_it != uid_to_fd.end() && old_fd_it->second != fd) \n");
                    // 更新在线表
                    uid_to_fd[uid] = fd;
                    fd_to_uid[fd] = uid;

                    // 更新持久化用户的连接信息
                    user.state = CONNECTED;
                    user.recv_buffer.clear();

                    // 恢复房间
                    int room_id = user.current_room_id;
                    if (rooms.find(room_id) == rooms.end()) {
                        room_id = defaultRoomId;
                        user.current_room_id = defaultRoomId;
                    }
                    rooms[room_id].members_uid.insert(uid);

                    // 广播上线
                    printf("广播上线\n");
                    std::string join_msg = ">>> " + user.name + " 回到了房间 <<<\n";
                    broadcast_to_room(room_id, join_msg, uid);

                    // 回复当前用户
                    printf("回复当前用户\n");
                    std::string msg = "欢迎回到 " + rooms[room_id].name + "\n";
                    send(fd, msg.c_str(), msg.size(), 0);

                    // 从 pending 移除
                    printf("从 pending 移除\n");
                    it = pending_clients.erase(it);
                    erased = true;
                    printf("用户 %s (UID=%d) 登录，fd=%d\n", user.name.c_str(), uid, fd);
                    break;

                } catch (const std::exception& e) {
                    send(fd, "ERR 数据格式错误\n", 20, 0);
                    close(fd);
                    it = pending_clients.erase(it);
                    erased = true;
                    break;
                }
            }

            if (erased) continue;
            ++it;
        }

        // ====== 处理已认证连接 ======
        for (auto it = uid_to_fd.begin(); it != uid_to_fd.end(); ) {
            int uid = it->first;
            int fd = it->second;
            printf("处理已认证连接,uid = %d, fd = %d\n",uid,fd);
            if (!FD_ISSET(fd, &read_fds)) {
                ++it;
                continue;
            }

            auto client_it = clients.find(uid);
            if (client_it == clients.end()) {
                // 数据异常，踢出
                close(fd);
                fd_to_uid.erase(fd);
                it = uid_to_fd.erase(it);
                continue;
                }
                printf("找到客户端\n");
            Client &client = client_it->second;

            char buffer[BUFFER_SIZE];
            int bytes = recv(fd, buffer, sizeof(buffer)-1, 0);
            if (bytes <= 0) {
                if (bytes == 0) printf("客户端 %d (UID=%d) 正常断开\n", fd, uid);
                else perror("recv");
                // 移除在线状态（不要删除 clients）
                close(fd);
                fd_to_uid.erase(fd);
                it = uid_to_fd.erase(it);
                // 重置持久化用户状态
                client.state = WAITING_FOR_USERNAME;
                client.recv_buffer.clear();
                // 从房间移除
                for (auto &room_pair : rooms) {
                    room_pair.second.members_uid.erase(uid);
                }
                continue;
            }
            buffer[bytes] = '\0';
            client.recv_buffer.append(buffer, bytes);

            size_t pos;
            bool disconnected=false;
            while ((pos = client.recv_buffer.find('\n')) != std::string::npos) {
                std::string line = client.recv_buffer.substr(0, pos);
                client.recv_buffer.erase(0, pos + 1);
                printf("处理已经连接的客户端的信息==%s\n",line.c_str());

                try {
                    json j = json::parse(line);
                    std::string type = j.value("type", "");

                    if (type == "chat") {
                        std::string message = j.value("message", "");
                        if (message == "exit") {
                            printf("客户端 %s 发送 exit，断开连接\n", client.name.c_str());
                            close(fd);
                            fd_to_uid.erase(fd);
                            it = uid_to_fd.erase(it);
                            client.state = WAITING_FOR_USERNAME;
                            client.recv_buffer.clear();
                            for (auto &room_pair : rooms) {
                                room_pair.second.members_uid.erase(uid);
                            }
                            disconnected=true;
                            break;
                        }
                        std::string msg = "[" + client.name + "]: " + message + "\n";
                        broadcast_to_room(client.current_room_id, msg, uid);
                    } else {
                        json args = j.value("args", json::object());
                        handle_cmd(uid, type, args);
                    }
                } catch (const std::exception& e) {
                    std::cerr << "消息解析错误: " << e.what() << std::endl;
                }
            }
            if(disconnected) continue;
            ++it;
        }
    }

    save_users();
    save_rooms();
    close(serverfd);
    return 0;
}