#include "command_handler.h"
#include "globals.h"
#include "client_manager.h"
#include "room_manager.h"
#include "server.h"
#include "net_send.h"
#include "protocol.h"
#include "database_manager.h"
#include "password_hasher.h"
#include <cstdio>
#include <string>

static std::unordered_map<std::string, CommandHandler> cmd_map;

// ============================================================
// P0 内部辅助：线程安全获取 uid 对应的 fd（不存在返回 -1）
// ============================================================
static int get_fd_of(int uid) {
    std::shared_lock<std::shared_mutex> map_lock(conn_map_mtx);
    auto it = uid_to_fd.find(uid);
    if (it == uid_to_fd.end()) return -1;
    return it->second;
}

int handle_cmd(int idx, const std::string& type, const json& args) {
    auto it = cmd_map.find(type);
    if (it != cmd_map.end()) {
        return it->second(idx, args);
    } else {
        resp_err_uid(idx, type, errc::UNKNOWN_COMMAND, "未知命令: " + type);
        return 0;
    }
}

// ============================================================
// /join
// ============================================================
static int cmd_join(int idx, const json& args) {
    int fd = get_fd_of(idx);
    if (fd == -1) return 0;

    if (!args.contains("room")) {
        resp_err_fd(fd, "join", errc::PARAM_ERROR, "请输入房间名称");
        return 0;
    }

    std::string room_name = args["room"];
    std::string pwd = args.value("pwd", "");

    // 检查是否已在此房间
    int current_room_id = get_current_room_id(idx);
    int target_room_id;
    {
        std::shared_lock<std::shared_mutex> rooms_lock(rooms_mtx);
        std::shared_lock<std::shared_mutex> name_lock(roomNameToId_mtx);
        auto it = roomNameToId.find(room_name);
        if (it != roomNameToId.end()) {
            target_room_id = it->second;
        } else {
            target_room_id = -1;
        }
    }

    if (target_room_id != -1 && current_room_id == target_room_id) {
        resp_err_fd(fd, "join", errc::ALREADY_IN_ROOM, "不能重复加入房间");
        return 0;
    }

    std::cout << "现在的房间号是" << current_room_id << "要加入" << room_name << std::endl;

    JoinRoomResult join_ret = join_room(idx, room_name, pwd);

    if (join_ret == JoinRoomResult::SUCCESS) {
        int new_room_id = get_current_room_id(idx);
        resp_ok_fd(fd, "join", {{"room", room_name}, {"room_id", new_room_id},
                                {"is_lobby", new_room_id == defaultRoomId}});
        event_room(new_room_id, "member_join", {{"name", get_name_of(idx)}}, idx);
    } else if (join_ret == JoinRoomResult::WRONG_PASSWORD) {
        resp_err_fd(fd, "join", errc::WRONG_PASSWORD, "密码错误,请在房间后输入空格并输入密码");
    } else if (join_ret == JoinRoomResult::ROOM_LOCKED) {
        resp_err_fd(fd, "join", errc::ROOM_LOCKED, "房间已锁定，暂时无法加入");
    } else if (join_ret == JoinRoomResult::ROOM_NOT_FOUND) {
        resp_err_fd(fd, "join", errc::ROOM_NOT_FOUND, "房间不存在");
    } else if (join_ret == JoinRoomResult::FAILED_TO_MOVE) {
        resp_err_fd(fd, "join", errc::DB_ERROR, "数据库迁移失败，请稍后再试");
    } else if (join_ret == JoinRoomResult::OWNER_CANNOT_LEAVE) {
        resp_err_fd(fd, "join", errc::PERMISSION_DENIED, "房主不能离开房间,请使用命令转移房主");
    } else if (join_ret == JoinRoomResult::ALREADY_IN_ROOM) {
        resp_err_fd(fd, "join", errc::ALREADY_IN_ROOM, "已经在房间里");
    } else if (join_ret == JoinRoomResult::ROOM_FULL) {
        resp_err_fd(fd, "join", errc::ROOM_FULL, "房间已满，无法加入");
    }

    // 调试信息：两份房间快照都在锁内读取
    int fd_room = -1;
    {
        std::shared_lock<std::shared_mutex> map_lock(conn_map_mtx);
        auto itc = fd_to_connections.find(fd);
        if (itc != fd_to_connections.end() && itc->second) fd_room = itc->second->current_room_id;
    }
    printf("客户端的uid是%d,他的fd对connection的房间是%d,uid对connection的房间是%d\n",
           idx, fd_room, get_current_room_id(idx));
    return 0;
}

// ============================================================
// /kick
// ============================================================
static int cmd_kick(int idx, const json& args) {
    int fd = get_fd_of(idx);
    if (fd == -1) return 0;

    printf("kick\n");
    if (!args.contains("user") || args["user"].get<std::string>().empty()) {
        resp_err_fd(fd, "kick", errc::PARAM_ERROR, "请指定要踢出的用户");
        return 0;
    }

    std::string target = args["user"];
    std::cout << "要踢的人是" << target << std::endl;
    std::cout << "uid是" << get_uid_by_username(target) << std::endl;

    if (target == get_name_of(idx)) {
        resp_err_fd(fd, "kick", errc::CANNOT_TARGET_SELF, "不能踢自己");
        return 0;
    }

    int target_uid = get_uid_by_username(target);
    if (target_uid == -1) {
        resp_err_fd(fd, "kick", errc::NO_SUCH_USER, "房间内无此用户");
        return 0;
    }

    printf("要被踢出去的客户端uid = %d\n", target_uid);

    int room_id = get_current_room_id(idx);
    if (!is_room_member(room_id, target_uid)) {
        resp_err_fd(fd, "kick", errc::NO_SUCH_USER, "房间内无此用户");
        return 0;
    }

    bool is_owner = is_room_owner(room_id, idx);
    bool is_admin = is_room_admin(room_id, idx);
    bool is_target_common = !is_room_owner(room_id, target_uid) && !is_room_admin(room_id, target_uid);

    if (is_owner || (is_admin && is_target_common)) {
        leave_room_passive(target_uid);
        resp_ok_fd(fd, "kick", {{"user", target}});
        event_uid(target_uid, "kicked", {{"by", get_name_of(idx)}});
    } else {
        resp_err_fd(fd, "kick", errc::PERMISSION_DENIED, "状态错误，无法踢人");
    }

    return 0;
}

// ============================================================
// /list
// ============================================================
static int cmd_list(int idx, const json& args) {
    int fd = get_fd_of(idx);
    if (fd == -1) return 0;

    int room_id = get_current_room_id(idx);
    if (room_id == defaultRoomId) {
        resp_ok_fd(fd, "list", get_all_rooms_list());
    } else {
        resp_ok_fd(fd, "list", get_room_member_list(room_id));
    }
    return 0;
}

// ============================================================
// /create
// ============================================================
static int cmd_create(int idx, const json& args) {
    int fd = get_fd_of(idx);
    if (fd == -1) return 0;

    if (get_current_room_id(idx) != defaultRoomId) {
        resp_err_fd(fd, "create", errc::NOT_IN_LOBBY, "只能在大厅创建房间，请先离开当前房间");
        return 0;
    }

    if (!args.contains("room")) {
        resp_err_fd(fd, "create", errc::PARAM_ERROR, "请输入房间名称");
        return 0;
    }

    std::string room_name = args["room"];
    int new_id = create_room(room_name, idx);
    if (new_id == -1) {
        resp_err_fd(fd, "create", errc::ROOM_EXISTS, "房间已存在");
        return 0;
    }

    // 内存迁移（大厅→新房的成员集合切换）已由 create_room 统一完成，这里只改连接上的房间号
    {
        std::unique_lock<std::shared_mutex> map_lock(conn_map_mtx);
        auto it = uid_to_connections.find(idx);
        if (it != uid_to_connections.end() && it->second != nullptr) {
            it->second->current_room_id = new_id;
        }
    }

    // 库侧同步：users.current_room_id 一起挪进新房。join/leave/被踢都由 moveUserToRoom 即时落库，
    // create 原来漏这步，平时被断线清理的补写掩盖（cleanup 里的 updateUserRoom）；
    // 进程崩溃（kill -9）时补写没机会跑，重登会把建房者恢复进大厅而不是自己的房间。
    // 放在发响应之前：客户端收到 create 成功时，库已经同步完
    DatabaseHandler::getInstance().updateUserRoom(idx, new_id);

    printf("名字是%s，uid是%d，现在的房间是%d\n",
           get_name_of(idx).c_str(), idx, get_current_room_id(idx));

    resp_ok_fd(fd, "create", {{"room", room_name}, {"room_id", new_id},
                              {"is_lobby", new_id == defaultRoomId}});
    event_room(defaultRoomId, "room_created", {{"creator", get_name_of(idx)}, {"room", room_name}}, idx);

    return 0;
}

// ============================================================
// /leave
// ============================================================
static int cmd_leave(int idx, const json& args) {
    if (!conn_exists(idx)) return 0;

    if (get_current_room_id(idx) == defaultRoomId) {
        resp_err_uid(idx, "leave", errc::NOT_IN_ROOM, "大厅无法离开");
        return 0;
    }

    leave_room_initiative(idx);
    return 0;
}

// ============================================================
// /prv 私聊
// ============================================================
static int cmd_prv(int idx, const json& args) {
    int fd = get_fd_of(idx);
    if (fd == -1) return 0;

    if (!args.contains("to") || !args.contains("text")) {
        resp_err_fd(fd, "prv", errc::PARAM_ERROR, "参数错误");
        return 0;
    }

    std::string toUser = args["to"];
    std::string msg = args["text"];

    if (toUser == get_name_of(idx)) {
        resp_err_fd(fd, "prv", errc::CANNOT_TARGET_SELF, "不能私聊自己");
        return 0;
    }

    int send_uid = get_uid_by_username(toUser);
    if (!conn_exists(send_uid)) {
        resp_err_fd(fd, "prv", errc::NO_SUCH_USER, "用户不存在或不在线");
        return 0;
    }

    // 接收方收 event，发送方收 response（一问一答，不再回显同一段文本）
    event_uid(send_uid, "private_msg", {{"from", get_name_of(idx)}, {"text", msg}});
    resp_ok_fd(fd, "prv", {{"to", toUser}, {"text", msg}});
    return 0;
}

// ============================================================
// /psw 设置房间密码
// ============================================================
static int cmd_psw(int idx, const json& args) {
    int fd = get_fd_of(idx);
    if (fd == -1) return 0;

    int room_id = get_current_room_id(idx);
    if (is_room_owner(room_id, idx)) {
        std::string new_pwd = args["password"];
        {
            std::shared_lock<std::shared_mutex> rooms_lock(rooms_mtx);
            std::unique_lock<std::shared_mutex> room_lock(rooms[room_id].mtx);
            rooms[room_id].password = new_pwd;
        }
        DatabaseHandler::getInstance().updateRoomPassword(room_id, new_pwd);
        resp_ok_fd(fd, "psw", json::object());
    } else {
        resp_err_fd(fd, "psw", errc::PERMISSION_DENIED, "状态错误，无法设置密码");
    }
    return 0;
}

// ============================================================
// /lock 锁定/解锁房间
// ============================================================
static int cmd_lock(int idx, const json& args) {
    int fd = get_fd_of(idx);
    if (fd == -1) return 0;

    int room_id = get_current_room_id(idx);
    if (is_room_owner(room_id, idx) && args.contains("lock")) {
        bool locked;
        bool param_ok = true;
        {
            std::shared_lock<std::shared_mutex> rooms_lock(rooms_mtx);
            std::unique_lock<std::shared_mutex> room_lock(rooms[room_id].mtx);
            if (args["lock"] == "on") {
                rooms[room_id].locked = true;
                locked = true;
            } else if (args["lock"] == "off") {
                rooms[room_id].locked = false;
                locked = false;
            } else {
                param_ok = false;
            }
        }
        // 回执在锁外发（慢操作不得持锁）
        if (!param_ok) {
            resp_err_fd(fd, "lock", errc::PARAM_ERROR, "参数错误");
            return 0;
        }
        DatabaseHandler::getInstance().updateRoomLocked(room_id, locked);
        resp_ok_fd(fd, "lock", {{"locked", locked}});
    } else {
        resp_err_fd(fd, "lock", errc::PERMISSION_DENIED, "状态错误，无法锁定房间");
    }
    return 0;
}

// ============================================================
// /topic 设置房间主题
// ============================================================
static int cmd_topic(int idx, const json& args) {
    int fd = get_fd_of(idx);
    if (fd == -1) return 0;

    int room_id = get_current_room_id(idx);
    if ((is_room_owner(room_id, idx) || is_room_admin(room_id, idx)) && args.contains("topic")) {
        std::string new_topic = args["topic"];
        // P0 修正：DB 调用移到房间锁外（慢操作不得持锁），内存更新单独进临界区
        bool db_ok = DatabaseHandler::getInstance().updateRoomTopic(room_id, new_topic);
        if (db_ok) {
            std::shared_lock<std::shared_mutex> rooms_lock(rooms_mtx);
            std::unique_lock<std::shared_mutex> room_lock(rooms[room_id].mtx);
            rooms[room_id].topic = new_topic;
        }
        if (db_ok) {
            resp_ok_fd(fd, "topic", {{"topic", new_topic}});
        } else {
            resp_err_fd(fd, "topic", errc::DB_ERROR, "设置主题失败");
        }
    } else {
        resp_err_fd(fd, "topic", errc::PERMISSION_DENIED, "状态错误，无法设置主题");
    }
    return 0;
}

// ============================================================
// /info 房间信息
// ============================================================
static int cmd_info(int idx, const json& args) {
    int fd = get_fd_of(idx);
    if (fd == -1) return 0;

    int room_id = get_current_room_id(idx);
    std::string name, topic, pwd;
    bool locked_val;
    {
        std::shared_lock<std::shared_mutex> rooms_lock(rooms_mtx);
        std::shared_lock<std::shared_mutex> room_lock(rooms[room_id].mtx);
        name = rooms[room_id].name;
        topic = rooms[room_id].topic;
        locked_val = rooms[room_id].locked;
        pwd = rooms[room_id].password;
    }

    // 房主/管理员可见真实密码；普通成员只告知"有没有密码"，不泄露内容。
    // 权限判断必须在房间锁释放后做（is_room_owner/is_room_admin 内部自己加锁）
    if (is_room_owner(room_id, idx) || is_room_admin(room_id, idx)) {
        resp_ok_fd(fd, "info", {{"name", name}, {"topic", topic},
                                {"locked", locked_val}, {"password", pwd}});
    } else {
        resp_ok_fd(fd, "info", {{"name", name}, {"topic", topic},
                                {"locked", locked_val}, {"has_password", !pwd.empty()}});
    }
    return 0;
}

// ============================================================
// /setadmin 设置管理员
// ============================================================
static int cmd_setadmin(int idx, const json& args) {
    int fd = get_fd_of(idx);
    if (fd == -1) return 0;

    int room_id = get_current_room_id(idx);
    if (room_id == defaultRoomId) {
        resp_err_fd(fd, "setadmin", errc::NOT_IN_ROOM, "大厅没有管理员可设置");
        return 0;
    }
    if (!args.contains("user") || args["user"].get<std::string>().empty()) {
        resp_err_fd(fd, "setadmin", errc::PARAM_ERROR, "请指定要设置为管理员的用户");
        return 0;
    }
    if (!is_room_owner(room_id, idx)) {
        resp_err_fd(fd, "setadmin", errc::PERMISSION_DENIED, "只有房主能设置管理员");
        return 0;
    }

    std::string target = args["user"];
    int target_uid = get_uid_by_username(target);
    if (target_uid == -1) {
        resp_err_fd(fd, "setadmin", errc::NO_SUCH_USER, "用户不存在");
        return 0;
    }
    if (target_uid == idx) {
        resp_err_fd(fd, "setadmin", errc::CANNOT_TARGET_SELF, "房主本身就有全部权限，无需再设管理员");
        return 0;
    }
    // 必须是本房间成员（离线固定成员也算，方便房主给暂时掉线的人授权）。
    // 不加这条的话可以把别的房间的人设成本房管理员，留下脏数据
    if (!is_room_member(room_id, target_uid)) {
        resp_err_fd(fd, "setadmin", errc::NO_SUCH_USER, "该用户不在你的房间");
        return 0;
    }

    // 先写库再改内存（同 cmd_topic / transfer_owner 的次序），避免库失败但内存已生效
    if (!DatabaseHandler::getInstance().addAdmin(room_id, target_uid)) {
        resp_err_fd(fd, "setadmin", errc::DB_ERROR, "设置管理员失败，请稍后再试");
        return 0;
    }
    {
        std::shared_lock<std::shared_mutex> rooms_lock(rooms_mtx);
        std::unique_lock<std::shared_mutex> room_lock(rooms[room_id].mtx);
        rooms[room_id].admins_uid.insert(target_uid);
    }

    resp_ok_fd(fd, "setadmin", {{"user", target}});
    // 全房广播（含发起者）：提示统一由事件渲染，response 不再单独提示，避免出两条
    event_room(room_id, "admin_changed",
               {{"user", target}, {"is_admin", true}, {"by", get_name_of(idx)}}, -1);
    return 0;
}

// ============================================================
// /unsetadmin 取消管理员
// ============================================================
static int cmd_unsetadmin(int idx, const json& args) {
    int fd = get_fd_of(idx);
    if (fd == -1) return 0;

    int room_id = get_current_room_id(idx);
    if (room_id == defaultRoomId) {
        resp_err_fd(fd, "unsetadmin", errc::NOT_IN_ROOM, "大厅没有管理员可取消");
        return 0;
    }
    if (!args.contains("user") || args["user"].get<std::string>().empty()) {
        resp_err_fd(fd, "unsetadmin", errc::PARAM_ERROR, "请指定要取消管理员的用户");
        return 0;
    }
    if (!is_room_owner(room_id, idx)) {
        resp_err_fd(fd, "unsetadmin", errc::PERMISSION_DENIED, "只有房主能取消管理员");
        return 0;
    }

    std::string target = args["user"];
    int target_uid = get_uid_by_username(target);
    if (target_uid == -1) {
        resp_err_fd(fd, "unsetadmin", errc::NO_SUCH_USER, "用户不存在");
        return 0;
    }
    if (target_uid == idx) {
        resp_err_fd(fd, "unsetadmin", errc::CANNOT_TARGET_SELF, "房主不是管理员，无需取消");
        return 0;
    }
    if (!is_room_member(room_id, target_uid)) {
        resp_err_fd(fd, "unsetadmin", errc::NO_SUCH_USER, "该用户不在你的房间");
        return 0;
    }

    if (!DatabaseHandler::getInstance().removeAdmin(room_id, target_uid)) {
        resp_err_fd(fd, "unsetadmin", errc::DB_ERROR, "取消管理员失败，请稍后再试");
        return 0;
    }
    {
        std::shared_lock<std::shared_mutex> rooms_lock(rooms_mtx);
        std::unique_lock<std::shared_mutex> room_lock(rooms[room_id].mtx);
        rooms[room_id].admins_uid.erase(target_uid);
    }

    resp_ok_fd(fd, "unsetadmin", {{"user", target}});
    event_room(room_id, "admin_changed",
               {{"user", target}, {"is_admin", false}, {"by", get_name_of(idx)}}, -1);
    return 0;
}

// ============================================================
// /transfer 转让房主
// ============================================================
static int cmd_transfer(int idx, const json& args) {
    int fd = get_fd_of(idx);
    if (fd == -1) return 0;

    int room_id = get_current_room_id(idx);
    if (room_id == defaultRoomId) {
        resp_err_fd(fd, "transfer", errc::NOT_IN_ROOM, "大厅没有房主可转让");
        return 0;
    }
    if (!is_room_owner(room_id, idx)) {
        resp_err_fd(fd, "transfer", errc::PERMISSION_DENIED, "只有房主能转让房主");
        return 0;
    }
    if (!args.contains("user") || args["user"].get<std::string>().empty()) {
        resp_err_fd(fd, "transfer", errc::PARAM_ERROR, "请指定要转让的用户");
        return 0;
    }

    std::string target = args["user"];
    int target_uid = get_uid_by_username(target);
    if (target_uid == -1) {
        resp_err_fd(fd, "transfer", errc::NO_SUCH_USER, "用户不存在");
        return 0;
    }
    if (target_uid == idx) {
        resp_err_fd(fd, "transfer", errc::CANNOT_TARGET_SELF, "不能把房主转让给自己");
        return 0;
    }
    // 目标必须在线且就在本房间：get_current_room_id 对离线用户返回 -1，
    // 不能改用 is_room_member（它对离线固定成员也返回 true）
    if (get_current_room_id(target_uid) != room_id) {
        resp_err_fd(fd, "transfer", errc::NO_SUCH_USER, "该用户不在你的房间（或已离线）");
        return 0;
    }

    if (!transfer_owner(room_id, target_uid)) {
        resp_err_fd(fd, "transfer", errc::DB_ERROR, "转让失败，请稍后再试");
        return 0;
    }

    resp_ok_fd(fd, "transfer", {{"user", target}});
    event_room(room_id, "owner_changed",
               {{"old_owner", get_name_of(idx)}, {"new_owner", target}}, -1);
    return 0;
}

// ============================================================
// /dissolve 解散房间
// ============================================================
static int cmd_dissolve(int idx, const json& args) {
    int fd = get_fd_of(idx);
    if (fd == -1) return 0;

    int room_id = get_current_room_id(idx);
    if (room_id == defaultRoomId) {
        resp_err_fd(fd, "dissolve", errc::NOT_IN_ROOM, "大厅不可解散");
        return 0;
    }
    if (!is_room_owner(room_id, idx)) {
        resp_err_fd(fd, "dissolve", errc::PERMISSION_DENIED, "只有房主能解散房间");
        return 0;
    }

    // 解散成功时房内每个人（含房主）会先收到 room_dissolved 事件切回大厅页，
    // 客户端靠事件切页，这个 response 只表示命令被受理
    if (!dissolve_room(room_id)) {
        resp_err_fd(fd, "dissolve", errc::DB_ERROR, "解散失败，请稍后再试");
        return 0;
    }

    resp_ok_fd(fd, "dissolve", {{"is_lobby", true}});
    return 0;
}

// ============================================================
// /else 未知命令
// ============================================================
static int cmd_else(int idx, const json& args) {
    resp_err_uid(idx, "help", errc::UNKNOWN_COMMAND,
                 "未知命令，可用命令：/list, /join, /create, /leave, /prv, /psw, /lock, /topic, /info, /setadmin, /unsetadmin, /transfer, /dissolve");
    return 0;
}

// ============================================================
// /exit 退出
// ============================================================
static int cmd_exit(int idx, const json& args) {
    int fd = get_fd_of(idx);
    if (fd == -1) return -1;
    resp_ok_fd(fd, "exit", json::object());
    push_to_close_queue(fd);
    return -1;
}

// ============================================================
// /cgpsw 修改密码
// ============================================================
static int cmd_cgpsw(int idx, const json& args) {
    int fd = get_fd_of(idx);
    if (fd == -1) return 0;

    if (!args.contains("new_password")) {
        resp_err_fd(fd, "cgpsw", errc::PARAM_ERROR, "参数错误");
        return 0;
    }

    std::string new_password = args["new_password"];
    if (!is_valid_password(new_password)) {
        resp_err_fd(fd, "cgpsw", errc::FORMAT_INVALID, "密码格式不合法");
        return 0;
    }

    // 入库边界哈希，和注册同一个约定
    std::string pwd_hash = PasswordHasher::hash(new_password);
    if (pwd_hash.empty()) {
        resp_err_fd(fd, "cgpsw", errc::DB_ERROR, "修改密码失败");
        return 0;
    }
    if (DatabaseHandler::getInstance().updateUserPassword(idx, pwd_hash)) {
        resp_ok_fd(fd, "cgpsw", json::object());
    } else {
        resp_err_fd(fd, "cgpsw", errc::DB_ERROR, "修改密码失败");
    }
    return 0;
}

// ============================================================
// 命令注册
// ============================================================
void init_commands() {
    cmd_map["join"]     = cmd_join;
    cmd_map["kick"]     = cmd_kick;
    cmd_map["list"]     = cmd_list;
    cmd_map["create"]   = cmd_create;
    cmd_map["leave"]    = cmd_leave;
    cmd_map["prv"]      = cmd_prv;
    cmd_map["psw"]      = cmd_psw;
    cmd_map["lock"]     = cmd_lock;
    cmd_map["topic"]    = cmd_topic;
    cmd_map["info"]     = cmd_info;
    cmd_map["setadmin"] = cmd_setadmin;
    cmd_map["unsetadmin"] = cmd_unsetadmin;
    cmd_map["transfer"] = cmd_transfer;
    cmd_map["dissolve"] = cmd_dissolve;
    cmd_map["else"]     = cmd_else;
    cmd_map["exit"]     = cmd_exit;
    cmd_map["help"]     = cmd_else;
    cmd_map["cgpsw"]    = cmd_cgpsw;
    cmd_map["ping"]     = [](int idx, const json& args) { return 0; };
}

// ============================================================
// 数据包入口
// ============================================================
static int handle_packet_impl(int fd, const json& j) {
    // P0：在共享锁内确认连接存在并读取 uid 快照
    int conn_uid = -1;
    {
        std::shared_lock<std::shared_mutex> map_lock(conn_map_mtx);
        auto it = fd_to_connections.find(fd);
        if (it == fd_to_connections.end() || !it->second) return -1;
        conn_uid = it->second->uid;
    }

    std::string type = j.value("type", "");

    // ========== 未认证分支 ==========
    if (conn_uid == -1) {
        if (type == "auth") {
            std::string username = j.value("username", "");
            std::string password = j.value("password", "");

            std::cout << "进入认证分支，用户名：" << username << '\n';

            if (!is_valid_username(username) || !is_valid_password(password)) {
                resp_err_fd(fd, "auth", errc::FORMAT_INVALID, "用户名或密码格式不合法");
                push_to_close_queue(fd);
                return -1;
            }

            std::cout << "Before findUserByName" << std::endl;
            Client client = DatabaseHandler::getInstance().findUserByName(username);
            std::cout << "After findUserByName" << std::endl;

            int uid = client.uid;

            if (uid == -1) {
                // 注册：入库边界哈希，库里只存哈希形态
                std::string pwd_hash = PasswordHasher::hash(password);
                if (pwd_hash.empty()) {
                    resp_err_fd(fd, "auth", errc::REGISTER_FAILED, "注册失败");
                    push_to_close_queue(fd);
                    return -1;
                }
                bool isRegisterSuccess = DatabaseHandler::getInstance().registerUser(username, pwd_hash, defaultRoomId);
                if (isRegisterSuccess) {
                    uid = DatabaseHandler::getInstance().getUidByName(username);

                    // P0：连接表 + 连接字段的写入统一持独占锁
                    {
                        std::unique_lock<std::shared_mutex> map_lock(conn_map_mtx);
                        uid_to_fd[uid] = fd;
                        fd_to_uid[fd] = uid;
                        auto it = fd_to_connections.find(fd);
                        if (it != fd_to_connections.end() && it->second) {
                            Connection& conn = *it->second;
                            conn.phase = PHASE_ACTIVE;
                            conn.last_ping = time(NULL);
                            conn.fd = fd;
                            conn.uid = uid;
                            conn.current_room_id = defaultRoomId;
                            uid_to_connections[uid] = it->second;  // 共享同一对象的所有权
                        }
                    }
                    {
                        std::unique_lock<std::shared_mutex> name_lock(name_map_mtx);
                        name_to_uid[username] = uid;
                        uid_to_name[uid] = username;
                    }

                    {
                        std::shared_lock<std::shared_mutex> rooms_lock(rooms_mtx);
                        std::unique_lock<std::shared_mutex> room_lock(rooms[defaultRoomId].mtx);
                        rooms[defaultRoomId].online_members_uid.insert(uid);
                    }

                    std::string lobby_name;
                    {
                        std::shared_lock<std::shared_mutex> rooms_lock(rooms_mtx);
                        std::shared_lock<std::shared_mutex> room_lock(rooms[defaultRoomId].mtx);
                        lobby_name = rooms[defaultRoomId].name;
                    }
                    resp_ok_fd(fd, "auth", {{"uid", uid}, {"username", username},
                                            {"registered", true},
                                            {"room", {{"id", defaultRoomId}, {"name", lobby_name},
                                                      {"is_lobby", true}}}});
                    printf("新用户 %s (UID=%d) 登录成功\n", username.c_str(), uid);
                    event_room(defaultRoomId, "member_join", {{"name", username}}, uid);
                    DatabaseHandler::getInstance().updateUserRoom(uid, defaultRoomId);

                    return 0;
                } else {
                    resp_err_fd(fd, "auth", errc::REGISTER_FAILED, "注册失败");
                    push_to_close_queue(fd);
                    return -1;
                }
            }

            // 登录：哈希数据走 verify；老明文数据比对通过后顺手升级为哈希（升级失败不挡登录，下次登录再试）
            bool auth_ok = false;
            if (PasswordHasher::isHashed(client.password)) {
                auth_ok = PasswordHasher::verify(client.password, password);
            } else if (client.password == password) {
                std::string upgraded = PasswordHasher::hash(password);
                if (!upgraded.empty() &&
                    DatabaseHandler::getInstance().updateUserPassword(uid, upgraded)) {
                    client.password = upgraded;
                }
                auth_ok = true;
            }
            if (auth_ok) {
                std::cout << "进入登陆" << '\n';

                // 同一账号重复登录：先在共享锁内查旧 fd，放锁后再清理
                //（cleanup_connection 需要独占锁，不能在持共享锁时调用）
                int old_fd = -1;
                {
                    std::shared_lock<std::shared_mutex> map_lock(conn_map_mtx);
                    auto old_fd_it = uid_to_fd.find(uid);
                    if (old_fd_it != uid_to_fd.end() && old_fd_it->second != fd) {
                        old_fd = old_fd_it->second;
                    }
                }
                if (old_fd != -1) {
                    // worker 不能直接 cleanup：会与主循环对连接表的并发读写冲突（TSan 报警点）。
                    // 改由主线程排空关闭队列时间接触发，保证"清理只由主线程执行"的不变量
                    push_to_close_queue(old_fd);
                }

                int room_id = client.current_room_id;
                std::cout << "恢复房间的时候，他的房间id是" << room_id << '\n';

                {
                    std::unique_lock<std::shared_mutex> map_lock(conn_map_mtx);
                    uid_to_fd[uid] = fd;
                    fd_to_uid[fd] = uid;
                    auto it = fd_to_connections.find(fd);
                    if (it != fd_to_connections.end() && it->second) {
                        Connection& conn = *it->second;
                        conn.uid = uid;
                        conn.phase = PHASE_ACTIVE;
                        conn.last_ping = time(NULL);
                        conn.current_room_id = room_id;
                        uid_to_connections[uid] = it->second;  // 共享同一对象的所有权
                    }
                }
                {
                    std::unique_lock<std::shared_mutex> name_lock(name_map_mtx);
                    uid_to_name[uid] = client.name;
                    name_to_uid[client.name] = uid;
                }
                std::cout << "登陆的时候，uid对应的名字是" << get_name_of(uid) << '\n';
                std::cout << "登陆时候，房间的id是" << get_current_room_id(uid) << '\n';

                // 检查内存中是否有该房间；不在则用幂等复活函数从数据库恢复
                bool room_in_memory;
                {
                    std::shared_lock<std::shared_mutex> rooms_lock(rooms_mtx);
                    room_in_memory = (rooms.find(room_id) != rooms.end());
                }

                if (!room_in_memory && !revive_room_from_db(room_id)) {
                    // 数据库里也不存在：降级回大厅
                    std::cerr << "用户 " << uid << " 所在的房间 " << room_id
                              << " 在数据库中不存在！" << std::endl;
                    room_id = defaultRoomId;
                    {
                        std::unique_lock<std::shared_mutex> map_lock(conn_map_mtx);
                        auto it = uid_to_connections.find(uid);
                        if (it != uid_to_connections.end() && it->second != nullptr) {
                            it->second->current_room_id = room_id;
                            it->second->fd = fd;
                            it->second->uid = uid;
                        }
                    }
                    std::cout << "登陆的时候，他的房间id是" << get_current_room_id(uid) << '\n';

                    {
                        std::shared_lock<std::shared_mutex> rooms_lock(rooms_mtx);
                        auto lobby_it = rooms.find(defaultRoomId);
                        if (lobby_it != rooms.end()) {
                            std::unique_lock<std::shared_mutex> room_lock(lobby_it->second.mtx);
                            lobby_it->second.online_members_uid.insert(uid);
                        }
                    }

                    std::string room_name;
                    {
                        std::shared_lock<std::shared_mutex> rooms_lock(rooms_mtx);
                        auto lobby_it = rooms.find(room_id);
                        if (lobby_it != rooms.end()) {
                            std::shared_lock<std::shared_mutex> room_lock(lobby_it->second.mtx);
                            room_name = lobby_it->second.name;
                        }
                    }
                    resp_ok_fd(fd, "auth", {{"uid", uid}, {"username", client.name},
                                            {"registered", false},
                                            {"room", {{"id", room_id}, {"name", room_name},
                                                      {"is_lobby", room_id == defaultRoomId}}}});
                    return 0;
                }

                {
                    std::shared_lock<std::shared_mutex> rooms_lock(rooms_mtx);
                    auto room_it = rooms.find(room_id);
                    if (room_it != rooms.end()) {
                        // 成员集合是写操作，房间锁必须独占；find() 核实存在，不用 operator[]
                        std::unique_lock<std::shared_mutex> room_lock(room_it->second.mtx);
                        room_it->second.online_members_uid.insert(uid);
                    }
                }

                event_room(room_id, "member_join", {{"name", client.name}}, uid);

                std::string room_name;
                {
                    std::shared_lock<std::shared_mutex> rooms_lock(rooms_mtx);
                    std::shared_lock<std::shared_mutex> room_lock(rooms[room_id].mtx);
                    room_name = rooms[room_id].name;
                }
                resp_ok_fd(fd, "auth", {{"uid", uid}, {"username", client.name},
                                        {"registered", false},
                                        {"room", {{"id", room_id}, {"name", room_name},
                                                  {"is_lobby", room_id == defaultRoomId}}}});

                printf("用户 %s (UID=%d) 登录成功\n", client.name.c_str(), uid);
                {
                    std::shared_lock<std::shared_mutex> rooms_lock(rooms_mtx);
                    std::shared_lock<std::shared_mutex> room_lock(rooms[room_id].mtx);
                    for (int member_uid : rooms[room_id].online_members_uid) {
                        std::cout << "成员UID: " << member_uid << std::endl;
                    }
                }

                return 0;
            } else {
                resp_err_fd(fd, "auth", errc::WRONG_PASSWORD, "密码错误");
                push_to_close_queue(fd);
                return -1;
            }
        } else {
            resp_err_fd(fd, type, errc::NOT_LOGGED_IN, "请先登录");
            push_to_close_queue(fd);
            return -1;
        }
    }

    // ========== 已认证分支 ==========
    if (type == "chat") {
        std::string msg = j.value("message", "");
        int uid;
        {
            std::shared_lock<std::shared_mutex> map_lock(conn_map_mtx);
            auto it = fd_to_uid.find(fd);
            if (it == fd_to_uid.end()) return -1;
            uid = it->second;
        }
        printf("收到聊天请求\n");
        int roomId = get_current_room_id(uid);
        // 不再回 "服务端收到" ack；广播改结构化 event（发送方被 exclude，本地自行回显）
        event_room(roomId, "chat", {{"uid", uid}, {"name", get_name_of(uid)},
                                    {"room_id", roomId}, {"text", msg}}, uid);
        return 0;
    }

    json args = j.value("args", json::object());
    int ret = handle_cmd(conn_uid, type, args);
    return ret;
}

// 数据包入口：字段类型不对时 nlohmann 的 value() 会抛 type_error，
// 而这里是在 worker 线程里跑的，异常逃出线程函数就是 std::terminate（整服退出）。
// 所以在最外层兜住，回一条 PARAM_ERROR 给客户端，而不是让服务器死掉。
//
// 第二个参数 conn_id 是"这条任务该作用在谁身上"的凭证：
// 主线程派发任务时携带的是连接代次，而任务可能在队列里排上一阵子才被执行。
// 这段时间里原来的连接完全可能已经断开、fd 被 close，然后被内核复用给一条新连接。
// 如果只管 fd 号就干活，这条迟到的命令就会作用到一个陌生人身上
// （给别人的客户端回包、甚至把别人的连接当成自己的来认证）。
// 所以执行前先核对：这个 fd 现在对应的连接，代次还是不是当初那个？
int handle_packet(int fd, uint64_t conn_id, const json& j) {
    {
        std::shared_lock<std::shared_mutex> map_lock(conn_map_mtx);
        auto it = fd_to_connections.find(fd);
        if (it == fd_to_connections.end() || !it->second || it->second->conn_id != conn_id) {
            // 连接已经没了，或者这个 fd 号已经换成了另一条连接：整条任务作废。
            // 注意这里只是"丢弃"，不做任何清理 —— 新连接不关我们的事。
            std::cout << "[dispatch] 丢弃过期任务：fd=" << fd
                      << "（连接已关闭或 fd 已被复用）" << std::endl;
            return 0;
        }
    }
    // 说明：核对和下面 handle_packet_impl 里那次查表之间仍有微秒级的空隙
    // （理论上仍可能被复用），但相比"整段排队时间"已经压缩了几个数量级；
    // 要彻底消除得把连接对象本身传给任务，那是一次更大的改造。
    try {
        return handle_packet_impl(fd, j);
    } catch (const std::exception &e) {
        std::cerr << "处理数据包异常: " << e.what() << std::endl;
        std::string cmd = (j.is_object() && j.contains("type") && j["type"].is_string())
                              ? j["type"].get<std::string>() : "unknown";
        resp_err_fd(fd, cmd, errc::PARAM_ERROR, "参数类型错误");
        return 0;
    }
}
