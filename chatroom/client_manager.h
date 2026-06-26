#ifndef CLIENT_MANAGER_H
#define CLIENT_MANAGER_H

#include "common.h"
#include <string>

// 添加客户端（分配fd，初始化状态）
int add_client(int fd);

// 移除客户端（按索引），自动清理房间成员等
void remove_client(int uid);

// 广播消息到某个客户端（单独发送）
void send_to_client(int fd, const std::string& msg);

// 用户名合法性检查
bool is_valid_username(const std::string& name);

bool is_valid_password(const std::string& password);

int get_uid_by_username(const std::string& name);
#endif