#include "server.h"
#include "protocol.h"
#include "tls.h"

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

// 两个监听口：9443 原生 TLS（正常入口）、8009 明文只绑本机
// （给冒烟脚本和 stunnel 回连用，不对局域网暴露明文）
static const int PLAIN_PORT = 8009;
static const int TLS_PORT   = 9443;
static int plain_listen_fd = -1;
static int tls_listen_fd = -1;

static int make_listener(int port, const char *bind_addr) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    handle_error(fd, "socket");

    int opt = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = inet_addr(bind_addr);

    handle_error(bind(fd, (struct sockaddr*)&addr, sizeof(addr)), "bind");
    handle_error(listen(fd, 5), "listen");
    return fd;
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
    std::shared_ptr<Connection> dying;
    {
        std::shared_lock<std::shared_mutex> map_lock(conn_map_mtx);
        auto it = fd_to_connections.find(fd);
        if (it == fd_to_connections.end() || !it->second) return;
        dying = it->second;
        uid = dying->uid;
        room_id = dying->current_room_id;
    }

    // 尽力把 outbox 里剩下的消息写出去再关：心跳超时/踢人/exit 这类路径
    // 都是"先入队一句告别，再立刻清理"，不 flush 的话客户端永远收不到。
    // 非阻塞 send/SSL_write，写不完就算了（对端已经不在了才走这里）。
    FlushResult flushed = flush_outbox(fd);

    // SSL 必须在最后一次 flush 之后释放（flush 走的就是 SSL_write），
    // 且 SSL_free 不关 fd —— fd 仍由本函数末尾 close。
    // close_notify 只在数据排空后发：outbox 还有积压说明对端根本不收了，别让 close_notify 插队
    if (dying->ssl) {
        if (flushed == FlushResult::DRAINED) tls_shutdown(dying->ssl);
        tls_free(dying->ssl);
        dying->ssl = nullptr;
    }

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
// "要可写"的来源：TLS 握手在等可写、读路径被 WANT_WRITE 卡住、outbox 还有积压。
// 例外：SSL_write 明确在等可读（tls_want_read）时不能只看积压，
// 否则水平触发的 EPOLLOUT 会一直就绪、epoll_wait 变成忙等。
// 都不需要时立刻摘掉关注位。
static void refresh_write_interest(Connection &conn) {
    bool want = conn.tls_want_write ||
                (conn.outbox_bytes.load(std::memory_order_relaxed) > 0 && !conn.tls_want_read);
    if (conn.write_interest == want) return;
    struct epoll_event ev;
    ev.events = EPOLLIN | (want ? EPOLLOUT : 0);
    ev.data.fd = conn.fd;
    if (epoll_ctl(epoll_fd, EPOLL_CTL_MOD, conn.fd, &ev) < 0) {
        perror("epoll_ctl MOD");
        return;
    }
    conn.write_interest = want;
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
        refresh_write_interest(*conn);
    }
}

// 主线程专用：读空一个连接当前可读的数据，按行切包分发给线程池。
// 明文走 recv，TLS 走 SSL_read；两者都在非阻塞 fd 上循环到"没数据了"为止，
// 因为 TLS 可能已经攒了多批解密数据而 socket 上没有新事件（SSL_pending）。
// 返回 false 表示连接已经被清理，调用方必须立刻停手。
static bool read_and_dispatch(int fd, const std::shared_ptr<Connection> &conn,
                              ThreadPool &pool, SerializedExecutor &executor) {
    char buffer[BUFFER_SIZE];
    const size_t MAX_BYTES_PER_WAKEUP = 256 * 1024;   // 防止单个狂发的连接一直占着主循环
    size_t total = 0;

    while (total < MAX_BYTES_PER_WAKEUP) {
        ssize_t n = 0;

        if (!conn->ssl) {
            n = ::recv(fd, buffer, sizeof(buffer) - 1, 0);
            if (n < 0) {
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                printf("fd=%d 读错误：%s\n", fd, strerror(errno));
                cleanup_connection(fd);
                return false;
            }
            if (n == 0) {
                printf("fd=%d 对端关闭连接\n", fd);
                cleanup_connection(fd);
                return false;
            }
        } else {
            bool want_write = false;
            std::string read_err;
            // 这次读本身就是"可读到了"的回应：写侧等可读的标记可以清了
            conn->tls_want_read = false;
            TlsIoResult r = tls_read(conn->ssl, buffer, sizeof(buffer) - 1, n, want_write, read_err);
            if (r == TlsIoResult::RETRY) {
                conn->tls_want_write = want_write;   // 极少数情况 SSL_read 要先写（重协商等）
                break;
            }
            if (r == TlsIoResult::CLOSED) {
                printf("fd=%d 对端关闭 TLS 连接\n", fd);
                cleanup_connection(fd);
                return false;
            }
            if (r == TlsIoResult::ERROR) {
                printf("fd=%d TLS 读错误：%s\n", fd, read_err.c_str());
                cleanup_connection(fd);
                return false;
            }
        }

        total += static_cast<size_t>(n);
        conn->recv_buffer.append(buffer, static_cast<size_t>(n));
        conn->last_ping = time(NULL);

        size_t pos;
        while ((pos = conn->recv_buffer.find('\n')) != std::string::npos) {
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
    return true;
}

int main() {
    signal(SIGINT, signal_handler);
    signal(SIGTERM, signal_handler);
    signal(SIGPIPE, SIG_IGN);

    if (!DatabaseHandler::getInstance().initFromEnv()) {
        std::cerr << "数据库初始化失败，无法启动服务器（检查 CHATROOM_DB_* 环境变量）" << std::endl;
        return -1;
    }
    std::cout << "数据库初始化成功" << std::endl;

    struct sockaddr_in client_addr;
    socklen_t client_len = sizeof(client_addr);

    // 证书/私钥路径可用环境变量覆盖，默认在 ~/chatroom/deploy/certs（私钥不入库）
    const char *cert_env = getenv("CHATROOM_CERT");
    const char *key_env = getenv("CHATROOM_KEY");
    const char *home = getenv("HOME");
    std::string cert_base = home ? std::string(home) + "/chatroom/deploy/certs" : "deploy/certs";
    std::string cert_path = cert_env ? cert_env : cert_base + "/chatroom.crt";
    std::string key_path = key_env ? key_env : cert_base + "/chatroom.key";

    std::string tls_err;
    if (!tls_init(cert_path, key_path, tls_err)) {
        std::cerr << "TLS 初始化失败：" << tls_err << std::endl;
        return -1;
    }

    plain_listen_fd = make_listener(PLAIN_PORT, "127.0.0.1");
    tls_listen_fd = make_listener(TLS_PORT, "0.0.0.0");

    printf("聊天室服务器启动：明文 %d（仅本机）/ TLS %d，等待连接...\n", PLAIN_PORT, TLS_PORT);
    ThreadPool pool(4);
    SerializedExecutor executor(pool);

    epoll_fd = epoll_create(1);
    handle_error(epoll_fd, "epoll_create");

    struct epoll_event ev;
    ev.events = EPOLLIN;
    ev.data.fd = plain_listen_fd;
    handle_error(epoll_ctl(epoll_fd, EPOLL_CTL_ADD, plain_listen_fd, &ev), "epoll_ctl ADD plain listener");

    ev.events = EPOLLIN;
    ev.data.fd = tls_listen_fd;
    handle_error(epoll_ctl(epoll_fd, EPOLL_CTL_ADD, tls_listen_fd, &ev), "epoll_ctl ADD tls listener");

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
            // 队列里可能有同一个 fd 的多条记录（多个 worker 各自判定要关）。
            // 第一次 cleanup 已经 erase + close，之后的记录对应的 fd 号可能
            // 已被系统复用给新连接，再 cleanup 就会误杀别人。
            // 只认"表里还在且确实标了 pending_close"的，其余丢弃。
            bool still_closing = false;
            {
                std::shared_lock<std::shared_mutex> map_lock(conn_map_mtx);
                auto it = fd_to_connections.find(close_fd);
                still_closing = (it != fd_to_connections.end() && it->second &&
                                 it->second->pending_close.load(std::memory_order_relaxed));
            }
            if (still_closing) cleanup_connection(close_fd);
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
                } else if (conn.uid == -1 && (now - conn.connected_at) > 10) {
                    // 还没认证的连接（含 TLS 握手走到一半就挂住的）从接入时刻算超时。
                    // 这类连接 uid 还是 -1，没有心跳可依赖，不设上限就能永久占着 fd
                    timeout_fds.push_back(pair.first);
                }
            }
        }
        for (int fd : timeout_fds) {
            printf("连接超时（心跳/未认证），断开 fd=%d\n", fd);
            sys_event_fd(fd, "HEARTBEAT_TIMEOUT", "连接超时，请重新连接");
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

            if (fd == plain_listen_fd || fd == tls_listen_fd) {
                bool from_tls = (fd == tls_listen_fd);
                int client_fd = accept(fd, (struct sockaddr*)&client_addr, &client_len);
                if (client_fd < 0) {
                    perror("accept");
                    continue;
                }
                if (fd_to_connections.size() >= MAX_CLIENTS) {
                    // 这条连接还没入表、也没进 epoll，用不了 outbox（本函数返回后
                    // 没人会 flush 它）。明文连接直接 ::send 一次尽力而为；
                    // TLS 连接此时握手都还没开始，加密不出去，只能记日志后关闭
                    if (!from_tls) {
                        std::string line = sys_event_line(errc::SERVER_FULL, "聊天室已满，请稍后再试。");
                        ssize_t n = ::send(client_fd, line.data(), line.size(), MSG_NOSIGNAL);
                        printf("拒接 fd=%d（已满），SERVER_FULL %s\n", client_fd,
                               n == (ssize_t)line.size() ? "已送达" : "发送失败");
                    } else {
                        printf("拒接 fd=%d（已满），TLS 连接无法下发 SERVER_FULL，直接关闭\n", client_fd);
                    }
                    close(client_fd);
                    continue;
                }
                set_nonblocking(client_fd);
                if (add_client(client_fd, from_tls) < 0) {
                    close(client_fd);   // add_client 失败时表里没有记录，fd 由这里关
                    continue;
                }

                ev.events = EPOLLIN;
                ev.data.fd = client_fd;
                if (epoll_ctl(epoll_fd, EPOLL_CTL_ADD, client_fd, &ev) < 0) {
                    perror("epoll_ctl ADD client");
                    cleanup_connection(client_fd);
                } else {
                    printf("新客户端 fd=%d 接入（%s）\n", client_fd, from_tls ? "TLS" : "明文");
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
                    // 表里没有说明连接已被清理，fd 可能已关闭、甚至被系统复用给
                    // 新连接。这里再 DEL/close 就是老 bug：二次 close 会误杀复用后的 fd。
                    // epoll 在 fd 关闭时会自动摘掉注册，什么都不做才安全
                    continue;
                }
                conn = it->second;
            }
            if (!conn || conn->pending_close) {
                continue;
            }

            // 握手阶段：EPOLLIN / EPOLLOUT 都只用来推进 SSL_accept，不碰业务数据
            if (conn->tls_state == TlsState::HANDSHAKING) {
                std::string tls_err;
                bool want_write = false;
                TlsResult tr = tls_handshake_step(conn->ssl, want_write, tls_err);
                if (tr == TlsResult::ESTABLISHED) {
                    printf("TLS 握手完成 fd=%d：%s\n", fd, tls_desc(conn->ssl).c_str());
                    conn->tls_state = TlsState::READY;
                    conn->tls_want_write = false;
                    // 握手可能是在 EPOLLOUT 事件上完成的（SSL_accept 还有待写数据时，
                    // 只有 socket 可写才会再次触发它）。此时 SSL 缓冲区里可能已经躺着
                    // 客户端握手后立刻发的第一条包——TLS1.3 常把它和 Finished 粘在一个
                    // TCP 段里，socket 上不会再有新的 EPOLLIN，不主动读就会一直卡住。
                    if (!read_and_dispatch(fd, conn, pool, executor)) continue;
                    refresh_write_interest(*conn);
                    continue;
                } else if (tr == TlsResult::WANT) {
                    conn->tls_want_write = want_write;
                    refresh_write_interest(*conn);
                    continue;
                } else {
                    printf("TLS 握手失败 fd=%d：%s\n", fd, tls_err.c_str());
                    cleanup_connection(fd);
                    continue;
                }
            }

            // 可写事件：说明之前 EAGAIN 的积压现在能继续写了；
            // 也可能是 SSL_read 之前返回 WANT_WRITE，需要重试一次读
            if (events[i].events & EPOLLOUT) {
                bool retry_read = (conn->tls_state == TlsState::READY && conn->tls_want_write);
                conn->tls_want_write = false;   // 可写已到，重试后才能知道还需不需要
                FlushResult r = flush_outbox(fd);
                if (r == FlushResult::ERROR) {
                    cleanup_connection(fd);
                    continue;
                }
                if (retry_read && !read_and_dispatch(fd, conn, pool, executor)) continue;
                refresh_write_interest(*conn);
            }
            if (!(events[i].events & EPOLLIN)) continue;

            if (!read_and_dispatch(fd, conn, pool, executor)) continue;
            refresh_write_interest(*conn);
        }
    }

    executor.shutdown();   // 等在途任务全部完成，再析构（否则 worker 会碰已释放的队列）
    save_users();
    close(plain_listen_fd);
    close(tls_listen_fd);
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

    {
        std::shared_lock<std::shared_mutex> map_lock(conn_map_mtx);
        auto it = fd_to_connections.find(fd);
        if (it != fd_to_connections.end() && it->second) {
            // 置位必须和 post_to_fd 复查用同一把 outbox 锁：
            // 否则"post 刚复查完 pending_close=false"与"这里置位"可以交错，
            // 消息就会入队到一个正在关闭的连接上，永远发不出去
            std::lock_guard<std::mutex> out_lock(it->second->outbox_mtx);
            it->second->pending_close = true;
        }
    }

    closed_fds.push(fd);
}
