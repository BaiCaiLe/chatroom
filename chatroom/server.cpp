// server.cpp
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
#include <ctime>
#include <unistd.h>
#include <errno.h>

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

static void set_nonblocking(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) {
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
}

// 清理一个连接（统一入口）
static void cleanup_connection(int fd) {
    auto it = connections.find(fd);
    if (it == connections.end()) return;
    int uid = it->second.uid;
    // 如果已认证，移除映射和房间成员
    if (uid != -1) {
        uid_to_fd.erase(uid);
        fd_to_uid.erase(fd);
        for (auto &room_pair : rooms) {
            room_pair.second.members_uid.erase(uid);
        }
    }
    connections.erase(fd);
    close(fd);
    printf("连接 fd=%d 已清理\n", fd);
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

    init_commands(); // 初始化命令映射（/list, /join 等）
    load_users();
    load_rooms();
    if (rooms.empty()) {
        init_default_room();
        save_rooms();
    }

    fd_set read_fds;
    printf("加载用户之后的nextuid是%d\n", next_uid);
    while (1) {
        FD_ZERO(&read_fds);
        FD_SET(serverfd, &read_fds);
        int max_fd = serverfd;
        // 收集所有要监听的 fd（连接池）
        std::vector<int> watch_fds;
        for (auto &pair : connections) {
            int fd = pair.first;
            FD_SET(fd, &read_fds);
            if (fd > max_fd) max_fd = fd;
            watch_fds.push_back(fd);
        }

        // select 超时 1 秒，用于心跳检查
        struct timeval tv = {1, 0};
        int activity = select(max_fd + 1, &read_fds, NULL, NULL, &tv);
        if (activity < 0) {
            if (errno == EINTR) continue;
            perror("select");
            break;
        }

        // 心跳超时检查
        time_t now = time(NULL);
        for (auto it = connections.begin(); it != connections.end(); ) {
            Connection &conn = it->second;
            if (conn.uid != -1 && (now - conn.last_ping) > 30) {
                printf("UID=%d 心跳超时，断开连接\n", conn.uid);
                send(it->first, "心跳超时，连接断开\n", 20, 0);
                close(it->first);
                // 清理映射和房间
                uid_to_fd.erase(conn.uid);
                fd_to_uid.erase(it->first);
                for (auto &room_pair : rooms) {
                    room_pair.second.members_uid.erase(conn.uid);
                }
                it = connections.erase(it);
            } else {
                ++it;
            }
        }

        // 处理新连接 
        if (FD_ISSET(serverfd, &read_fds)) {
            int client_fd = accept(serverfd, (struct sockaddr*)&client_addr, &client_len);
            if (client_fd < 0) {
                perror("accept");
                continue;
            }
            if (connections.size() >= MAX_CLIENTS) {
                std::string msg = "聊天室已满，请稍后再试。\n";
                send(client_fd, msg.c_str(), msg.size(), 0);
                close(client_fd);
                continue;
            }
            set_nonblocking(client_fd);
            add_client(client_fd); // 插入 connections（未认证）
            printf("新客户端 fd=%d 接入\n", client_fd);
        }

        // 处理已有连接的数据
        for (int fd : watch_fds) {
            if (!FD_ISSET(fd, &read_fds)) continue;

            auto it = connections.find(fd);
            if (it == connections.end()) continue;
            Connection &conn = it->second;

            char buffer[BUFFER_SIZE];
            int bytes = recv(fd, buffer, sizeof(buffer)-1, 0);
            if (bytes <= 0) {
                // 对端断开或出错
                printf("fd=%d 断开连接\n", fd);
                cleanup_connection(fd);
                continue;
            }

            buffer[bytes] = '\0';
            conn.recv_buffer.append(buffer, bytes);
            // 收到数据更新时间戳
            conn.last_ping = time(NULL);

            // 处理粘包（可能有多行）
            size_t pos;
            bool conn_closed = false;
            while (!conn_closed && (pos = conn.recv_buffer.find('\n')) != std::string::npos) {
                std::string line = conn.recv_buffer.substr(0, pos);
                conn.recv_buffer.erase(0, pos + 1);

                try {
                    json j = json::parse(line);
                    // 所有业务逻辑（包括chat）都转发给 handle_packet，此次解耦的核心
                    int ret = handle_packet(fd, j);
                    if (ret == -1) {
                        // 业务层要求关闭连接（如 exit 命令）
                        printf("业务层要求关闭 fd=%d\n", fd);
                        cleanup_connection(fd);
                        conn_closed = true;
                        break;
                    }
                } catch (const std::exception &e) {
                    std::cerr << "JSON 解析错误: " << e.what() << std::endl;
                    send(fd, "ERR 数据格式错误\n", 20, 0);
                }
            }
        }
    }

    save_users();
    save_rooms();
    close(serverfd);
    return 0;
}