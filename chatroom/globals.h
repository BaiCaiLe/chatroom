#ifndef GLOBALS_H
#define GLOBALS_H

#include "common.h"
#include <map>
#include <set>
#include <string>
#include "json.hpp"// globals.h 末尾添加
#include <pthread.h>
extern pthread_mutex_t global_mutex;
// 全局变量声明（定义在 globals.cpp）
extern std::unordered_map<int,Client> clients;//uid -> Client
extern std::set<std::string> usernames;
extern std::map<int, Room> rooms;               // room_id -> Room
extern std::map<std::string, int> roomNameToId; // 房间名 -> room_id
extern std::unordered_map<std::string,int> name_to_uid;//
extern std::unordered_map<int, int> uid_to_fd;  // uid -> fd
extern std::unordered_map<int, std::string> pending_buffers; // 未认证连接: 只分配fd和字符串，不给他们分配客户端
extern std::unordered_map<int, int> uid_to_fd;
extern std::unordered_map<int, int> fd_to_uid;
extern int nextRoomId;
extern const int defaultRoomId;                 // 大厅ID = 0
extern int client_uid;
extern int client_count;
extern int next_uid;
void load_users();
void save_users();
#endif