#ifndef NET_SEND_H
#define NET_SEND_H

#include <string>

// 全服所有发消息给客户端都必须走这几个函数，禁止直接裸露send
//   post_to_fd   : 按 fd 发送（认证阶段还没有 uid 时使用）
//   post_to_uid  : 按 uid 发送（业务层首选）
//   flush_outbox : 主线程专用，把某连接的待发队列真正写出去
//
// 线程模型（outbox）：
//  1. worker 不再直接 send：加锁把消息追加到 Connection.outbox，再写 eventfd 唤醒主循环；
//  2. 只有主线程（reactor）在 flush_outbox 里调 send / SSL_write，
//     同一 fd 的写入天然单线程、不会交错（SSL* 也因此不用加锁）；
//  3. 查表只持 conn_map_mtx 共享锁，拿到 shared_ptr 即放锁，
//     清理路径（cleanup_connection 独占锁 + close）不会被发送阻塞，也没有"发到一半 fd 被关"的窗口。
//
// TLS 连接在 flush_outbox 里走 SSL_write（部分写/换缓冲区重试都支持），
// 业务层完全无感：仍然只是 post_to_fd / post_to_uid。

enum class FlushResult {
    DRAINED,   // 队列已写空
    PENDING,   // 还有数据没写完（EAGAIN），等 EPOLLOUT 再试
    ERROR,     // 连接已不可写，调用方应清理连接
};

// 按 fd 发送（线程安全，只入队不碰 socket）
void post_to_fd(int fd, const std::string& msg);

// 按 uid 发送（线程安全，用户不在线时静默丢弃）
void post_to_uid(int uid, const std::string& msg);

// 主线程调用：尽量把该连接的待发队列写出去
FlushResult flush_outbox(int fd);

// 线程安全获取 uid 对应的用户名（不存在返回空串）
std::string get_name_of(int uid);

#endif // NET_SEND_H
