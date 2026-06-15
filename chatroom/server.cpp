#include "common.h"
#include "globals.h"
#include "client_manager.h"
#include "room_manager.h"
#include "command_handler.h"
#include <sys/select.h>
#include <arpa/inet.h>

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
                char buffer[BUFFER_SIZE];
                int bytes = recv(fd, buffer, sizeof(buffer) - 1, 0);
                if (bytes <= 0) {
                    if (bytes == 0) printf("客户端 %d 正常断开\n", fd);
                    else perror("recv");
                    remove_client(i);
                    i--;  // 调整索引
                    continue;
                }

                buffer[bytes] = '\0';
                clients[i].recv_buffer.append(buffer, bytes);

                size_t pos;
                while ((pos = clients[i].recv_buffer.find('\n')) != std::string::npos) {
                    std::string line = clients[i].recv_buffer.substr(0, pos);
                    clients[i].recv_buffer.erase(0, pos + 1);

                    if (clients[i].state == WAITING_FOR_USERNAME) {
                        // 用户名验证
                        if (is_valid_username(line) && usernames.find(line) == usernames.end()) {
                            clients[i].name = line;
                            clients[i].state = CONNECTED;
                            usernames.insert(line);
                            send(fd, "OK\n", 3, 0);

                            // 加入大厅
                            clients[i].current_room_id = defaultRoomId;
                            rooms[defaultRoomId].members.insert(fd);

                            std::string welcome = ">>> " + line + " 进入了大厅 <<<\n";
                            broadcast_to_room(defaultRoomId, welcome, fd);
                            printf("用户 %s 已加入，fd=%d\n", line.c_str(), fd);
                        } else {
                            send(fd, "ERR\n", 4, 0);
                            close(fd);
                            remove_client(i);
                            i--;
                            break;
                        }
                    } 
                    else if (clients[i].state == CONNECTED) {
                        if (line == "exit") {
                            printf("客户端 %s 发送 exit，断开连接\n", clients[i].name.c_str());
                            remove_client(i);
                            i--;
                            break;
                        }
                        if (line[0] == '/') {
                            handle_cmd(i, line);
                            continue;
                        }
                        std::string msg = "[" + clients[i].name + "]: " + line + "\n";
                        broadcast_to_room(clients[i].current_room_id, msg, fd);
                    }
                }
            }
        }
    }

    close(serverfd);
    return 0;
}