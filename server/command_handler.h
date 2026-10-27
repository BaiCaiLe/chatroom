#ifndef COMMAND_HANDLER_H
#define COMMAND_HANDLER_H
#include <string>
#include <cstdint>
#include "json.hpp"
using nlohmann::json;
using CommandHandler=std::function<int(int,const json&)>;
// 处理客户端命令（传入客户端索引和完整命令字符串）
int handle_cmd(int client_idx, const std::string& type,const json&args);
// fd：连接的文件描述符；conn_id：派发那一刻这条连接的代次（见 common.h 的 Connection::conn_id），
// 执行前用它确认这个 fd 号没有被内核复用给新连接；j：完整的一条命令
int handle_packet(int fd, uint64_t conn_id, const json& j);
void init_commands();
#endif