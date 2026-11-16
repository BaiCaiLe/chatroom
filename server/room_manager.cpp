#include "room_manager.h"
#include "globals.h"
#include "client_manager.h"
#include "net_send.h"
#include "protocol.h"
#include <cstdio>
#include <fstream>
#include <vector>
#include "json.hpp"
#include <iostream>
#include "database_manager.h"
using json = nlohmann::json;

// 返回裸指针时容器锁已释放，不保证房间寿命。
static RoomSession* get_room_ptr(int room_id) {
    std::shared_lock<std::shared_mutex> rooms_lock(rooms_mtx);
    auto it = rooms.find(room_id);
    if (it == rooms.end()) return nullptr;
    return &it->second;
}

// 仅限启动阶段单线程调用。
void init_default_room() {
    RoomSession defaultRoom;
    defaultRoom.id = defaultRoomId;
    defaultRoom.name = "大厅";
    defaultRoom.owner_uid = -1;
    defaultRoom.topic = "欢迎来到聊天室大厅！";

    RoomSession& slot = rooms[defaultRoomId];
    slot.name = "大厅";
    slot.owner_uid = -1;
    slot.topic = "欢迎来到聊天室大厅！";
}

int create_room(const std::string& name, int owner_uid) {
    int newRoomId = DatabaseHandler::getInstance().createRoom(name, owner_uid);
    if (newRoomId == -1) {
        std::cout << "创建失败" << '\n';
        return -1;
    }

    {
        std::unique_lock<std::shared_mutex> rooms_lock(rooms_mtx);
        std::unique_lock<std::shared_mutex> name_lock(roomNameToId_mtx);
        std::unique_lock<std::shared_mutex> lobby_lock(rooms[defaultRoomId].mtx);
        std::unique_lock<std::shared_mutex> room_lock(rooms[newRoomId].mtx);

        roomNameToId[name] = newRoomId;
        rooms[newRoomId].name = name;
        rooms[newRoomId].owner_uid = owner_uid;
        rooms[newRoomId].online_members_uid.insert(owner_uid);
        rooms[defaultRoomId].online_members_uid.erase(owner_uid);
    }

    std::cout << "创建成功" << '\n';
    return newRoomId;
}

bool revive_room_from_db(int room_id) {
    {
        std::shared_lock<std::shared_mutex> rooms_lock(rooms_mtx);
        if (rooms.find(room_id) != rooms.end()) return true;
    }

    // SQL 在容器锁外执行；插入前在独占锁内复查，避免重复插入。
    RoomSession session;
    session.id = room_id;
    std::set<int> admins;
    if (!DatabaseHandler::getInstance().loadRoomForInit(room_id,
            session.name, session.topic, session.owner_uid,
            session.locked, session.password, admins)) {
        return false;
    }
    session.admins_uid = admins;

    {
        std::unique_lock<std::shared_mutex> rooms_lock(rooms_mtx);
        if (rooms.find(room_id) != rooms.end()) return true;
        RoomSession& slot = rooms[room_id];
        slot.id = room_id;
        slot.name = session.name;
        slot.topic = session.topic;
        slot.owner_uid = session.owner_uid;
        slot.locked = session.locked;
        slot.password = session.password;
        slot.admins_uid = std::move(session.admins_uid);
        std::unique_lock<std::shared_mutex> name_lock(roomNameToId_mtx);
        roomNameToId[session.name] = room_id;
    }
    std::cout << "房间 " << room_id << " 已从数据库复活" << std::endl;
    return true;
}

JoinRoomResult join_room(int client_idx, const std::string& room_name, const std::string& password) {
    int room_id = -1;
    {
        std::shared_lock<std::shared_mutex> name_lock(roomNameToId_mtx);
        auto it = roomNameToId.find(room_name);
        if (it != roomNameToId.end()) room_id = it->second;
    }
    if (room_id == -1) {
        room_id = DatabaseHandler::getInstance().getRoomIdByName(room_name);
        if (room_id == -1) return JoinRoomResult::ROOM_NOT_FOUND;
        if (!revive_room_from_db(room_id)) return JoinRoomResult::ROOM_NOT_FOUND;
    }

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

    int old_room_id = get_current_room_id(client_idx);
    if (is_room_owner(old_room_id, client_idx)) {
        return JoinRoomResult::OWNER_CANNOT_LEAVE;
    }

    int new_room_id = room_id;

    // 数据库提交与内存迁移不是共同事务；失败不保证自动恢复一致。
    bool db_ok = DatabaseHandler::getInstance().moveUserToRoom(client_idx, old_room_id, new_room_id);
    if (!db_ok) {
        std::cout << "迁移失败\n";
        return JoinRoomResult::FAILED_TO_MOVE;
    }

    // 共享容器锁内用 find，避免 operator[] 隐式插入。
    bool updated = false;
    for (int attempt = 0; attempt < 2 && !updated; ++attempt) {
        std::shared_lock<std::shared_mutex> rooms_lock(rooms_mtx);
        auto old_it = rooms.find(old_room_id);
        auto new_it = rooms.find(new_room_id);
        if (old_it != rooms.end() && new_it != rooms.end()) {
            // 迁移锁序：先容器后房间，双房间按 ID 升序，同房只锁一次。
            RoomSession* first = (old_room_id <= new_room_id) ? &old_it->second : &new_it->second;
            RoomSession* second = (old_room_id <= new_room_id) ? &new_it->second : &old_it->second;
            std::unique_lock<std::shared_mutex> first_room_lock(first->mtx);
            std::unique_lock<std::shared_mutex> second_room_lock;
            if (second != first) {
                second_room_lock = std::unique_lock<std::shared_mutex>(second->mtx);
            }
            old_it->second.online_members_uid.erase(client_idx);
            new_it->second.online_members_uid.insert(client_idx);
            updated = true;
        } else {
            rooms_lock.unlock();
            if (!revive_room_from_db(new_room_id)) break;
        }
    }
    if (!updated) {
        std::cerr << "警告：join 迁移内存与 DB 不一致（房间 " << new_room_id << "）" << std::endl;
    }

    {
        std::unique_lock<std::shared_mutex> map_lock(conn_map_mtx);
        auto it = uid_to_connections.find(client_idx);
        if (it != uid_to_connections.end() && it->second != nullptr) {
            it->second->current_room_id = new_room_id;
        }
    }

    std::cout << "客户端的uid是" << client_idx
              << ",迁移后所在房间是" << get_current_room_id(client_idx) << '\n';
    {
        std::shared_lock<std::shared_mutex> rooms_lock(rooms_mtx);
        auto it = rooms.find(new_room_id);
        if (it != rooms.end()) {
            std::shared_lock<std::shared_mutex> room_lock(it->second.mtx);
            std::cout << "房间的id是" << new_room_id
                      << ",房间的名字是" << it->second.name
                      << ",房间的主题是" << it->second.topic
                      << ",房间的锁定状态是" << it->second.locked
                      << ",房间的密码是" << it->second.password << '\n';
        }
    }

    return JoinRoomResult::SUCCESS;
}

void leave_room_passive(int client_idx) {
    int old_room_id = DatabaseHandler::getInstance().getUserCurrentRoom(client_idx);
    if (old_room_id == -1) {
        std::cout << "数据库里没有这个用户的房间信息" << '\n';
        return;
    }

    std::cout << get_name_of(client_idx) << "被踢出房间" << '\n';

    bool db_ok = DatabaseHandler::getInstance().moveUserToRoom(client_idx, old_room_id, defaultRoomId);
    if (!db_ok) {
        std::cout << "迁移失败\n";
        return;
    }

    // 持有房间锁时，勿调用会重复加锁的查询或广播助手。
    int first_id = std::min(old_room_id, defaultRoomId);
    int second_id = std::max(old_room_id, defaultRoomId);
    {
        std::shared_lock<std::shared_mutex> rooms_lock(rooms_mtx);
        std::unique_lock<std::shared_mutex> first_room_lock(rooms[first_id].mtx);
        std::unique_lock<std::shared_mutex> second_room_lock;
        if (second_id != first_id) {
            second_room_lock = std::unique_lock<std::shared_mutex>(rooms[second_id].mtx);
        }

        rooms[old_room_id].online_members_uid.erase(client_idx);
        rooms[old_room_id].admins_uid.erase(client_idx);
        rooms[defaultRoomId].online_members_uid.insert(client_idx);
    }

    if (!conn_exists(client_idx)) return;

    {
        std::unique_lock<std::shared_mutex> map_lock(conn_map_mtx);
        auto it = uid_to_connections.find(client_idx);
        if (it != uid_to_connections.end() && it->second != nullptr) {
            it->second->current_room_id = defaultRoomId;
        }
    }

    event_room(defaultRoomId, "member_join", {{"name", get_name_of(client_idx)}}, client_idx);
    event_room(old_room_id, "member_leave",
               {{"name", get_name_of(client_idx)}, {"reason", "kicked"}}, -1);
}

void leave_room_initiative(int client_idx) {
    std::cout << get_name_of(client_idx) << "想主动离开" << '\n';

    if (get_current_room_id(client_idx) == defaultRoomId) {
        resp_err_uid(client_idx, "leave", errc::NOT_IN_ROOM, "大厅禁止离开");
        return;
    }

    int room_id = get_current_room_id(client_idx);
    int member_count = DatabaseHandler::getInstance().countRoomMembers(room_id);
    std::cout << "房间人数是" << member_count;

    if (member_count <= 0) {
        std::cout << "房间人数小于等于0，可能是数据库错误" << '\n';
        resp_err_uid(client_idx, "leave", errc::DB_ERROR, "房间状态异常，离开失败");
        return;
    }

    if (is_room_owner(room_id, client_idx)) {
        resp_err_uid(client_idx, "leave", errc::PERMISSION_DENIED,
                     "房主禁止离开房间，请使用命令转移房主,或者选择解散房间");
        return;
    }

    bool db_ok = DatabaseHandler::getInstance().moveUserToRoom(client_idx, room_id, defaultRoomId);
    {
        std::unique_lock<std::shared_mutex> map_lock(conn_map_mtx);
        auto it = uid_to_connections.find(client_idx);
        if (it != uid_to_connections.end() && it->second != nullptr) {
            it->second->current_room_id = defaultRoomId;
        }
    }

    int first_id = std::min(room_id, defaultRoomId);
    int second_id = std::max(room_id, defaultRoomId);
    {
        std::shared_lock<std::shared_mutex> rooms_lock(rooms_mtx);
        std::unique_lock<std::shared_mutex> first_room_lock(rooms[first_id].mtx);
        std::unique_lock<std::shared_mutex> second_room_lock;
        if (second_id != first_id) {
            second_room_lock = std::unique_lock<std::shared_mutex>(rooms[second_id].mtx);
        }

        rooms[room_id].online_members_uid.erase(client_idx);
        rooms[room_id].admins_uid.erase(client_idx);
        rooms[defaultRoomId].online_members_uid.insert(client_idx);
    }

    resp_ok_uid(client_idx, "leave", {{"room_id", defaultRoomId}, {"is_lobby", true}});
    event_room(defaultRoomId, "member_join", {{"name", get_name_of(client_idx)}}, client_idx);
    event_room(room_id, "member_leave",
               {{"name", get_name_of(client_idx)}, {"reason", "left"}}, -1);
}

bool transfer_owner(int room_id, int new_owner_uid) {
    if (!DatabaseHandler::getInstance().updateRoomOwner(room_id, new_owner_uid)) {
        std::cerr << "[Room] 转让房主写库失败: room=" << room_id << std::endl;
        return false;
    }

    int old_owner_uid = -1;
    {
        std::shared_lock<std::shared_mutex> rooms_lock(rooms_mtx);
        auto it = rooms.find(room_id);
        if (it == rooms.end()) return false;

        std::unique_lock<std::shared_mutex> room_lock(it->second.mtx);
        old_owner_uid = it->second.owner_uid;
        it->second.owner_uid = new_owner_uid;
        it->second.admins_uid.erase(old_owner_uid);
        it->second.admins_uid.erase(new_owner_uid);
    }

    std::cout << "[Room] 房间 " << room_id << " 房主转让: " << get_name_of(old_owner_uid)
              << " -> " << get_name_of(new_owner_uid) << std::endl;
    return true;
}

bool dissolve_room(int room_id) {
    if (room_id == defaultRoomId) return false;

    std::vector<int> members;
    std::string room_name, owner_name;
    {
        std::shared_lock<std::shared_mutex> rooms_lock(rooms_mtx);
        auto it = rooms.find(room_id);
        if (it == rooms.end()) return false;

        int owner_uid = -1;
        {
            std::shared_lock<std::shared_mutex> room_lock(it->second.mtx);
            members.assign(it->second.online_members_uid.begin(),
                           it->second.online_members_uid.end());
            room_name = it->second.name;
            owner_uid = it->second.owner_uid;
        }
        owner_name = get_name_of(owner_uid);
    }

    std::vector<int> online_members;
    for (int uid : members) {
        if (conn_exists(uid)) online_members.push_back(uid);
    }

    for (int uid : members) {
        event_uid(uid, "room_dissolved", {{"name", room_name}, {"by", owner_name}});
    }
    event_room(defaultRoomId, "room_dissolved", {{"name", room_name}, {"by", owner_name}}, -1);

    for (int uid : members) {
        if (!DatabaseHandler::getInstance().moveUserToRoom(uid, room_id, defaultRoomId)) {
            std::cerr << "[Room] 解散时用户 " << uid << " 写库失败，仅做内存迁移" << std::endl;
        }
    }

    {
        int first_id = std::min(room_id, defaultRoomId);
        int second_id = std::max(room_id, defaultRoomId);
        std::shared_lock<std::shared_mutex> rooms_lock(rooms_mtx);
        std::unique_lock<std::shared_mutex> first_room_lock(rooms[first_id].mtx);
        std::unique_lock<std::shared_mutex> second_room_lock;
        if (second_id != first_id) {
            second_room_lock = std::unique_lock<std::shared_mutex>(rooms[second_id].mtx);
        }

        auto room_it = rooms.find(room_id);
        if (room_it != rooms.end()) {
            room_it->second.online_members_uid.clear();
            room_it->second.admins_uid.clear();
        }
        for (int uid : online_members) {
            rooms[defaultRoomId].online_members_uid.insert(uid);
        }
    }

    for (int uid : online_members) {
        {
            std::unique_lock<std::shared_mutex> map_lock(conn_map_mtx);
            auto it = uid_to_connections.find(uid);
            if (it != uid_to_connections.end() && it->second != nullptr) {
                it->second->current_room_id = defaultRoomId;
            }
        }
        event_room(defaultRoomId, "member_join", {{"name", get_name_of(uid)}}, uid);
    }

    // extract 只摘除；dead_room 在函数结束销毁，不保证裸指针使用者已结束。
    std::unordered_map<int, RoomSession>::node_type dead_room;
    {
        std::unique_lock<std::shared_mutex> rooms_lock(rooms_mtx);
        auto it = rooms.find(room_id);
        if (it != rooms.end()) dead_room = rooms.extract(it);
    }
    if (dead_room) {
        std::unique_lock<std::shared_mutex> name_lock(roomNameToId_mtx);
        auto name_it = roomNameToId.find(dead_room.mapped().name);
        if (name_it != roomNameToId.end()) roomNameToId.erase(name_it);
    }

    if (!DatabaseHandler::getInstance().dissolveRoom(room_id)) {
        std::cerr << "[Room] 房间 " << room_id << " 删库失败（内存已解散）" << std::endl;
    }

    std::cout << "[Room] 房间 " << room_id << " (" << room_name << ") 已解散" << std::endl;
    return true;
}

// 锁内仅取 UID 快照，锁外 post_to_uid 入 outbox，不直接 send。
void broadcast_to_room(int room_id, const std::string& msg, int exclude_uid) {
    std::vector<int> members;
    {
        std::shared_lock<std::shared_mutex> rooms_lock(rooms_mtx);
        auto it = rooms.find(room_id);
        if (it == rooms.end()) return;

        std::shared_lock<std::shared_mutex> room_lock(it->second.mtx);
        members.assign(it->second.online_members_uid.begin(),
                       it->second.online_members_uid.end());
    }

    for (int member_uid : members) {
        if (member_uid == exclude_uid) continue;
        post_to_uid(member_uid, msg);
    }
}

json get_room_member_list(int room_id) {
    std::vector<int> online_uids;
    std::string room_name;
    int owner_uid = -1;
    bool found = false;
    {
        std::shared_lock<std::shared_mutex> rooms_lock(rooms_mtx);
        auto it = rooms.find(room_id);
        if (it != rooms.end()) {
            found = true;
            std::shared_lock<std::shared_mutex> room_lock(it->second.mtx);
            room_name = it->second.name;
            online_uids.assign(it->second.online_members_uid.begin(),
                               it->second.online_members_uid.end());
            owner_uid = it->second.owner_uid;
        }
    }
    if (!found) {
        return json{{"scope", "members"}, {"error", "ROOM_NOT_FOUND"}};
    }

    // SQL 在内存快照之后查询，包含离线名字。
    // 结果不是整体实时一致的快照。
    std::string owner_name;
    DatabaseHandler::getInstance().getRoomOwnerName(room_id, owner_name);

    std::vector<std::string> all_members;
    DatabaseHandler::getInstance().getRoomAllMemberNames(room_id, all_members);

    std::vector<std::string> admin_names;
    DatabaseHandler::getInstance().getRoomAdminNames(room_id, admin_names);

    json online = json::array();
    for (int uid : online_uids) {
        online.push_back(get_name_of(uid));
    }
    json admins = json::array();
    for (const std::string& admin_name : admin_names) {
        admins.push_back(admin_name);
    }
    return json{{"scope", "members"},
                {"room", room_name},
                {"online", online},
                {"all", all_members},
                {"owner", owner_name},
                {"admins", admins}};
}

json get_all_rooms_list() {
    json rooms_arr = json::array();
    {
        std::shared_lock<std::shared_mutex> rooms_lock(rooms_mtx);
        for (const auto& pair : rooms) {
            if (pair.first == defaultRoomId) continue;
            std::shared_lock<std::shared_mutex> room_lock(pair.second.mtx);
            rooms_arr.push_back({{"name", pair.second.name},
                                 {"locked", pair.second.locked},
                                 {"has_password", !pair.second.password.empty()},
                                 {"online", static_cast<int>(pair.second.online_members_uid.size())}});
        }
    }
    return json{{"scope", "rooms"}, {"rooms", rooms_arr}};
}

bool is_room_owner(int room_id, int client_uid) {
    std::shared_lock<std::shared_mutex> rooms_lock(rooms_mtx);
    auto it = rooms.find(room_id);
    if (it == rooms.end()) return false;
    std::shared_lock<std::shared_mutex> room_lock(it->second.mtx);
    return it->second.owner_uid == client_uid;
}

bool is_room_admin(int room_id, int uid) {
    std::shared_lock<std::shared_mutex> rooms_lock(rooms_mtx);
    auto it = rooms.find(room_id);
    if (it == rooms.end()) return false;
    std::shared_lock<std::shared_mutex> room_lock(it->second.mtx);
    return it->second.admins_uid.find(uid) != it->second.admins_uid.end();
}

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

    std::set<int> all_members;
    DatabaseHandler::getInstance().loadRoomFixedMembers(room_id, all_members);
    if (all_members.find(client_uid) != all_members.end()) {
        printf("在固定成员中找到了 uid=%d\n", client_uid);
        return true;
    }
    return false;
}

// 启动阶段调用（此时还没起 worker，单线程），把库里已有的房间全部读进内存。
// 不加载的话 rooms 里只有大厅，而 list 是从内存出的 —— 重启后客户端一个房间都看不到，
// 房间其实还在库里，只是没人按名字 join 过、没被 revive_room_from_db 拉起来。
// 逐个复活而不是在这里重写一份字段映射：房间属性的读取路径只有 loadRoomForInit 一条。
void load_rooms() {
    std::vector<int> ids = DatabaseHandler::getInstance().loadAllRoomIds();
    int loaded = 0;
    int failed = 0;
    for (int id : ids) {
        if (id == defaultRoomId) continue;   // 大厅由 init_default_room 建好
        if (revive_room_from_db(id)) {
            ++loaded;
        } else {
            ++failed;
            std::cerr << "[系统] 房间 " << id << " 加载失败，跳过" << std::endl;
        }
    }
    std::cout << "[系统] 从数据库加载房间：成功 " << loaded << " 个，失败 " << failed << " 个" << std::endl;
}

void save_rooms() {
    DatabaseHandler::getInstance().syncAllRoomsToDB(rooms);
}
