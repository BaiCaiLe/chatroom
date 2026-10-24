#include "server.h"
#include "protocol.h"

#include <sys/eventfd.h>
#include <cstdint>

using json = nlohmann::json;

#define MAX_EVENTS 1024

int epoll_fd;

void handle_error(int val, const char *msg) {
    if (val < 0) {
        perror(msg);
        exit(EXIT_FAILURE);
    }
}

// self-pipe：信号处理函数里只允许调异步信号安全函数（write 是），
// 写一字节唤醒 epoll，实际退出工作交给主循环做（修复 TSan signal-unsafe 报警）
static int sig_pipe[2] = {-1, -1};

void signal_handler(int sig) {
    (void)sig;
    if (sig_pipe[1] >= 0) {
        ssize_t r = write(sig_pipe[1], "x", 1);
        (void)r;
    }
}

void set_nonblocking(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) {
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
}

// 清理连接（只由主线程调用，或 worker 通过 push_to_close_queue 间接触发）
//
// P0 锁设计（关键）：
//   1. 先从连接表【共享锁】里读出 uid / room_id 快照；
//   2. 再处理房间成员移除（rooms 锁体系，与原有规则一致）；
//   3. 最后持 conn_map_mtx【独占锁】执行 erase + close。
//      独占锁必须等所有在途发送（持共享锁）完成才能拿到，
//      因此绝不会出现"别的线程还在 send，这里已经 close"的竞态。
void cleanup_connection(int fd) {
    int uid = -1;
    int room_id = -1;
    {
        std::shared_lock<std::shared_mutex> map_lock(conn_map_mtx);
        auto it = fd_to_connections.find(fd);
        if (it == fd_to_connections.end() || !it->second) return;
        uid = it->second->uid;
        room_id = it->second->current_room_id;
    }

    // 尽力把 outbox 里剩下的消息写出去再关：心跳超时/踢人/exit 这类路径
    // 都是"先入队一句告别，再立刻清理"，不 flush 的话客户端永远收不到。
    // 非阻塞 send，写不完就算了（对端已经不在了才走这里）。
    flush_outbox(fd);

    // 顶替检查：本 fd 的清理可能因 push_to_close_queue 延迟执行（如重复登录踢旧连接），
    // 此时同一 uid 的新连接可能已注册。若 uid 当前对应的 fd 已不是本 fd，
    // 则跳过房间成员移除与 DB 保存（新连接已重建这些状态），只删本 fd 自己的记录
    bool superseded = false;
    if (uid != -1) {
        std::shared_lock<std::shared_mutex> map_lock(conn_map_mtx);
        auto it = uid_to_fd.find(uid);
        superseded = (it != uid_to_fd.end() && it->second != fd);
    }

    // 从所在房间的在线成员中移除（补上 rooms_mtx 独占锁：原代码此处裸操作容器）
    if (!superseded && room_id >= 0) {
        // 临界区前再复查一次顶替状态，尽量压缩窗口期：
        // 若新连接已注册并重新进房，就不该把 uid 从房间移除
        {
            std::shared_lock<std::shared_mutex> map_lock(conn_map_mtx);
            auto it = uid_to_fd.find(uid);
            superseded = (it != uid_to_fd.end() && it->second != fd);
        }
    }
    if (!superseded && room_id >= 0) {
        std::unique_lock<std::shared_mutex> rooms_lock(rooms_mtx);
        // C++17 extract：把房间节点从 map 里摘除但不销毁，销毁推迟到
        // 房间锁退场之后（句柄声明在外层：内层作用域先结束，
        // room_lock 放锁时对象还活在句柄里）
        std::unordered_map<int, RoomSession>::node_type dead_room;
        {
            auto rooms_it = rooms.find(room_id);
            if (rooms_it != rooms.end()) {
                std::unique_lock<std::shared_mutex> room_lock(rooms_it->second.mtx);
                if (rooms_it->second.online_members_uid.find(uid) != rooms_it->second.online_members_uid.end()) {
                    rooms_it->second.online_members_uid.erase(uid);
                    if (rooms_it->second.online_members_uid.empty() && room_id != defaultRoomId) {
                        // 房间空了，解散：只摘除不销毁。
                        // 直接 erase 会销毁仍被 room_lock 持有的 mutex（TSan UAF）
                        dead_room = rooms.extract(rooms_it);
                    }
                }
            }
        }   // room_lock 在此放锁，RoomSession 仍活在 dead_room 里
        if (dead_room) {
            // 此时房间已从 map 摘除（其他线程再也查不到它），同步清理房间名表
            std::unique_lock<std::shared_mutex> name_lock(roomNameToId_mtx);
            auto name_it = roomNameToId.find(dead_room.mapped().name);
            if (name_it != roomNameToId.end()) roomNameToId.erase(name_it);
            std::cout << "房间 " << room_id << " 不占用内存" << std::endl;
        }
    }   // dead_room 在此销毁：mutex 已无人持有，安全 ✅

    if (!superseded && uid != -1) {
        // 保存用户房间位置（在拿独占锁之前做 DB 调用，避免独占锁内阻塞 I/O）
        DatabaseHandler::getInstance().updateUserRoom(uid, room_id);
    }

    {
        std::unique_lock<std::shared_mutex> map_lock(conn_map_mtx);
        fd_to_uid.erase(fd);
        fd_to_connections.erase(fd);
        if (uid != -1) {
            // uid 键的记录先核对归属再删：若已被同 uid 新连接顶替则保留。
            // 注意：核对必须在当前临界区内做（之前在外层快照式检查存在窗口期，
            // 窗口内新连接刚注册就被这里误删 → 悬垂指针 heap-use-after-free）
            bool still_mine = false;
            auto uid_it = uid_to_fd.find(uid);
            if (uid_it != uid_to_fd.end() && uid_it->second == fd) {
                still_mine = true;
                uid_to_fd.erase(uid_it);
            }
            if (still_mine) {
                // 与 uid_to_fd 同进退：uid 已不属于本 fd 时，
                // uid_to_connections 里存的是新连接的指针，绝不能删。
                // shared_ptr 化后：erase 只减引用计数，在途任务持拷贝保活
                auto conn_it = uid_to_connections.find(uid);
                if (conn_it != uid_to_connections.end()) {
                    uid_to_connections.erase(conn_it);
                }
            }
        }
    }
    // 用户同一时刻只在一个房间，上面的 erase 已覆盖成员移除，

    epoll_ctl(epoll_fd, EPOLL_CTL_DEL, fd, NULL);
    close(fd);
    printf("连接 fd=%d 已清理\n", fd);
}

// 主线程专用：按需给连接加减 EPOLLOUT 关注位。
// 只有 outbox 还有积压时才关心可写，排空后立刻摘掉；
// 否则水平触发的 EPOLLOUT 会一直就绪，把 epoll_wait 变成忙等。
static void set_write_interest(Connection &conn, bool on) {
    if (conn.write_interest == on) return;
    struct epoll_event ev;
    ev.events = EPOLLIN | (on ? EPOLLOUT : 0);
    ev.data.fd = conn.fd;
    if (epoll_ctl(epoll_fd, EPOLL_CTL_MOD, conn.fd, &ev) < 0) {
        perror("epoll_ctl MOD");
        return;
    }
    conn.write_interest = on;
}

// 主线程专用：把所有有积压的连接扫一遍并尽量写出。
// 只由 eventfd 唤醒触发（确实有 worker 入过队），不用每轮空扫全表。
static void flush_pending_writes() {
    std::vector<std::shared_ptr<Connection>> pending;
    {
        std::shared_lock<std::shared_mutex> map_lock(conn_map_mtx);
        pending.reserve(fd_to_connections.size());
        for (auto &pair : fd_to_connections) {
            if (!pair.second || pair.second->pending_close) continue;
            if (pair.second->outbox_bytes.load(std::memory_order_relaxed) == 0) continue;
            pending.push_back(pair.second);
        }
    }
    for (auto &conn : pending) {
        FlushResult r = flush_outbox(conn->fd);
        if (r == FlushResult::ERROR) {
            push_to_close_queue(conn->fd);   // 对端已坏，交给关闭队列统一清理
            continue;
        }
        set_write_interest(*conn, r == FlushResult::PENDING);
    }
}

int main() {
    signal(SIGINT, signal_handler);
    signal(SIGTERM, signal_handler);
    signal(SIGPIPE, SIG_IGN);

    if (!DatabaseHandler::getInstance().init("tcp://127.0.0.1:3306", "chatuser", "123456", "chatroom", 3306)) {
        std::cerr << "数据库初始化失败，无法启动服务器" << std::endl;
        return -1;
    }
    std::cout << "数据库初始化成功" << std::endl;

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
    ThreadPool pool(4);
    SerializedExecutor executor(pool);

    epoll_fd = epoll_create(1);
    handle_error(epoll_fd, "epoll_create");

    struct epoll_event ev;
    ev.events = EPOLLIN;
    ev.data.fd = serverfd;
    handle_error(epoll_ctl(epoll_fd, EPOLL_CTL_ADD, serverfd, &ev), "epoll_ctl ADD server");

    // self-pipe 读端注册进 epoll：收到退出信号时 epoll_wait 立即返回，实现优雅退出
    handle_error(pipe(sig_pipe), "pipe");
    set_nonblocking(sig_pipe[0]);
    set_nonblocking(sig_pipe[1]);
    ev.events = EPOLLIN;
    ev.data.fd = sig_pipe[0];
    handle_error(epoll_ctl(epoll_fd, EPOLL_CTL_ADD, sig_pipe[0], &ev), "epoll_ctl ADD sig_pipe");

    // outbox 唤醒通道：worker 入队后 write 一次计数，epoll_wait 立刻醒来去 flush
    send_wakeup_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    handle_error(send_wakeup_fd, "eventfd");
    ev.events = EPOLLIN;
    ev.data.fd = send_wakeup_fd;
    handle_error(epoll_ctl(epoll_fd, EPOLL_CTL_ADD, send_wakeup_fd, &ev), "epoll_ctl ADD eventfd");

    init_commands();

    if (rooms.empty()) {
        init_default_room();
    }

    struct epoll_event events[MAX_EVENTS];

    bool shutdown_requested = false;
    while (!shutdown_requested) {
        // 排空关闭队列：消费端同样必须持 close_mtx（生产端 push 持锁），
        // 否则队列结构的读写并发就是数据竞争（TSan 报警点）。
        // 锁内只出队一个，cleanup 在锁外做，不阻塞生产端
        while (true) {
            int close_fd = -1;
            {
                std::lock_guard<std::mutex> lock(close_mtx);
                if (closed_fds.empty()) break;
                close_fd = closed_fds.front();
                closed_fds.pop();
            }
            cleanup_connection(close_fd);
        }

        int nfds = epoll_wait(epoll_fd, events, MAX_EVENTS, 1000);
        if (nfds < 0) {
            if (errno == EINTR) continue;
            perror("epoll_wait");
            break;
        }

        // ---------- 心跳超时检测 ----------
        // P0：先在共享锁内收集超时 fd 快照，放锁后再清理。
        // 不能在持锁期间调 cleanup_connection：cleanup 要拿独占锁，
        // 与本线程手里的共享锁互斥，会自死锁。
        time_t now = time(NULL);
        std::vector<int> timeout_fds;
        {
            std::shared_lock<std::shared_mutex> map_lock(conn_map_mtx);
            for (auto &pair : fd_to_connections) {
                if (!pair.second) continue;
                Connection &conn = *pair.second;
                if (conn.uid != -1 && (now - conn.last_ping) > 30) {
                    timeout_fds.push_back(pair.first);
                }
            }
        }
        for (int fd : timeout_fds) {
            printf("心跳超时，断开连接 fd=%d\n", fd);
            sys_event_fd(fd, "HEARTBEAT_TIMEOUT", "心跳超时，连接断开");
            cleanup_connection(fd);
        }

        for (int i = 0; i < nfds; ++i) {
            int fd = events[i].data.fd;

            if (fd == sig_pipe[0]) {
                // 退出信号：排空管道字节后优雅退出（实际工作在锁外、信号外做）
                char drain[64];
                while (read(sig_pipe[0], drain, sizeof(drain)) > 0) {}
                std::cout << "\n[系统] 收到退出信号，保存状态..." << std::endl;
                shutdown_requested = true;
                break;
            }

            if (fd == send_wakeup_fd) {
                // 有新消息入队：先把计数清掉（水平触发，不清就一直就绪），
                // 再统一扫一遍待发队列把能写的都写出去。
                // 清计数和 flush 必须在同一处：拆到循环开头的话计数已被清空，
                // 下一轮读不到非零值就永远不会 flush。
                uint64_t cnt = 0;
                while (read(send_wakeup_fd, &cnt, sizeof(cnt)) > 0) {}
                flush_pending_writes();
                continue;
            }

            if (fd == serverfd) {
                int client_fd = accept(serverfd, (struct sockaddr*)&client_addr, &client_len);
                if (client_fd < 0) {
                    perror("accept");
                    continue;
                }
                if (fd_to_connections.size() >= MAX_CLIENTS) {
                    sys_event_fd(client_fd, errc::SERVER_FULL, "聊天室已满，请稍后再试。");
                    close(client_fd);
                    continue;
                }
                set_nonblocking(client_fd);
                add_client(client_fd);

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

            // 锁内拷一份 shared_ptr 保活：后续处理期间即使 cleanup 并发
            // 把连接从表里 erase，对象也不会被销毁（TSan UAF 修复）
            std::shared_ptr<Connection> conn;
            {
                std::shared_lock<std::shared_mutex> map_lock(conn_map_mtx);
                auto it = fd_to_connections.find(fd);
                if (it == fd_to_connections.end()) {
                    epoll_ctl(epoll_fd, EPOLL_CTL_DEL, fd, NULL);
                    close(fd);
                    continue;
                }
                conn = it->second;
            }
            if (!conn || conn->pending_close) {
                continue;
            }

            // 可写事件：说明之前 EAGAIN 的积压现在能继续写了
            if (events[i].events & EPOLLOUT) {
                FlushResult r = flush_outbox(fd);
                if (r == FlushResult::ERROR) {
                    cleanup_connection(fd);
                    continue;
                }
                set_write_interest(*conn, r == FlushResult::PENDING);
            }
            if (!(events[i].events & EPOLLIN)) continue;

            char buffer[BUFFER_SIZE];
            int bytes = recv(fd, buffer, sizeof(buffer) - 1, 0);
            if (bytes <= 0) {
                printf("fd=%d 断开连接\n", fd);
                cleanup_connection(fd);
                continue;
            }

            buffer[bytes] = '\0';
            conn->recv_buffer.append(buffer, bytes);
            conn->last_ping = time(NULL);

            size_t pos;
            bool conn_closed = false;
            while (!conn_closed && (pos = conn->recv_buffer.find('\n')) != std::string::npos) {
                std::string line = conn->recv_buffer.substr(0, pos);
                conn->recv_buffer.erase(0, pos + 1);
                std::cout << "[收包调试] 当前解析出的原始数据: " << line << std::endl;
                try {
                    json j = json::parse(line);
                    // P0：uid 在共享锁内读取快照（worker 认证时会写 conn.uid）
                    int uid;
                    {
                        std::shared_lock<std::shared_mutex> map_lock(conn_map_mtx);
                        auto it2 = fd_to_connections.find(fd);
                        uid = (it2 != fd_to_connections.end() && it2->second) ? it2->second->uid : -1;
                    }
                    if (uid == -1) {
                        pool.enqueue(handle_packet, fd, j);
                    } else {
                        executor.submit(uid, handle_packet, fd, j);
                    }
                } catch (const std::exception &e) {
                    std::cerr << "JSON 解析错误: " << e.what() << std::endl;
                    sys_event_fd(fd, errc::FORMAT_INVALID, "数据格式错误");
                }
            }
        }
    }

    executor.shutdown();   // 等在途任务全部完成，再析构（否则 worker 会碰已释放的队列）
    save_users();
    close(serverfd);
    close(epoll_fd);
    if (send_wakeup_fd >= 0) close(send_wakeup_fd);
    return 0;
}

void save_users() {
    std::shared_lock<std::shared_mutex> map_lock(conn_map_mtx);
    for (auto &pair : uid_to_connections) {
        int uid = pair.first;
        if (!pair.second) continue;
        DatabaseHandler::getInstance().updateUserRoom(uid, pair.second->current_room_id);
    }
}

void push_to_close_queue(int fd) {
    std::lock_guard<std::mutex> lock(close_mtx);

    std::shared_lock<std::shared_mutex> map_lock(conn_map_mtx);
    auto it = fd_to_connections.find(fd);
    if (it != fd_to_connections.end() && it->second) {
        it->second->pending_close = true;
    }

    closed_fds.push(fd);
}
