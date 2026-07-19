#ifndef COMMAND_HANDLER_H
#define COMMAND_HANDLER_H
#include <string>
#include "json.hpp"
using nlohmann::json;
using CommandHandler=std::function<int(int,const json&)>;
// 处理客户端命令（传入客户端索引和完整命令字符串）
int handle_cmd(int client_idx, const std::string& type,const json&args);
int handle_packet(int fd,const json& j);

void init_commands();
#endif