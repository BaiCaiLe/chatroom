#ifndef GLOBALS_H
#define GLOBALS_H

#include "common.h"
#include <map>
#include <set>
#include <string>
#include "json.hpp"
#include <pthread.h>
#include <queue>
#include <mutex>
// 全局变量声明（定义在 globals.cpp）
//extern std::unordered_map<int,Client> clients;//uid -> Client
extern std::set<std::string> usernames;
extern std::unordered_map<int, RoomSession> rooms;  // room_id -> Room,业务层内存操控，逻辑上的房间
extern std::unordered_map<std::string, int> roomNameToId; // 房间名 -> room_id
extern std::unordered_map<std::string,int> name_to_uid;//用户名 -> uid
extern std::unordered_map<int, std::string> uid_to_name;//uid -> 用户名
extern std::unordered_map<int, int> uid_to_fd;  // uid -> fd
extern std::unordered_map<int, int> fd_to_uid;
extern std::unordered_map<int, Connection> fd_to_connections; // fd -> Connection
extern std::unordered_map<int, Connection*> uid_to_connections;// uid -> Connection
extern std::queue <int> closed_fds; // 关闭的 fd 队列
extern std::mutex close_mtx; // 关闭队列的互斥锁

// rooms 容器锁：保护房间的增删操作
extern std::shared_mutex rooms_mtx;
// roomNameToId 容器锁：保护房间名的增删操作
extern std::shared_mutex roomNameToId_mtx;
extern const int defaultRoomId;                 // 大厅ID = 0
extern int client_uid;
extern int client_count;
extern int next_uid;
#endif