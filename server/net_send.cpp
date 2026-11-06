#include "net_send.h"
#include "globals.h"
#include "server.h"
#include "tls.h"

#include <sys/socket.h>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <shared_mutex>
#include <mutex>

// 每条连接最多积压 1MB，避免收得慢的客户端让待发队列无限增长。
static const size_t MAX_OUTBOX_BYTES = 1u << 20;

// eventfd 是通知主线程的“门铃”；真正的消息在 outbox，不在这个计数器里。
static void wake_reactor() {
    if (send_wakeup_fd < 0) return;   // 通知通道尚未建立时，不向无效 fd 写入。
    uint64_t one = 1;
    // 写入的是一个 64 位的 1，让计数加一；多个通知可以由主线程合并处理。
    ssize_t n = ::write(send_wakeup_fd, &one, sizeof(one));
    (void)n;   // 当前实现忽略写入结果；写失败不会在这里补发通知。
}

// worker 和主线程都可调用；这里只登记待发数据，不执行 send 或 SSL_write。
void post_to_fd(int fd, const std::string& msg) {
    if (msg.empty()) return;

    // 拷贝 shared_ptr 保住连接对象的生命，但不等于保证 socket 仍然打开。
    std::shared_ptr<Connection> conn;
    {
        // 连接表锁只用于查找；放开后再拿队列锁，不占着全局表锁操作队列。
        std::shared_lock<std::shared_mutex> map_lock(conn_map_mtx);
        auto it = fd_to_connections.find(fd);
        if (it == fd_to_connections.end() || !it->second) return;
        conn = it->second;
    }

    bool over_limit = false;
    {
        // 入队、flush 和关闭标记设置，都使用这条连接自己的 outbox_mtx。
        std::lock_guard<std::mutex> out_lock(conn->outbox_mtx);
        // “检查未关闭 + 入队”必须在同一段锁内，关闭侧不能在中间改变标记。
        if (conn->pending_close.load(std::memory_order_relaxed)) return;

        // 水位统计尚未被 send/SSL_write 接受的字节，也包括队首消息剩下的部分。
        size_t projected = conn->outbox_bytes.load(std::memory_order_relaxed) + msg.size();
        if (projected <= MAX_OUTBOX_BYTES) {
            // 队列和水位在锁内一起更新；atomic 另供主线程在锁外判断是否有积压。
            conn->outbox_bytes.store(projected, std::memory_order_relaxed);
            // 保存字符串副本，调用方的局部 msg 销毁后，待发数据仍然有效。
            conn->outbox.push_back(msg);
        } else {
            // 超限的新消息不入队，避免先消耗更多内存再决定关闭。
            over_limit = true;
        }
    }

    // 关闭函数也会拿 outbox_mtx，必须先释放上面的锁，避免自己等待自己。
    if (over_limit) {
        printf("[send] fd=%d 待发积压将超过 %zu 字节，判定对端失联，断开\n", fd, MAX_OUTBOX_BYTES);
        push_to_close_queue(fd);   // 只标记并登记关闭，真正 cleanup/close 由主线程完成。
    }
    // 入队后通知主线程发送；超限后也通知它尽快检查关闭队列，不必等超时。
    wake_reactor();
}

// 业务层按用户找连接；没有在线映射时直接丢弃，不在这里保存离线消息。
void post_to_uid(int uid, const std::string& msg) {
    int fd = -1;
    {
        std::shared_lock<std::shared_mutex> map_lock(conn_map_mtx);
        auto it = uid_to_fd.find(uid);
        if (it == uid_to_fd.end()) return;
        fd = it->second;
    }
    // post_to_fd 会再次拿连接表锁，因此必须先放锁；这两次查表不是原子操作。
    post_to_fd(fd, msg);
}

// 仅由主线程调用，尽量把 outbox 写进 socket；成功写入不等于客户端已经收到。
FlushResult flush_outbox(int fd) {
    std::shared_ptr<Connection> conn;
    {
        std::shared_lock<std::shared_mutex> map_lock(conn_map_mtx);
        auto it = fd_to_connections.find(fd);
        if (it == fd_to_connections.end() || !it->second) return FlushResult::DRAINED;
        conn = it->second;
    }

    // 握手靠主循环推进；这里的 DRAINED 表示跳过业务写，不是断言队列一定为空。
    if (conn->ssl && conn->tls_state != TlsState::READY) return FlushResult::DRAINED;

    // flush 会改队首和发送偏移，必须与 worker 入队互斥；网络读写仍只有主线程做。
    std::lock_guard<std::mutex> out_lock(conn->outbox_mtx);
    // 非阻塞意味着不等待网络就绪，并不意味着这一整轮队列处理没有耗时。
    while (!conn->outbox.empty()) {
        // 保留队首原字符串，部分写入后不能直接删除整条消息。
        std::string &front = conn->outbox.front();
        // 例如长度 100、已发 40，剩余就是 60；下一次从偏移 40 处继续。
        size_t remain = front.size() - conn->outbox_off;
        size_t sent = 0;

        if (conn->ssl) {
            ssize_t n = 0;
            bool want_write = false;
            std::string err;
            // tls_write 封装 SSL_write；业务层给的是明文，加密由 OpenSSL 完成。
            TlsIoResult r = tls_write(conn->ssl, front.data() + conn->outbox_off, remain,
                                      n, want_write, err);
            if (r == TlsIoResult::RETRY) {
                // TLS 写也可能先等可读；本次没有确认写入，保持队首和偏移不变。
                conn->tls_want_read = !want_write;
                // 调用方据此选择等 EPOLLIN 或 EPOLLOUT，不能只因有积压就盲目等可写。
                return FlushResult::PENDING;
            }
            if (r != TlsIoResult::OK) {
                printf("[send] fd=%d TLS 写失败：%s\n", fd, err.c_str());
                return FlushResult::ERROR;   // 报告失败，是否立即清理由主线程调用处决定。
            }
            // OpenSSL 允许部分写入，只有确认成功的字节才能计入进度。
            sent = static_cast<size_t>(n);
        } else {
            // MSG_NOSIGNAL 让坏连接报告发送错误，避免 SIGPIPE 默认终止整个进程。
            ssize_t n = ::send(fd, front.data() + conn->outbox_off, remain, MSG_NOSIGNAL);
            if (n > 0) {
                sent = static_cast<size_t>(n);
            } else if (n < 0 && errno == EINTR) {
                continue;   // 被信号打断，没有发送进度，仍从相同位置重试。
            } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                // 发送缓冲区暂时写不进，保留队首；调用方关注可写后再重试。
                return FlushResult::PENDING;
            } else {
                return FlushResult::ERROR;   // EPIPE/ECONNRESET 等不是暂时阻塞，交给调用方清理。
            }
        }

        // 偏移只记录队首的进度；没发完时下一轮不能从字符串开头重复发送。
        conn->outbox_off += sent;
        // 总水位只扣本次成功写入的字节，不是等整条消息结束才一次扣除。
        conn->outbox_bytes.fetch_sub(sent, std::memory_order_relaxed);
        if (conn->outbox_off == front.size()) {
            conn->outbox.pop_front();
            conn->outbox_off = 0;   // 下一条消息尚未发送，偏移必须重新从零开始。
        }
    }
    conn->tls_want_read = false;   // 队列已空，不再为了这次写等待可读事件。
    return FlushResult::DRAINED;
}

// 名字表可能被登录等操作修改，读取时与写入方使用同一个 name_map_mtx。
std::string get_name_of(int uid) {
    std::shared_lock<std::shared_mutex> lock(name_map_mtx);
    auto it = uid_to_name.find(uid);
    if (it == uid_to_name.end()) return "";
    return it->second;   // 返回字符串副本，释放表锁后调用方仍可安全使用。
}
