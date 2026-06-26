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
    signal(SIGPIPE, SIG_IGN); // 忽略 SIGPIPE，防止 send 到断开连接时崩溃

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

        // 添加已认证用户
        for (auto &pair : clients) {
            int uid = pair.first;
            auto fd_it = uid_to_fd.find(uid);
            if (fd_it != uid_to_fd.end()) {
                int fd = fd_it->second;
                FD_SET(fd, &read_fds);
                if (fd > max_fd) max_fd = fd;
            }
        }

        // 添加未认证用户
        for (auto &pair : pending_clients) {
            int fd = pair.first;
            FD_SET(fd, &read_fds);
            if (fd > max_fd) max_fd = fd;
        }

        int activity = select(max_fd + 1, &read_fds, NULL, NULL, NULL);
        if (activity < 0) {
            if (errno == EINTR) continue;
            perror("select");
            break;
        }

        // ---- 新连接 ----
        if (FD_ISSET(serverfd, &read_fds)) {
            int client_fd = accept(serverfd, (struct sockaddr*)&client_addr, &client_len);
            if (client_fd < 0) {
                perror("accept");
                continue;
            }
            if (pending_clients.size() + clients.size() >= MAX_CLIENTS) {
                std::string msg = "聊天室已满，请稍后再试。\n";
                send(client_fd, msg.c_str(), msg.size(), 0);
                close(client_fd);
                continue;
            }
            int ret = add_client(client_fd);
            if (ret >= 0) {
                printf("新客户端连接，fd = %d（待认证）\n", client_fd);
            } else {
                close(client_fd);
            }
        }

        // ---- 处理未认证连接 ----
        for (auto it = pending_clients.begin(); it != pending_clients.end(); ) {
            int fd = it->first;
            if (!FD_ISSET(fd, &read_fds)) {
                ++it;
                continue;
            }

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
                        close(fd);
                        it = pending_clients.erase(it);
                        erased = true;
                        break;
                    }

                    auto name_it = name_to_uid.find(username);

                    if (name_it != name_to_uid.end()) {
                        // 老用户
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

                        // 顶号处理
                        auto old_fd_it = uid_to_fd.find(uid);
                        if (old_fd_it != uid_to_fd.end() && old_fd_it->second != fd) {
                            close(old_fd_it->second);
                        }

                        user.fd = fd;
                        user.state = CONNECTED;
                        user.recv_buffer.clear();
                        uid_to_fd[uid] = fd;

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

                        it = pending_clients.erase(it);
                        erased = true;
                        printf("老用户 %s (UID=%d) 登录，fd=%d\n", user.name.c_str(), uid, fd);
                        break;
                    } else {
                        // 新用户
                        if (!is_valid_username(username) || name_to_uid.find(username) != name_to_uid.end()) {
                            send(fd, "ERR 用户名已被使用\n", 25, 0);
                            close(fd);
                            it = pending_clients.erase(it);
                            erased = true;
                            break;
                        }

                        int new_uid = next_uid++;
                        Client new_user;
                        new_user.uid = new_uid;
                        new_user.name = username;
                        new_user.password = password;
                        new_user.fd = fd;
                        new_user.state = CONNECTED;
                        new_user.current_room_id = defaultRoomId;
                        new_user.recv_buffer.clear();

                        clients[new_uid] = new_user;
                        name_to_uid[username] = new_uid;
                        uid_to_fd[new_uid] = fd;

                        rooms[defaultRoomId].members_uid.insert(new_uid);

                        save_users();

                        send(fd, "OK 注册成功，欢迎来到大厅\n", 30, 0);

                        std::string welcome_msg = ">>> " + username + " 进入了大厅 <<<\n";
                        broadcast_to_room(defaultRoomId, welcome_msg, new_uid);

                        it = pending_clients.erase(it);
                        erased = true;
                        printf("新用户 %s (UID=%d) 注册成功，fd=%d\n", username.c_str(), new_uid, fd);
                        break;
                    }
                } catch (const std::exception& e) {
                    send(fd, "ERR 数据格式错误\n", 20, 0);
                    close(fd);
                    it = pending_clients.erase(it);
                    erased = true;
                    break;
                }
            }

            if (erased) {
                // erase 后 it 已经指向下一个有效元素，不要 ++
                continue;
            }
            // 没有删除，才手动递增
            ++it;
        }

        // ---- 处理已认证连接 ----
        for (auto it = clients.begin(); it != clients.end(); ) {
            int uid = it->first;
            auto fd_it = uid_to_fd.find(uid);
            if (fd_it == uid_to_fd.end()) {
                ++it;
                continue;
            }
            int fd = fd_it->second;
            if (!FD_ISSET(fd, &read_fds)) {
                ++it;
                continue;
            }

            Client &client = it->second;

            char buffer[BUFFER_SIZE];
            int bytes = recv(fd, buffer, sizeof(buffer)-1, 0);
            if (bytes <= 0) {
                if (bytes == 0) printf("客户端 %d (UID=%d) 正常断开\n", fd, uid);
                else perror("recv");
                ++it;                    // 先递增再删除
                remove_client(uid);
                continue;
            }
            buffer[bytes] = '\0';
            client.recv_buffer.append(buffer, bytes);

            size_t pos;
            while ((pos = client.recv_buffer.find('\n')) != std::string::npos) {
                std::string line = client.recv_buffer.substr(0, pos);
                client.recv_buffer.erase(0, pos + 1);

                try {
                    json j = json::parse(line);
                    std::string type = j.value("type", "");

                    if (type == "chat") {
                        std::string message = j.value("message", "");
                        if (message == "exit") {
                            printf("客户端 %s 发送 exit，断开连接\n", client.name.c_str());
                            ++it;
                            remove_client(uid);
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
            ++it;
        }
    }

    save_users();
    save_rooms();
    close(serverfd);
    return 0;
}