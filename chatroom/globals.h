#ifndef GLOBALS_H
#define GLOBALS_H

#include "common.h"
#include <map>
#include <set>
#include <string>

// 全局变量声明（定义在 globals.cpp）
extern Client clients[MAX_CLIENTS];
extern int client_count;
extern std::set<std::string> usernames;
extern std::map<int, Room> rooms;               // room_id -> Room
extern std::map<std::string, int> roomNameToId; // 房间名 -> room_id
extern int nextRoomId;
extern const int defaultRoomId;                 // 大厅ID = 0

#endif