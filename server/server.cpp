#include "server.h"

using json = nlohmann::json;

#define MAX_EVENTS 1024

int epoll_fd;  // 全局 epoll 描述符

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
        //save_rooms();
        exit(0);
    }
}

void set_nonblocking(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) {
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
}

void cleanup_connection(int fd) {
    auto it = fd_to_connections.find(fd);
    if (it == fd_to_connections.end()) return;
    int uid = it->second.uid;
    int room_id = it->second.current_room_id;
    if(rooms[room_id].online_members_uid.find(uid) != rooms[room_id].online_members_uid.end()) {
        rooms[room_id].online_members_uid.erase(uid);
        if(rooms[room_id].online_members_uid.empty() && room_id != defaultRoomId) {
            // 房间空了，内存不保存不在线房间。以后应该用redis缓存
            rooms.erase(room_id);
            std::cout << "房间 " << room_id << " 已解散" << std::endl;
        }
    }
    if (uid != -1) {
        DatabaseHandler::getInstance().updateUserRoom(uid, uid_to_connections[uid]->current_room_id);
        uid_to_fd.erase(uid);
        fd_to_uid.erase(fd);
        for (auto &room_pair : rooms) {
            room_pair.second.online_members_uid.erase(uid);
        }
    }
    fd_to_connections.erase(fd);
    uid_to_connections.erase(uid);
    epoll_ctl(epoll_fd, EPOLL_CTL_DEL, fd, NULL);  // 从 epoll 移除
    close(fd);
    printf("连接 fd=%d 已清理\n", fd);
}

int main() {
    signal(SIGINT, signal_handler);
    signal(SIGTERM, signal_handler);
    signal(SIGPIPE, SIG_IGN);
    // 初始化数据库连接
    if(!DatabaseHandler::getInstance().init("tcp://127.0.0.1:3306", "chatuser", "123456", "chatroom",3306)){
        std::cerr << "数据库初始化失败，无法启动服务器" << std::endl;
        return -1;
    }
    std::cout<< "数据库初始化成功" << std::endl;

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
    ThreadPool pool(4); //创建4个线程
    SerializedExecutor executor(pool);  
    // 1. 创建 epoll 实例
    epoll_fd = epoll_create(1);
    handle_error(epoll_fd, "epoll_create");

    // 2. 将监听 socket 加入 epoll
    struct epoll_event ev;
    ev.events = EPOLLIN;       // 水平触发（默认）
    ev.data.fd = serverfd;
    handle_error(epoll_ctl(epoll_fd, EPOLL_CTL_ADD, serverfd, &ev), "epoll_ctl ADD server");

    init_commands();
    //load_users();//尝试使用数据库代替
    //load_rooms();//用数据库替代，只有有用户时候，房间才激活
    if (rooms.empty()) {
        init_default_room();
        //save_rooms();
    }

    struct epoll_event events[MAX_EVENTS];

    while (1) {
        while(!closed_fds.empty()) {
            int fd = closed_fds.front();
            closed_fds.pop();
            
            // cleanup_connection 内部会调用 epoll_ctl DEL 和 close，
            // 并且会从 fd_to_connections 中 erase 掉这个 fd。
            // 状态和映射一起被清除了，不需要额外擦除 set。
            cleanup_connection(fd); 
        }
        // 3. 等待事件（超时1秒）
        int nfds = epoll_wait(epoll_fd, events, MAX_EVENTS, 1000);
        if (nfds < 0) {
            if (errno == EINTR) continue;
            perror("epoll_wait");
            break;
        }

        // 心跳超时检查（使用 cleanup_connection 统一清理）
        time_t now = time(NULL);
        for (auto it = fd_to_connections.begin(); it != fd_to_connections.end(); ) {
            Connection &conn = it->second;
            if (conn.uid != -1 && (now - conn.last_ping) > 30) {
                printf("UID=%d 心跳超时，断开连接\n", conn.uid);
                send(it->first, "心跳超时，连接断开\n", 20, 0);
                int fd = it->first;
                ++it;                     // 先移动迭代器，避免失效
                cleanup_connection(fd);   // 内部会 erase 并 epoll_ctl DEL
            } else {
                ++it;
            }
        }

        // 4. 处理事件
        for (int i = 0; i < nfds; ++i) {
            int fd = events[i].data.fd;

            // 处理新连接
            if (fd == serverfd) {
                int client_fd = accept(serverfd, (struct sockaddr*)&client_addr, &client_len);
                if (client_fd < 0) {
                    perror("accept");
                    continue;
                }
                if (fd_to_connections.size() >= MAX_CLIENTS) {
                    std::string msg = "聊天室已满，请稍后再试。\n";
                    send(client_fd, msg.c_str(), msg.size(), 0);
                    close(client_fd);
                    continue;
                }
                set_nonblocking(client_fd);
                add_client(client_fd);

                // 将新客户端 fd 加入 epoll
                ev.events = EPOLLIN;
                ev.data.fd = client_fd;
                if (epoll_ctl(epoll_fd, EPOLL_CTL_ADD, client_fd, &ev) < 0) {
                    perror("epoll_ctl ADD client");
                    cleanup_connection(client_fd);
                } else {
                    printf("新客户端 fd=%d 接入\n", client_fd);
                }
                continue;
            }
            // 处理已有连接的数据
            auto it = fd_to_connections.find(fd);
            if (it == fd_to_connections.end()) {
                // 不在连接池中，从 epoll 移除并关闭
                epoll_ctl(epoll_fd, EPOLL_CTL_DEL, fd, NULL);
                close(fd);
                continue;
            }
            if (it->second.pending_close) {
                // 正在关闭中，忽略此次事件
                continue;
            }
            Connection &conn = it->second;

            char buffer[BUFFER_SIZE];
            int bytes = recv(fd, buffer, sizeof(buffer)-1, 0);
            if (bytes <= 0) {
                printf("fd=%d 断开连接\n", fd);
                cleanup_connection(fd);
                continue;
            }

            buffer[bytes] = '\0';
            conn.recv_buffer.append(buffer, bytes);
            conn.last_ping = time(NULL);

            // 处理粘包
            size_t pos;
            bool conn_closed = false;
            while (!conn_closed && (pos = conn.recv_buffer.find('\n')) != std::string::npos) {
                std::string line = conn.recv_buffer.substr(0, pos);
                conn.recv_buffer.erase(0, pos + 1);
                std::cout << "[收包调试] 当前解析出的原始数据: " << line << std::endl;
                try {
                    json j = json::parse(line);
                    int uid = conn.uid;  // 注意 conn 是引用，在 lambda 捕获时要小心生命周期
                    if (uid == -1) {
                        // 未登录用户（登录/注册）直接交给线程池
                        pool.enqueue(handle_packet, fd, j);
                    } else {
                        // 已登录用户使用序列化执行器
                        executor.submit(uid, handle_packet, fd, j);
                    }
                } catch (const std::exception &e) {
                    std::cerr << "JSON 解析错误: " << e.what() << std::endl;
                    send(fd, "ERR 数据格式错误\n", 20, 0);
                }
            }
        }
    }

    save_users();
    //save_rooms();
    close(serverfd);
    close(epoll_fd);
    return 0;
}
void save_users(){
    for(auto &pair : uid_to_connections){
        int uid = pair.first;
        Connection *conn = pair.second;
        DatabaseHandler::getInstance().updateUserRoom(uid, uid_to_connections[uid]->current_room_id);
    }
}
void push_to_close_queue(int fd) {
    // 加锁保护队列
    std::lock_guard<std::mutex> lock(close_mtx);
    
    // ★ 先在连接池里标记状态
    auto it = fd_to_connections.find(fd);
    if (it != fd_to_connections.end()) {
        it->second.pending_close = true;
    }
    
    // 再入队
    closed_fds.push(fd);
}