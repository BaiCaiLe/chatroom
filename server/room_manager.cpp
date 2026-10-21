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
        // 房间锁按 id 升序（大厅 0 < 新房），与 join/踢人/离开三处迁移点同一防死锁约定
        std::unique_lock<std::shared_mutex> lobby_lock(rooms[defaultRoomId].mtx);
        std::unique_lock<std::shared_mutex> room_lock(rooms[newRoomId].mtx);

        roomNameToId[name] = newRoomId;
        rooms[newRoomId].name = name;
        rooms[newRoomId].owner_uid = owner_uid;
        rooms[newRoomId].online_members_uid.insert(owner_uid);
        // 建房人从大厅摘除：漏了这步他会永久留在大厅在线集合里，
        // 人在房内却收得到所有大厅广播（聊天/上线通知都会漏给他）
        rooms[defaultRoomId].online_members_uid.erase(owner_uid);
    }

    std::cout << "创建成功" << '\n';
    return newRoomId;
}

// ============================================================
// 幂等复活：把休眠房间从数据库加载回内存
// 已在内存 → 直接 true；数据库里也没有 → false
// 多线程可能同时复活同一房间：独占锁内复查保证只插入一次
// 锁序：rooms_mtx(独占) → roomNameToId_mtx(独占)，与 create_room 一致
// ============================================================
bool revive_room_from_db(int room_id) {
    // 快速路径：已在内存
    {
        std::shared_lock<std::shared_mutex> rooms_lock(rooms_mtx);
        if (rooms.find(room_id) != rooms.end()) return true;
    }

    // 从数据库加载（DB 调用在锁外，不持锁做慢操作）
    RoomSession session;
    session.id = room_id;
    std::set<int> admins;
    if (!DatabaseHandler::getInstance().loadRoomForInit(room_id,
            session.name, session.topic, session.owner_uid,
            session.locked, session.password, admins)) {
        return false;   // 数据库里也没有
    }
    session.admins_uid = admins;

    // 独占锁插入，插入前复查（别的线程可能已抢先复活）
    {
        std::unique_lock<std::shared_mutex> rooms_lock(rooms_mtx);
        if (rooms.find(room_id) != rooms.end()) return true;
        // RoomSession 含 mutex 不可赋值，逐字段写入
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

// ============================================================
// 加入房间
// ============================================================
JoinRoomResult join_room(int client_idx, const std::string& room_name, const std::string& password) {
    // Step 1：查房间名——先查内存，查不到再查数据库（支持休眠房间复活）
    int room_id = -1;
    {
        std::shared_lock<std::shared_mutex> name_lock(roomNameToId_mtx);
        auto it = roomNameToId.find(room_name);
        if (it != roomNameToId.end()) room_id = it->second;
    }
    if (room_id == -1) {
        room_id = DatabaseHandler::getInstance().getRoomIdByName(room_name);
        if (room_id == -1) return JoinRoomResult::ROOM_NOT_FOUND;
        // 休眠房间：先复活，后续统一走内存路径
        if (!revive_room_from_db(room_id)) return JoinRoomResult::ROOM_NOT_FOUND;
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

    // Step 3：房主不能离开自己的房间——判断"当前所在房间"的房主身份，
    // 不是目标房间：原写法查目标房间，会把房主挡在自己的房门外
    // （owner 在大厅且仍是某房间 owner 时 join 不进来）
    int old_room_id = get_current_room_id(client_idx);
    if (is_room_owner(old_room_id, client_idx)) {
        return JoinRoomResult::OWNER_CANNOT_LEAVE;
    }

    // Step 4：执行迁移（旧房间erase + 新房间insert）
    int new_room_id = room_id;

    // 数据库原子迁移（thread_local 连接，线程安全）
    bool db_ok = DatabaseHandler::getInstance().moveUserToRoom(client_idx, old_room_id, new_room_id);
    if (!db_ok) {
        std::cout << "迁移失败\n";
        return JoinRoomResult::FAILED_TO_MOVE;
    }

    // 内存修改：用 find() 核实房间存在（operator[] 在 key 不存在时会隐式插入，
    // 共享锁下就是容器写入，造成数据竞争）。最多重试两次：
    // 若新房间在窗口期被解散，复活后重试（DB 已是事实来源）
    bool updated = false;
    for (int attempt = 0; attempt < 2 && !updated; ++attempt) {
        std::shared_lock<std::shared_mutex> rooms_lock(rooms_mtx);
        auto old_it = rooms.find(old_room_id);
        auto new_it = rooms.find(new_room_id);
        if (old_it != rooms.end() && new_it != rooms.end()) {
            // 按 id 升序拿两把房间锁防死锁；成员集合是写操作，必须独占
            RoomSession* first = (old_room_id <= new_room_id) ? &old_it->second : &new_it->second;
            RoomSession* second = (old_room_id <= new_room_id) ? &new_it->second : &old_it->second;
            std::unique_lock<std::shared_mutex> first_room_lock(first->mtx);
            std::unique_lock<std::shared_mutex> second_room_lock;
            if (second != first) {  // 防御：同一房间不能对同一把锁加两次
                second_room_lock = std::unique_lock<std::shared_mutex>(second->mtx);
            }
            old_it->second.online_members_uid.erase(client_idx);
            new_it->second.online_members_uid.insert(client_idx);
            updated = true;
        } else {
            rooms_lock.unlock();
            // 窗口期竞态：新房间刚被解散，复活后重试
            if (!revive_room_from_db(new_room_id)) break;
        }
    }
    if (!updated) {
        // 极罕见：复活也失败。内存不更新，用户位置以 DB 为准，下次登录自愈
        std::cerr << "警告：join 迁移内存与 DB 不一致（房间 " << new_room_id << "）" << std::endl;
    }

    {
        // P0：uid_to_connections 的写入加连接表独占锁
        std::unique_lock<std::shared_mutex> map_lock(conn_map_mtx);
        auto it = uid_to_connections.find(client_idx);
        if (it != uid_to_connections.end() && it->second != nullptr) {
            it->second->current_room_id = new_room_id;
        }
    }

    std::cout << "客户端的uid是" << client_idx
              << ",迁移后所在房间是" << get_current_room_id(client_idx) << '\n';
    // 调试信息：锁内读快照再打印（原写法裸读房间字段，属数据竞争）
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

// ============================================================
// 被动离开（被踢）
// ============================================================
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

    // 内存修改：旧房间erase + 大厅insert（按 id 顺序防死锁）
    // P0 修正：容器锁只拿一次；房间锁改独占；锁作用域提前结束，
    // 禁止在持房间锁时调 is_room_admin / broadcast_to_room（会重入房间锁自死锁）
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
        // 已持房间独占锁，不能再调 is_room_admin（内部重复加锁会死锁）；
        // erase 对不存在的元素是安全的无操作，直接删即可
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

    // 被踢者回大厅：大厅广播 member_join，旧房间广播 member_leave(reason=kicked)
    event_room(defaultRoomId, "member_join", {{"name", get_name_of(client_idx)}}, client_idx);
    event_room(old_room_id, "member_leave",
               {{"name", get_name_of(client_idx)}, {"reason", "kicked"}}, -1);
}

// ============================================================
// 主动离开
// ============================================================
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

    // 房主一律禁止主动离开（哪怕房里只剩自己）：否则房间失去唯一所有者，
    // 变成 owner 在大厅的孤儿房，owner 自己也会被 join 拒绝而回不来
    if (is_room_owner(room_id, client_idx)) {
        resp_err_uid(client_idx, "leave", errc::PERMISSION_DENIED,
                     "房主禁止离开房间，请使用命令转移房主,或者选择解散房间");
        return;
    }

    // 执行迁移
    bool db_ok = DatabaseHandler::getInstance().moveUserToRoom(client_idx, room_id, defaultRoomId);
    {
        std::unique_lock<std::shared_mutex> map_lock(conn_map_mtx);
        auto it = uid_to_connections.find(client_idx);
        if (it != uid_to_connections.end() && it->second != nullptr) {
            it->second->current_room_id = defaultRoomId;
        }
    }

    // 内存修改：旧房间erase + 大厅insert（按 id 顺序防死锁）
    // P0 修正：容器锁只拿一次；房间锁改独占；锁作用域提前结束，
    // 禁止在持房间锁时调 is_room_admin / broadcast_to_room（会重入房间锁自死锁）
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
        // 已持房间独占锁，不能再调 is_room_admin；erase 本身对不存在元素安全
        rooms[room_id].admins_uid.erase(client_idx);
        rooms[defaultRoomId].online_members_uid.insert(client_idx);
    }

    // 主动离开成功：先给请求者 response，再双向广播 event
    resp_ok_uid(client_idx, "leave", {{"room_id", defaultRoomId}, {"is_lobby", true}});
    event_room(defaultRoomId, "member_join", {{"name", get_name_of(client_idx)}}, client_idx);
    event_room(room_id, "member_leave",
               {{"name", get_name_of(client_idx)}, {"reason", "left"}}, -1);
}

// ============================================================
// 转让房主
// 权限校验（是房主、目标在线且在房内）由 cmd_transfer 完成，这里只管状态变更。
// 次序同 cmd_topic：先写库，成功后再改内存（避免库改失败但内存已变）
// ============================================================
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
        // 老房主降为普通成员；新房主不兼任管理员（房主身份本身已覆盖管理员权限）
        it->second.admins_uid.erase(old_owner_uid);
        it->second.admins_uid.erase(new_owner_uid);
    }

    std::cout << "[Room] 房间 " << room_id << " 房主转让: " << get_name_of(old_owner_uid)
              << " -> " << get_name_of(new_owner_uid) << std::endl;
    return true;
}

// ============================================================
// 解散房间
// 权限校验（是房主、非大厅）由 cmd_dissolve 完成。步骤：
//   1. 锁内抄快照（在线成员、房名、房主名）
//   2. 通知房内所有人（客户端据此切回大厅页）+ 通知大厅刷新列表
//      （此时房内成员还没进大厅集合，大厅那次广播不会重复送达）
//   3. 数据库逐个迁移，再整体改内存：旧房清空 + 大厅收人
//   4. 房间从 rooms / roomNameToId 摘除（extract 延迟销毁），最后删库
// ============================================================
bool dissolve_room(int room_id) {
    if (room_id == defaultRoomId) return false;   // 大厅不可解散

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
        owner_name = get_name_of(owner_uid);   // rooms 锁内只读名字表（与 get_room_member_list 同序）
    }

    // 快照后再确认一次连接还在：期间掉线的成员不该被塞进大厅在线集合
    std::vector<int> online_members;
    for (int uid : members) {
        if (conn_exists(uid)) online_members.push_back(uid);
    }

    // 1) 房内每个人（含房主）收到解散通知 —— 客户端先切回大厅页，消息才能落在大厅
    for (int uid : members) {
        event_uid(uid, "room_dissolved", {{"name", room_name}, {"by", owner_name}});
    }
    // 2) 大厅的人也要知道，顺带刷新房间列表
    event_room(defaultRoomId, "room_dissolved", {{"name", room_name}, {"by", owner_name}}, -1);

    // 3) 数据库迁移（锁外做 I/O；失败也照样把人挪回大厅，房间马上就不存在了）
    for (int uid : members) {
        if (!DatabaseHandler::getInstance().moveUserToRoom(uid, room_id, defaultRoomId)) {
            std::cerr << "[Room] 解散时用户 " << uid << " 写库失败，仅做内存迁移" << std::endl;
        }
    }

    // 4) 内存整体迁移：旧房清空 + 大厅收人（按 id 顺序加锁防死锁）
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

    // 5) 连接表里的当前位置 + 大厅成员列表刷新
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

    // 6) 房间摘除：extract 只摘不销毁（直接 erase 会销毁可能仍被持有的 mutex，TSan UAF），
    //    随后同步清理房间名表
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
    }   // dead_room 在此销毁：已无人持有它的 mutex，安全

    // 7) 删库（房间 + 成员/管理员关系 + 离线成员残留的 current_room_id）
    if (!DatabaseHandler::getInstance().dissolveRoom(room_id)) {
        std::cerr << "[Room] 房间 " << room_id << " 删库失败（内存已解散）" << std::endl;
    }

    std::cout << "[Room] 房间 " << room_id << " (" << room_name << ") 已解散" << std::endl;
    return true;
}

// ============================================================
// 广播消息
// P0 重构：锁内只拷贝成员 uid 列表，放锁后再逐个发送。
//   1. 慢速接收者的网络 I/O 不再压着房间锁，不阻塞其他房间操作；
//   2. 实际写入走 post_to_uid（连接表共享锁 + 连接级发送锁），
//      多个广播线程同时写给同一接收者也不会交错。
// ============================================================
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

// ============================================================
// 获取房间成员列表（读操作）
// ============================================================
json get_room_member_list(int room_id) {
    // 锁内只抄快照（在线 uid 列表 + 房名 + 房主 uid），DB 查询移到锁外（慢操作不得持锁）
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

    // 房主名查库（含离线房主）：get_name_of 是内存名字表，本次进程没登录过的用户会查成空串，
    // 而复活房间（重启后 join）时房主可能一直没上线，owner 字段就丢了
    std::string owner_name;
    DatabaseHandler::getInstance().getRoomOwnerName(room_id, owner_name);

    std::vector<std::string> all_members;
    DatabaseHandler::getInstance().getRoomAllMemberNames(room_id, all_members);

    // 管理员名单也查库（含离线管理员）：内存 admins_uid 只存 uid，
    // 而 get_name_of 是内存名字表，本次进程没登录过的用户会查成空串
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

// ============================================================
// 获取所有房间列表（读操作）
// ============================================================
json get_all_rooms_list() {
    json rooms_arr = json::array();
    {
        std::shared_lock<std::shared_mutex> rooms_lock(rooms_mtx);
        for (const auto& pair : rooms) {
            if (pair.first == defaultRoomId) continue;   // 大厅不是可加入的房间，不进列表
            std::shared_lock<std::shared_mutex> room_lock(pair.second.mtx);
            // has_password 只报"有没有"，密码内容只有 info 按权限分级下发（房主/管理员）
            rooms_arr.push_back({{"name", pair.second.name},
                                 {"locked", pair.second.locked},
                                 {"has_password", !pair.second.password.empty()},
                                 {"online", static_cast<int>(pair.second.online_members_uid.size())}});
        }
    }
    return json{{"scope", "rooms"}, {"rooms", rooms_arr}};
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
