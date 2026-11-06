#ifndef NET_SEND_H
#define NET_SEND_H

#include <string>

// 业务层只入队并通知；主线程负责 send/SSL_write，让慢客户端不占住业务线程。
enum class FlushResult {
    DRAINED,   // 已排空，或连接不存在/TLS 握手未完成而跳过；不表示对方已收到。
    PENDING,   // 保留待发数据，调用方结合 TLS 状态等待可读或可写后再试。
    ERROR,     // 发送失败，调用方进入关闭流程；这个返回值本身不会 close。
};

// 任意线程可按 fd 入队；msg 是已组装的数据，这里不解析 JSON，也不补换行。
void post_to_fd(int fd, const std::string& msg);

// 任意线程可按 uid 找在线连接再入队；离线时丢弃，不提供离线存储。
void post_to_uid(int uid, const std::string& msg);

// 仅主线程调用：持队列锁尽力发送；写不完会保留消息和队首偏移。
FlushResult flush_outbox(int fd);

// 在名字表共享锁内取字符串副本；不存在时返回空串，调用方不持有表内引用。
std::string get_name_of(int uid);

#endif
