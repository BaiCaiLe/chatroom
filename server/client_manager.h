#ifndef CLIENT_MANAGER_H
#define CLIENT_MANAGER_H

#include "common.h"
#include <string>

// fd 已由 accept 取得；这里只登记连接，失败返回 -1，fd 由调用方关闭。
int add_client(int fd, bool tls = false);

// 只把消息放入 outbox，实际网络写由主线程完成。
void send_to_client(int fd, const std::string& msg);

bool is_valid_username(const std::string& name);

bool is_valid_password(const std::string& password);

int get_uid_by_username(const std::string& name);
#endif