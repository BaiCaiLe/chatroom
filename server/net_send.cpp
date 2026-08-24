#include "net_send.h"
#include "globals.h"

#include <sys/socket.h>
#include <poll.h>
#include <cerrno>
#include <cstdio>
#include <shared_mutex>
#include <mutex>

// 发送超时：单次 EAGAIN 等待上限 + 总等待上限（毫秒）
static const int SEND_STEP_TIMEOUT_MS = 1000;   // 每轮 poll 等待 1s
static const int SEND_TOTAL_TIMEOUT_MS = 5000;  // 最多等 5s，超时视为连接坏死


// 完整写入循环
//   - send 只写入一部分（partial write）时，指针前移继续写；
//   - 非阻塞 fd 缓冲区满返回 EAGAIN/EWOULDBLOCK 时，
//     用 poll 等待可写后重试，而不是丢弃消息；
//   - EINTR（被信号打断）直接重试；
//   - 其他错误（ECONNRESET / EPIPE 等）判定连接坏死，返回 false
bool safe_send(int fd, const std::string& msg) {
    if (msg.empty()) return true;

    size_t total = msg.size();
    size_t sent = 0;
    int waited_ms = 0;

    while (sent < total) {
        ssize_t n = ::send(fd, msg.data() + sent, total - sent, MSG_NOSIGNAL);
        if (n > 0) {
            sent += static_cast<size_t>(n);
            continue;
        }
        if (n < 0) {
            if (errno == EINTR) {
                continue;  // 被信号打断，重试即可
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                if (waited_ms >= SEND_TOTAL_TIMEOUT_MS) {
                    printf("[send] fd=%d 发送超时（%dms），放弃本条消息\n", fd, waited_ms);
                    return false;
                }
                struct pollfd pfd;
                pfd.fd = fd;
                pfd.events = POLLOUT;
                pfd.revents = 0;
                int pr = ::poll(&pfd, 1, SEND_STEP_TIMEOUT_MS);
                if (pr < 0) {
                    if (errno == EINTR) continue;
                    return false;
                }
                if (pr == 0) {
                    waited_ms += SEND_STEP_TIMEOUT_MS;  // 超时一轮，继续等
                } else {
                    waited_ms += 100;                   // 有事件，计入少量等待时间
                    if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
                        return false;                   // 连接已坏死
                    }
                }
                continue;  // 重新尝试 send
            }
            // EPIPE / ECONNRESET 等真错误（SIGPIPE 已在 main 中忽略）
            printf("[send] fd=%d 发送失败: %s\n", fd, strerror(errno));
            return false;
        }
        // n == 0 对 send 不会出现，防御性处理
        return false;
    }
    return true;
}

// 按 fd 发送（线程安全）
//   锁内只拷一份 shared_ptr（保活连接对象），放锁后再发送：
//   即使发送期间主线程 cleanup 把连接从表里 erase，对象也不会被销毁
void post_to_fd(int fd, const std::string& msg) {
    std::shared_ptr<Connection> conn;
    {
        std::shared_lock<std::shared_mutex> map_lock(conn_map_mtx);
        auto it = fd_to_connections.find(fd);
        if (it == fd_to_connections.end()) return;  // 连接不存在或已被清理
        conn = it->second;
    }
    if (!conn) return;
    std::lock_guard<std::mutex> send_lock(conn->send_mtx);
    safe_send(fd, msg);
    // 说明：发送失败（对端断开等）不在此处直接清理，
    // 由心跳超时或下一次 recv 失败触发主线程 cleanup，避免锁嵌套。
}
// 按 uid 发送（线程安全，业务层首选）
void post_to_uid(int uid, const std::string& msg) {
    int fd = -1;
    {
        std::shared_lock<std::shared_mutex> map_lock(conn_map_mtx);
        auto it = uid_to_fd.find(uid);
        if (it == uid_to_fd.end()) return;  // 不在线，静默丢弃
        fd = it->second;
    }
    post_to_fd(fd, msg);
}

// 线程安全获取用户名
std::string get_name_of(int uid) {
    std::shared_lock<std::shared_mutex> lock(name_map_mtx);
    auto it = uid_to_name.find(uid);
    if (it == uid_to_name.end()) return "";
    return it->second;
}
