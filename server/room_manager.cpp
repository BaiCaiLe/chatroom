#include "room_manager.h"
#include "globals.h"
#include "client_manager.h"
#include <cstdio>
#include <fstream>
#include "json.hpp"
#include <iostream>
#include "database_manager.h"
using json = nlohmann::json;

// ============================================================
// 内部辅助：安全获取房间引用（找不到返回 nullptr）
// 规则：先锁 rooms_mtx（读），再锁房间 mtx
// ============================================================
static RoomSession* get_room_ptr(int room_id) {
    std::shared_lock<std::shared_mutex> rooms_lock(rooms_mtx);
    auto it = rooms.find(room_id);
    if (it == rooms.end()) return nullptr;
    return &it->second;
}

// ============================================================
// 初始化默认大厅
// 启动阶段单线程调用，无需加锁
// ============================================================
void init_default_room() {
    RoomSession defaultRoom;
    defaultRoom.id = defaultRoomId;
    defaultRoom.name = "大厅";
    defaultRoom.owner_uid = -1;
    defaultRoom.topic = "欢迎来到聊天室大厅！";

    // 线程池启动前仅此处访问 rooms，无需锁
    RoomSession& slot = rooms[defaultRoomId];
    slot.name = "大厅";
    slot.owner_uid = -1;
    slot.topic = "欢迎来到聊天室大厅！";
}

// ============================================================
// 创建房间（房主在大厅调用）
// ============================================================
int create_room(const std::string& name, int owner_uid) {
    int newRoomId = DatabaseHandler::getInstance().createRoom(name, owner_uid);
    if (newRoomId == -1) {
        std::cout << "创建失败" << '\n';
        return -1;
    }

    {
        // 容器写锁：同时保护 rooms 和 roomNameToId 的插入
        std::unique_lock<std::shared_mutex> rooms_lock(rooms_mtx);
        std::unique_lock<std::shared_mutex> name_lock(roomNameToId_mtx);
        std::unique_lock<std::shared_mutex> room_lock(rooms[newRoomId].mtx);

        roomNameToId[name] = newRoomId;
        rooms[newRoomId].name = name;
        rooms[newRoomId].owner_uid = owner_uid;
        rooms[newRoomId].online_members_uid.insert(owner_uid);
    }

    std::cout << "创建成功" << '\n';
    return newRoomId;
}

// ============================================================
// 加入房间
// ============================================================
JoinRoomResult join_room(int client_idx, const std::string& room_name, const std::string& password) {
    // Step 1：查房间名（读 roomNameToId）
    int room_id;
    {
        std::shared_lock<std::shared_mutex> name_lock(roomNameToId_mtx);
        auto it = roomNameToId.find(room_name);
        if (it == roomNameToId.end()) return JoinRoomResult::ROOM_NOT_FOUND;
        room_id = it->second;
    }

    // Step 2：检查房间状态（读锁保护 rooms 容器 + 读锁保护房间内部）
    {
        std::shared_lock<std::shared_mutex> rooms_lock(rooms_mtx);
        auto it = rooms.find(room_id);
        if (it == rooms.end()) return JoinRoomResult::ROOM_NOT_FOUND;

        std::shared_lock<std::shared_mutex> room_lock(it->second.mtx);
        if (it->second.locked) return JoinRoomResult::ROOM_LOCKED;
        if (!it->second.password.empty() && it->second.password != password) {
            return JoinRoomResult::WRONG_PASSWORD;
        }
    }

    // Step 3：检查是否房主（读锁）
    if (is_room_owner(room_id, client_idx)) {
        return JoinRoomResult::OWNER_CANNOT_LEAVE;
    }

    // Step 4：执行迁移（旧房间erase + 新房间insert）
    int old_room_id = uid_to_connections[client_idx]->current_room_id;
    int new_room_id = room_id;

    // 数据库原子迁移（thread_local 连接，线程安全）
    bool db_ok = DatabaseHandler::getInstance().moveUserToRoom(client_idx, old_room_id, new_room_id);
    if (!db_ok) {
        std::cout << "迁移失败\n";
        return JoinRoomResult::FAILED_TO_MOVE;
    }

    // 内存修改：同时锁住旧房间和新房间（按 id 顺序加锁防死锁）
    int first_id = std::min(old_room_id, new_room_id);
    int second_id = std::max(old_room_id, new_room_id);
    std::shared_lock<std::shared_mutex> first_rooms_lock(rooms_mtx);
    std::shared_lock<std::shared_mutex> first_room_lock(rooms[first_id].mtx);
    std::shared_lock<std::shared_mutex> second_rooms_lock(rooms_mtx);
    std::shared_lock<std::shared_mutex> second_room_lock(rooms[second_id].mtx);

    rooms[old_room_id].online_members_uid.erase(client_idx);
    uid_to_connections[client_idx]->current_room_id = new_room_id;
    rooms[new_room_id].online_members_uid.insert(client_idx);

    std::cout << "客户端的uid是" << client_idx
              << ",他的fd对connection的房间是" << fd_to_connections[uid_to_fd[client_idx]].current_room_id
              << ",uid对connection的房间是" << uid_to_connections[client_idx]->current_room_id << '\n';
    std::cout << "房间的id是" << new_room_id
              << ",房间的名字是" << rooms[new_room_id].name
              << ",房间的主题是" << rooms[new_room_id].topic
              << ",房间的锁定状态是" << rooms[new_room_id].locked
              << ",房间的密码是" << rooms[new_room_id].password << '\n';

    return JoinRoomResult::SUCCESS;
}

// ============================================================
// 被动离开（被踢）
// ============================================================
void leave_room_passive(int client_idx) {
    int old_room_id = DatabaseHandler::getInstance().getUserCurrentRoom(client_idx);
    if (old_room_id == -1) {
        std::cout << "数据库里没有这个用户的房间信息" << '\n';
        return;
    }

    std::cout << uid_to_name[client_idx] << "被踢出房间" << '\n';

    bool db_ok = DatabaseHandler::getInstance().moveUserToRoom(client_idx, old_room_id, defaultRoomId);
    if (!db_ok) {
        std::cout << "迁移失败\n";
        return;
    }

    // 内存修改：旧房间erase + 大厅insert（按 id 顺序防死锁）
    int first_id = std::min(old_room_id, defaultRoomId);
    int second_id = std::max(old_room_id, defaultRoomId);
    std::shared_lock<std::shared_mutex> first_rooms_lock(rooms_mtx);
    std::shared_lock<std::shared_mutex> first_room_lock(rooms[first_id].mtx);
    std::shared_lock<std::shared_mutex> second_rooms_lock(rooms_mtx);
    std::shared_lock<std::shared_mutex> second_room_lock(rooms[second_id].mtx);

    rooms[old_room_id].online_members_uid.erase(client_idx);
    if (is_room_admin(old_room_id, client_idx)) {
        rooms[old_room_id].admins_uid.erase(client_idx);
    }

    auto it = uid_to_connections.find(client_idx);
    if (it == uid_to_connections.end()) return;

    uid_to_connections[client_idx]->current_room_id = defaultRoomId;
    rooms[defaultRoomId].online_members_uid.insert(client_idx);

    std::string join_msg = ">>> " + uid_to_name[client_idx] + " 加入了大厅 <<<\n";
    broadcast_to_room(defaultRoomId, join_msg, client_idx);

    std::string leave_msg = ">>> " + uid_to_name[client_idx] + " 被踢出聊天室 <<<\n";
    // ★ Bug 修复：原代码传了 bool (is_leave_success)，运行时传的是 bool 转为指针值，崩溃
    broadcast_to_room(old_room_id, leave_msg, -1);
}

// ============================================================
// 主动离开
// ============================================================
void leave_room_initiative(int client_idx) {
    std::cout << uid_to_name[client_idx] << "想主动离开" << '\n';

    if (uid_to_connections[client_idx]->current_room_id == defaultRoomId) {
        std::string leave_msg = ">>> 大厅禁止离开 <<<\n";
        send_to_client(uid_to_fd[client_idx], leave_msg);
        return;
    }

    int room_id = uid_to_connections[client_idx]->current_room_id;
    int member_count = DatabaseHandler::getInstance().countRoomMembers(room_id);
    std::cout << "房间人数是" << member_count;

    if (member_count <= 0) {
        std::cout << "房间人数小于等于0，可能是数据库错误" << '\n';
        return;
    }

    if (is_room_owner(room_id, client_idx) && member_count > 1) {
        std::string leave_msg = ">>> 房主禁止离开房间，请使用命令转移房主,或者选择解散房间 <<<\n";
        send_to_client(uid_to_fd[client_idx], leave_msg);
        return;
    }

    // 执行迁移
    bool db_ok = DatabaseHandler::getInstance().moveUserToRoom(client_idx, room_id, defaultRoomId);
    uid_to_connections[client_idx]->current_room_id = defaultRoomId;

    // 内存修改：旧房间erase + 大厅insert（按 id 顺序防死锁）
    int first_id = std::min(room_id, defaultRoomId);
    int second_id = std::max(room_id, defaultRoomId);
    std::shared_lock<std::shared_mutex> first_rooms_lock(rooms_mtx);
    std::shared_lock<std::shared_mutex> first_room_lock(rooms[first_id].mtx);
    std::shared_lock<std::shared_mutex> second_rooms_lock(rooms_mtx);
    std::shared_lock<std::shared_mutex> second_room_lock(rooms[second_id].mtx);

    rooms[room_id].online_members_uid.erase(client_idx);
    if (is_room_admin(room_id, client_idx)) {
        rooms[room_id].admins_uid.erase(client_idx);
    }
    rooms[defaultRoomId].online_members_uid.insert(client_idx);

    std::string join_msg = ">>> " + uid_to_name[client_idx] + " 加入了大厅 <<<\n";
    broadcast_to_room(defaultRoomId, join_msg, client_idx);

    std::string leave_msg = ">>> " + uid_to_name[client_idx] + " 离开了聊天室 <<<\n";
    // ★ Bug 修复：原代码传了 bool (is_leave_success)，运行时传的是 bool 转为指针值，崩溃
    broadcast_to_room(room_id, leave_msg, -1);
}

// ============================================================
// 广播消息（读操作）
// ============================================================
void broadcast_to_room(int room_id, const std::string& msg, int exclude_uid) {
    std::shared_lock<std::shared_mutex> rooms_lock(rooms_mtx);
    auto it = rooms.find(room_id);
    if (it == rooms.end()) return;

    std::shared_lock<std::shared_mutex> room_lock(it->second.mtx);
    for (int member_uid : it->second.online_members_uid) {
        if (member_uid == exclude_uid) continue;
        auto it_fd = uid_to_fd.find(member_uid);
        if (it_fd == uid_to_fd.end()) continue;
        send(it_fd->second, msg.c_str(), msg.size(), 0);
    }
}

// ============================================================
// 获取房间成员列表（读操作）
// ============================================================
std::string get_room_member_list(int room_id) {
    std::shared_lock<std::shared_mutex> rooms_lock(rooms_mtx);
    auto it = rooms.find(room_id);
    if (it == rooms.end()) return "房间不存在\n";

    std::shared_lock<std::shared_mutex> room_lock(it->second.mtx);
    std::string result = ">>> 成员列表 <<<\n";
    result += "在线成员\n";
    for (int uid : it->second.online_members_uid) {
        result += uid_to_name[uid] + "\n";
        std::cout << "uid是" << uid << ',' << "uid_to_name[uid]是" << uid_to_name[uid] << '\n';
    }

    std::vector<std::string> all_members;
    result += "全体成员\n";
    DatabaseHandler::getInstance().getRoomAllMemberNames(room_id, all_members);
    for (const auto& name : all_members) {
        result += name + '\n';
    }
    result += "房主是" + uid_to_name[it->second.owner_uid] + '\n';
    return result;
}

// ============================================================
// 获取所有房间列表（读操作）
// ============================================================
std::string get_all_rooms_list() {
    std::shared_lock<std::shared_mutex> rooms_lock(rooms_mtx);
    std::string result = ">>> 房间列表 <<<\n活跃房间\n";
    for (const auto& pair : rooms) {
        std::shared_lock<std::shared_mutex> room_lock(pair.second.mtx);
        result += pair.second.name + "\n";
    }
    return result;
}

// ============================================================
// 判断是否房主（读操作）
// ============================================================
bool is_room_owner(int room_id, int client_uid) {
    std::shared_lock<std::shared_mutex> rooms_lock(rooms_mtx);
    auto it = rooms.find(room_id);
    if (it == rooms.end()) return false;
    std::shared_lock<std::shared_mutex> room_lock(it->second.mtx);
    return it->second.owner_uid == client_uid;
}

// ============================================================
// 判断是否管理员（读操作）
// ============================================================
bool is_room_admin(int room_id, int uid) {
    std::shared_lock<std::shared_mutex> rooms_lock(rooms_mtx);
    auto it = rooms.find(room_id);
    if (it == rooms.end()) return false;
    std::shared_lock<std::shared_mutex> room_lock(it->second.mtx);
    return it->second.admins_uid.find(uid) != it->second.admins_uid.end();
}

// ============================================================
// 判断是否房间成员（读操作）
// ============================================================
bool is_room_member(int room_id, int client_uid) {
    std::shared_lock<std::shared_mutex> rooms_lock(rooms_mtx);
    auto it = rooms.find(room_id);
    if (it == rooms.end()) {
        printf("房间不存在\n");
        return false;
    }
    {
        std::shared_lock<std::shared_mutex> room_lock(it->second.mtx);
        printf("房间 %d 成员数量: %zu，查找 uid=%d\n",
               room_id, it->second.online_members_uid.size(), client_uid);
        bool found = it->second.online_members_uid.find(client_uid) != it->second.online_members_uid.end();
        printf("查找结果: %s\n", found ? "找到了" : "没找到");
        if (found) return true;
    }

    // 不在线才查数据库
    std::set<int> all_members;
    DatabaseHandler::getInstance().loadRoomFixedMembers(room_id, all_members);
    if (all_members.find(client_uid) != all_members.end()) {
        printf("在固定成员中找到了 uid=%d\n", client_uid);
        return true;
    }
    return false;
}

// ============================================================
// 保存所有房间到数据库（读操作）
// ============================================================
void save_rooms() {
    DatabaseHandler::getInstance().syncAllRoomsToDB(rooms);
}
