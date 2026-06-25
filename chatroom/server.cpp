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
    while (1) {
        FD_ZERO(&read_fds);
        FD_SET(serverfd, &read_fds);
        max_fd = serverfd;

        for (int i = 0; i < client_count; i++) {
            if (clients[i].fd > 0) {
                FD_SET(clients[i].fd, &read_fds);
                if (clients[i].fd > max_fd) max_fd = clients[i].fd;
            }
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
            if (client_count >= MAX_CLIENTS) {
                std::string msg = "聊天室已满，请稍后再试。\n";
                send(client_fd, msg.c_str(), msg.size(), 0);
                close(client_fd);
                continue;
            }
            int idx = add_client(client_fd);
            if (idx >= 0) {
                printf("新客户端连接，fd = %d\n", client_fd);
            } else {
                close(client_fd);
            }
        }

        // 处理现有客户端数据
        for (int i = 0; i < client_count; i++) {
            int fd = clients[i].fd;
            if (FD_ISSET(fd, &read_fds)) {
                printf("处理客户端 %d 的数据\n", fd);//成功
                char buffer[BUFFER_SIZE];
                int bytes = recv(fd, buffer, sizeof(buffer) - 1, 0);
                if (bytes <= 0) {
                    printf("链接断开\n");//客户端断开
                    if (bytes == 0) printf("客户端 %d 正常断开\n", fd);
                    else perror("recv");
                    leave_room(i);
                    remove_client(i);
                    i--;  // 调整索引
                    continue;
                }
                printf("处理buffer接收数据\n");//成功
                buffer[bytes] = '\n';
                clients[i].recv_buffer.append(buffer, bytes);\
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
                    std::cout<<"理应处理完毕json"<<'\n';
                    if (clients[i].state == WAITING_FOR_USERNAME) {
                        // 用户名验证
                        if (is_valid_username(username) && usernames.find(username) == usernames.end()) {
                            clients[i].name = username;
                            clients[i].state = CONNECTED;
                            usernames.insert(username);
                            std::cout<<"验证成功\n";
                            send(fd, "OK\n", 3, 0);

                            // 加入大厅
                            clients[i].current_room_id = defaultRoomId;
                            rooms[defaultRoomId].members.insert(fd);

                            std::string welcome = ">>> " + clients[i].name + " 进入了大厅 <<<\n";
                            broadcast_to_room(defaultRoomId, welcome, fd);
                            printf("用户 %s 已加入，fd=%d\n", clients[i].name.c_str(), fd);
                        } else {
                            //客户端离线、名字不合法，断开连接
                            send(fd, "ERR\n", 4, 0);
                            close(fd);
                            remove_client(i);
                            i--;
                            break;
                        }
                    } 
                    //将此处改为json解析版本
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

    close(serverfd);
    return 0;
}