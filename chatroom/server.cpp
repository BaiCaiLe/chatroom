#include "common.h"
#include "globals.h"
#include "client_manager.h"
#include "room_manager.h"
#include "command_handler.h"
#include <sys/select.h>
#include <arpa/inet.h>
#include "json.hpp"
#include<iostream>
using json=nlohmann::json;
void handle_error(int val, const char *msg) {
    if (val < 0) {
        perror(msg);
        exit(EXIT_FAILURE);
    }
}

int main() {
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

    // 初始化大厅房间
    init_default_room();

    fd_set read_fds;
    int max_fd;
    init_commands();
    load_users();
    while (1) {
        FD_ZERO(&read_fds);
        FD_SET(serverfd, &read_fds);
        max_fd = serverfd;

        for (auto &pair : clients) {
            int fd = uid_to_fd[pair.first];  // 通过 uid 找 fd
            FD_SET(fd, &read_fds);
            if (fd > max_fd) max_fd = fd;
        }

        // 遍历未认证连接
        for (auto &pair : pending_clients) {
            int fd = pair.first;  // pending 的键就是 fd
            FD_SET(fd, &read_fds);
            if (fd > max_fd) max_fd = fd;
        }


        int activity = select(max_fd + 1, &read_fds, NULL, NULL, NULL);
        if (activity < 0) {
            if (errno == EINTR) continue;
            perror("select");
            break;
        }

        // 新连接
        if (FD_ISSET(serverfd, &read_fds)) {
            int client_fd = accept(serverfd, (struct sockaddr*)&client_addr, &client_len);
            if (client_fd < 0) {
                perror("accept");
                continue;
            }
            // 检查连接数是否超限（pending + 已认证）
            if (pending_clients.size() + clients.size() >= MAX_CLIENTS) {
                std::string msg = "聊天室已满，请稍后再试。\n";
                send(client_fd, msg.c_str(), msg.size(), 0);
                close(client_fd);
                continue;
            }
            // 添加新客户端
            int add_ret= add_client(client_fd);


            if (add_ret >= 0) {
                printf("新客户端连接，fd = %d\n", client_fd);
            } else {
                close(client_fd);
            }
        }

        // 处理客户端数据
        for (auto &pair: clients) {
            int fd = pair.second.fd;
            int uid = pair.second.uid;
            int i = uid;
            if (FD_ISSET(fd, &read_fds)) {
                printf("处理客户端 %d 的数据\n", fd);//成功
                char buffer[BUFFER_SIZE];
                int bytes = recv(fd, buffer, sizeof(buffer) - 1, 0);
                if (bytes <= 0) {
                    printf("链接断开\n");//客户端断开
                    if (bytes == 0) printf("客户端 %d 正常断开\n", fd);
                    else perror("recv");
                    //leave_room();
                    remove_client(pair.second.uid);
                    continue;
                }
                printf("处理buffer接收数据\n");//成功
                buffer[bytes] = '\n';
                pair.second.recv_buffer.append(buffer, bytes);
                std::cout<<"这是缓冲区\n\n"<<clients[i].recv_buffer<<"\n\n";
                size_t pos;
                while ((pos = clients[i].recv_buffer.find('\n')) != std::string::npos) {
                    printf("while截取\n");
                    //line 接受也用json
                    json line = json::parse(clients[i].recv_buffer.substr(0, pos));
                    std::cout<<clients[i].recv_buffer.substr(0, pos)<<'\n';
                    clients[i].recv_buffer.erase(0, pos + 1);
                    std::string type=line.value("type","");
                    std::string username=line.value("username","");
                    std::string message=line.value("message","");
                    std::string password=line.value("password","");
                    std::cout<<"理应处理完毕json"<<'\n';
                    if (clients[i].state == WAITING_FOR_USERNAME) {
                        // 新客户端连接
                        auto it =name_to_uid.find(username);
                        //找到了,恢复其状态
                        // 新客户端连接
                        if (it != name_to_uid.end()) { 
                            int uid = it->second;
        
                            // 1. 密码校验
                            if (clients[uid].password != password) {
                                std::string msg = "密码错误\n";
                                send(fd, msg.c_str(), msg.size(), 0);
                                continue;
                            }

                            // 2. 处理顶号（如果有旧连接）
                            int old_fd = clients[uid].fd;
                            if (old_fd != -1 && old_fd != fd) {
                                close(old_fd); // 简单处理：直接关掉旧的，让 select 下次自己清理
                            }

                            // 3. 绑定新连接
                            clients[uid].fd = fd;
                            clients[uid].state = CONNECTED;
                            clients[uid].recv_buffer.clear();

                            // 4. 恢复房间（从档案里取出上次的房间）
                            int room_id = clients[uid].current_room_id;
                            if (rooms.find(room_id) == rooms.end()) {
                                // 房间没了，丢进大厅
                                room_id = defaultRoomId;
                                clients[uid].current_room_id = defaultRoomId;
                            }
                            // 把 uid 加入房间成员列表
                            rooms[room_id].members.insert(uid);

                            // 5. 广播上线（告诉同房间的人）
                            std::string join_msg = ">>> " + clients[uid].name + " 回到了房间 <<<\n";
                            broadcast_to_room(room_id, join_msg, uid);

                            // 6. 回复当前用户
                            std::string msg = "欢迎回到 " + rooms[room_id].name + "\n";
                            send(fd, msg.c_str(), msg.size(), 0);

                            // 7. 如果是用 pending_clients 存的，删掉
                            pending_clients.erase(fd);

                            continue;
                        }
                        else {
                            // ===== 1. 基础合法性校验 =====
                            // 检查用户名是否合法（字母数字下划线）且未被占用
                            // 注意：你在进入 else 前已经查过 name_to_uid 没找到，但以防并发，这里再检查一次 usernames 集合
                            if (!is_valid_username(username) || usernames.find(username) != usernames.end()) {
                                std::string err_msg = "ERR 用户名不合法或已被使用\n";
                                send(fd, err_msg.c_str(), err_msg.size(), 0);
                                close(fd);
                                // 如果是 pending 表，记得删掉
                                // pending_clients.erase(fd);
                                continue;
                            }

                            // 检查密码是否合法（比如长度 6-20 位）
                            if (!is_valid_password(password)) {
                                std::string err_msg = "ERR 密码长度需为 6-20 位\n";
                                send(fd, err_msg.c_str(), err_msg.size(), 0);
                                close(fd);
                                // pending_clients.erase(fd);
                                continue;
                            }

                            // ===== 2. 分配永久身份证（UID） =====
                            int new_uid = next_uid++;  // 全局计数器自增

                            // ===== 3. 创建用户档案（写入内存主表 clients） =====
                            Client new_user;
                            new_user.uid = new_uid;
                            new_user.name = username;
                            new_user.password = password;              // 暂时明文，后续可哈希
                            new_user.fd = fd;                         // 绑定当前连接
                            new_user.state = CONNECTED;
                            new_user.current_room_id = defaultRoomId; // 默认进大厅
                            new_user.recv_buffer.clear();

                            // 存入主表（uid -> Client）
                            clients[new_uid] = new_user;

                            // ===== 4. 建立双向索引（方便查找） =====
                            name_to_uid[username] = new_uid;   // 名字 -> uid
                            uid_to_fd[new_uid] = fd;           // uid -> 当前 fd（广播用）

                            // ===== 5. 加入大厅（把 uid 塞进大厅的成员列表） =====
                            rooms[defaultRoomId].members.insert(new_uid);

                            // ===== 6. 持久化到硬盘（立即存盘，防止掉电丢号） =====
                            save_users();  // 这个函数会把 clients 里所有用户（包括刚注册的）存到 users.json

                            // ===== 7. 通知客户端注册成功 =====
                            std::string ok_msg = "OK 注册成功，欢迎来到大厅\n";
                            send(fd, ok_msg.c_str(), ok_msg.size(), 0);
                            client_count++;
                            // ===== 8. 广播上线通知（告诉大厅里的其他人） =====
                            std::string welcome_msg = ">>> " + username + " 进入了大厅 <<<\n";
                            broadcast_to_room(defaultRoomId, welcome_msg, new_uid); // 排除自己

                            // ===== 9. 清理临时状态（如果你用了 pending_clients） =====
                            // 如果 accept 时把 fd 放进了 pending_clients，现在要从 pending 表里删掉
                            // pending_clients.erase(fd);

                            printf("新用户 %s (UID=%d) 注册成功，fd=%d\n", username.c_str(), new_uid, fd);
                            
                            // 注意：这里用 continue 还是 break 取决于你的循环结构，通常用 continue 继续等待下一条消息
                            continue;
                        }
                    }
                    //将此处改为json解析版本，处理已经连接的客户端
                    else if (clients[i].state == CONNECTED) {
                        std::cout<<"进入正常消息处理"<<'\n';
                        if (message == "exit") {
                            printf("客户端 %s 发送 exit，断开连接\n", clients[i].name.c_str());
                            leave_room(i);
                            remove_client(i);
                            i--;
                            break;
                        }
                        if (type!="chat") {
                            std::cout<<"处理命令"<<'\n';
                            std::cout<<line.dump(4)<<'\n';
                            json args = line.value("args", json::object());
                            handle_cmd(i, type, args);
                            continue;
                        }
                        std::cout<<"正常消息处理"<<'\n';
                        std::cout<<message<<std::endl;
                        std::string msg = "[" + clients[i].name + "]: " + message + "\n";
                        broadcast_to_room(clients[i].current_room_id, msg, fd);
                    }
                }
            }
        }
    }
    save_users();
    close(serverfd);
    return 0;
}