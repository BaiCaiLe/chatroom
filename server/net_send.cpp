#include "net_send.h"
#include "globals.h"
#include "server.h"     // push_to_close_queue
#include "tls.h"

#include <sys/socket.h>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <shared_mutex>
#include <mutex>

// 单连接待发上限：超过说明对端基本不读了，再攒只会吃内存
static const size_t MAX_OUTBOX_BYTES = 1u << 20;   // 1MB

// worker 入队后唤醒 reactor：epoll_wait 立刻返回，主循环随即 flush_outbox
static void wake_reactor() {
    if (send_wakeup_fd < 0) return;
    uint64_t one = 1;
    ssize_t n = ::write(send_wakeup_fd, &one, sizeof(one));
    (void)n;   // 计数器满（实际不可能）时丢一次唤醒，最迟 1s 的 epoll 超时也能兜住
}

// 按 fd 发送：只入队，不碰 socket
void post_to_fd(int fd, const std::string& msg) {
    if (msg.empty()) return;

    std::shared_ptr<Connection> conn;
    {
        std::shared_lock<std::shared_mutex> map_lock(conn_map_mtx);
        auto it = fd_to_connections.find(fd);
        if (it == fd_to_connections.end() || !it->second) return;  // 连接不存在或已清理
        conn = it->second;
    }

    bool over_limit = false;
    {
        std::lock_guard<std::mutex> out_lock(conn->outbox_mtx);
        // 上一次无锁检查之后 pending_close 可能才被置位，必须在 outbox 锁内
        // 再查一次（push_to_close_queue 也是持这把锁置位），否则消息会入队到
        // 一个已经排队等关闭的连接，永远没人再 flush
        if (conn->pending_close.load(std::memory_order_relaxed)) return;

        size_t projected = conn->outbox_bytes.load(std::memory_order_relaxed) + msg.size();
        if (projected <= MAX_OUTBOX_BYTES) {
            conn->outbox_bytes.store(projected, std::memory_order_relaxed);
            conn->outbox.push_back(msg);
        } else {
            // 超水位就先别入队：真塞进去只会继续吃内存。放锁后再走关闭流程
            over_limit = true;
        }
    }

    if (over_limit) {
        printf("[send] fd=%d 待发积压将超过 %zu 字节，判定对端失联，断开\n", fd, MAX_OUTBOX_BYTES);
        push_to_close_queue(fd);
    }
    wake_reactor();   // 正常入队要 flush；超水位要主线程尽快执行清理
}

// 按 uid 发送（找不到 fd 说明不在线，静默丢弃）
void post_to_uid(int uid, const std::string& msg) {
    int fd = -1;
    {
        std::shared_lock<std::shared_mutex> map_lock(conn_map_mtx);
        auto it = uid_to_fd.find(uid);
        if (it == uid_to_fd.end()) return;
        fd = it->second;
    }
    post_to_fd(fd, msg);
}

// 主线程专用：把 outbox 尽量写出去。
// 内部持 outbox_mtx，但 fd 是非阻塞的，send/SSL_write 不会卡住主循环太长时间。
FlushResult flush_outbox(int fd) {
    std::shared_ptr<Connection> conn;
    {
        std::shared_lock<std::shared_mutex> map_lock(conn_map_mtx);
        auto it = fd_to_connections.find(fd);
        if (it == fd_to_connections.end() || !it->second) return FlushResult::DRAINED;
        conn = it->second;
    }

    // 握手没完成前不能写：SSL_write 在握手态会失败。业务上这之前也没有待发数据
    if (conn->ssl && conn->tls_state != TlsState::READY) return FlushResult::DRAINED;

    std::lock_guard<std::mutex> out_lock(conn->outbox_mtx);
    while (!conn->outbox.empty()) {
        std::string &front = conn->outbox.front();
        size_t remain = front.size() - conn->outbox_off;
        size_t sent = 0;

        if (conn->ssl) {
            ssize_t n = 0;
            bool want_write = false;
            std::string err;
            TlsIoResult r = tls_write(conn->ssl, front.data() + conn->outbox_off, remain,
                                      n, want_write, err);
            if (r == TlsIoResult::RETRY) {
                // 等可写靠 outbox_bytes>0 自动挂 EPOLLOUT；等可读则必须摘掉，
                // 否则水平触发的 EPOLLOUT 会一直就绪、主循环空转
                conn->tls_want_read = !want_write;
                return FlushResult::PENDING;
            }
            if (r != TlsIoResult::OK) {
                printf("[send] fd=%d TLS 写失败：%s\n", fd, err.c_str());
                return FlushResult::ERROR;
            }
            sent = static_cast<size_t>(n);
        } else {
            ssize_t n = ::send(fd, front.data() + conn->outbox_off, remain, MSG_NOSIGNAL);
            if (n > 0) {
                sent = static_cast<size_t>(n);
            } else if (n < 0 && errno == EINTR) {
                continue;
            } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                return FlushResult::PENDING;   // 缓冲区满，等 EPOLLOUT
            } else {
                return FlushResult::ERROR;     // EPIPE / ECONNRESET 等，连接已坏
            }
        }

        conn->outbox_off += sent;
        conn->outbox_bytes.fetch_sub(sent, std::memory_order_relaxed);
        if (conn->outbox_off == front.size()) {   // 本条写完，换下一条
            conn->outbox.pop_front();
            conn->outbox_off = 0;
        }
    }
    conn->tls_want_read = false;   // 写侧不再等可读
    return FlushResult::DRAINED;
}

// 线程安全获取用户名
std::string get_name_of(int uid) {
    std::shared_lock<std::shared_mutex> lock(name_map_mtx);
    auto it = uid_to_name.find(uid);
    if (it == uid_to_name.end()) return "";
    return it->second;
}
