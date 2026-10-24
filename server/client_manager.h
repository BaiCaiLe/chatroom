#ifndef CLIENT_MANAGER_H
#define CLIENT_MANAGER_H

#include "common.h"
#include <string>

// 添加客户端（分配fd，初始化状态）
// tls=true 时同时挂上 SSL 并置为握手态；SSL 建失败返回 -1（表里不留记录，fd 由调用方关）
int add_client(int fd, bool tls = false);

// 广播消息到某个客户端（单独发送）
void send_to_client(int fd, const std::string& msg);

// 用户名合法性检查
bool is_valid_username(const std::string& name);

bool is_valid_password(const std::string& password);

int get_uid_by_username(const std::string& name);
#endif