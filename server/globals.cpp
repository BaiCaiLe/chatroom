#include "globals.h"
#include <fstream>
#include <iostream>
using json = nlohmann::json;

//std::unordered_map<int,Client> clients;//uid -> Client
std::unordered_map<std::string,int> name_to_uid;//用户名->uid
std::unordered_map<int,std::string> uid_to_name;// uid -> 用户名
std::unordered_map<int, RoomSession> rooms;
std::unordered_map<std::string, int> roomNameToId;
std::unordered_map<int, int> uid_to_fd;//uid -> fd
std::unordered_map<int,int> fd_to_uid;//fd -> uid
std::unordered_map<int, std::shared_ptr<Connection>> fd_to_connections; // fd -> Connection
std::unordered_map<int, std::shared_ptr<Connection>> uid_to_connections;// uid -> Connection
std::queue<int> closed_fds; // 关闭的 fd 队列
std::mutex close_mtx; // 关闭队列的互斥锁
int send_wakeup_fd = -1;   // reactor 唤醒用的 eventfd（main 启动时创建）
std::shared_mutex rooms_mtx;          // rooms 容器的增删锁
std::shared_mutex roomNameToId_mtx;   // roomNameToId 的增删锁
std::shared_mutex conn_map_mtx;       // 四张连接表的容器锁（读共享/写独占）
std::shared_mutex name_map_mtx;       // uid_to_name / name_to_uid 的容器锁
const int defaultRoomId = 1;   // 与 rooms 表 seed 行同 id，自增从 2 起给真房间
int client_uid = 0;
int client_count = 0;
int next_uid=1;
pthread_mutex_t global_mutex = PTHREAD_MUTEX_INITIALIZER;

// 线程安全读取某 uid 当前所在房间（uid 不存在时返回 -1）
int get_current_room_id(int uid) {
    std::shared_lock<std::shared_mutex> lock(conn_map_mtx);
    auto it = uid_to_connections.find(uid);
    if (it == uid_to_connections.end() || it->second == nullptr) return -1;
    return it->second->current_room_id;
}

// 判断某 uid 是否在线
bool conn_exists(int uid) {
    std::shared_lock<std::shared_mutex> lock(conn_map_mtx);
    return uid_to_connections.find(uid) != uid_to_connections.end();
}
