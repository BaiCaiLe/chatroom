#ifndef NET_SEND_H
#define NET_SEND_H

#include <string>

// 全服所有发消息给客户端都必须走这三个函数，禁止直接裸露send
//   safe_send   : 底层完整写入（防 partial write / EAGAIN 丢包）
//   post_to_fd  : 按 fd 发送（认证阶段还没有 uid 时使用）
//   post_to_uid : 按 uid 发送（业务层首选）

// 线程安全设计：
//  1.持 conn_map_mtx 共享锁查表，期间 cleanup_connection 无法拿到独占锁去 erase/close，保证发送期间 fd 不会失效；
//  2.拿到连接后锁住该连接自己的 send_mtx，多线程写同一 fd自动串行，消息不会交错；
//  3.锁顺序单向：conn_map_mtx(共享) → Connection.send_mtx，任何路径都不得反向获取，避免死锁。

// 未来升级 reactor + outbox 时，只需替换 post_to_fd /
// post_to_uid 的函数体（改为塞发送队列 + 唤醒主线程），
// 函数签名不变，业务层代码零改动。

// 完整写入：处理 partial write（续写）和 EAGAIN（poll 等待可写后重试）。
// 返回 true 表示全部写入成功；false 表示连接已不可写。
bool safe_send(int fd, const std::string& msg);

// 按 fd 发送（线程安全）
void post_to_fd(int fd, const std::string& msg);

// 按 uid 发送（线程安全，用户不在线时静默丢弃）
void post_to_uid(int uid, const std::string& msg);

// 线程安全获取 uid 对应的用户名（不存在返回空串）
std::string get_name_of(int uid);

#endif // NET_SEND_H
