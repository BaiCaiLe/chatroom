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
#include <shared_mutex>
#include <memory>
// 全局变量声明（定义在 globals.cpp）
//extern std::unordered_map<int,Client> clients;//uid -> Client
extern std::set<std::string> usernames;
extern std::unordered_map<int, RoomSession> rooms;  // room_id -> Room,业务层内存操控，逻辑上的房间
extern std::unordered_map<std::string, int> roomNameToId; // 房间名 -> room_id
extern std::unordered_map<std::string,int> name_to_uid;//用户名 -> uid
extern std::unordered_map<int, std::string> uid_to_name;//uid -> 用户名
extern std::unordered_map<int, int> uid_to_fd;  // uid -> fd
extern std::unordered_map<int, int> fd_to_uid;
// 连接对象用 shared_ptr 管理生命周期：主线程 cleanup 从表里 erase 后，
// 在途 worker 任务手里的拷贝仍保活对象，杜绝悬垂指针（TSan UAF 修复）
extern std::unordered_map<int, std::shared_ptr<Connection>> fd_to_connections; // fd -> Connection
extern std::unordered_map<int, std::shared_ptr<Connection>> uid_to_connections;// uid -> Connection
extern std::queue <int> closed_fds; // 关闭的 fd 队列
extern std::mutex close_mtx; // 关闭队列的互斥锁

// eventfd：worker 把消息塞进 Connection.outbox 后写一个字节，唤醒主循环去写 socket
extern int send_wakeup_fd;

// rooms 容器锁：保护房间的增删操作
extern std::shared_mutex rooms_mtx;
// roomNameToId 容器锁：保护房间名的增删操作
extern std::shared_mutex roomNameToId_mtx;

// ============================================================
// P0 并发加固：连接表 / 用户名表 容器锁
// ============================================================
// conn_map_mtx 保护四张连接表：uid_to_fd / fd_to_uid /
//   fd_to_connections / uid_to_connections
// 规则：
//   发送路径（post_to_fd / post_to_uid）持【共享锁】查表并完成发送；
//   cleanup_connection 清理连接时持【独占锁】再 erase + close。
//   效果：cleanup 必须等所有在途发送放行才能 close fd，
//         杜绝"发送发到一半 fd 被关/被复用"的竞态。
extern std::shared_mutex conn_map_mtx;

// name_map_mtx 保护：uid_to_name / name_to_uid / usernames
extern std::shared_mutex name_map_mtx;

// 线程安全读取某 uid 当前所在房间（uid 不存在时返回 -1）
int get_current_room_id(int uid);
// 判断某 uid 是否在线（连接表中存在）
bool conn_exists(int uid);

extern const int defaultRoomId;                 // 大厅ID = 1
extern int client_uid;
extern int client_count;
extern int next_uid;
#endif
