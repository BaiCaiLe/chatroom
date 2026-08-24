#include "command_handler.h"
#include "globals.h"
#include "client_manager.h"
#include "room_manager.h"
#include "server.h"
#include "net_send.h"
#include "database_manager.h"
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
        post_to_uid(idx, "未知命令: " + type + "\n");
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
        send_to_client(fd, "ERR 请输入房间名称\n");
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
        send_to_client(fd, "不能重复加入房间\n");
        return 0;
    }

    std::cout << "现在的房间号是" << current_room_id << "要加入" << room_name << std::endl;

    JoinRoomResult join_ret = join_room(idx, room_name, pwd);

    if (join_ret == JoinRoomResult::SUCCESS) {
        int new_room_id = get_current_room_id(idx);
        std::string ok_msg = ">>> 已加入房间 " + room_name + " <<<\n";
        send_to_client(fd, ok_msg);
        std::string join_broadcast = ">>> " + get_name_of(idx) + " 加入了房间 <<<\n";
        broadcast_to_room(new_room_id, join_broadcast, idx);
    } else if (join_ret == JoinRoomResult::WRONG_PASSWORD) {
        send_to_client(fd, "密码错误,请在房间后输入空格并输入密码\n");
    } else if (join_ret == JoinRoomResult::ROOM_LOCKED) {
        send_to_client(fd, "房间已锁定，暂时无法加入\n");
    } else if (join_ret == JoinRoomResult::ROOM_NOT_FOUND) {
        send_to_client(fd, "房间不存在\n");
    } else if (join_ret == JoinRoomResult::FAILED_TO_MOVE) {
        send_to_client(fd, "数据库迁移失败，请稍后再试\n");
    } else if (join_ret == JoinRoomResult::OWNER_CANNOT_LEAVE) {
        send_to_client(fd, "房主不能离开房间,请使用命令转移房主\n");
    } else if (join_ret == JoinRoomResult::ALREADY_IN_ROOM) {
        send_to_client(fd, "已经在房间里\n");
    } else if (join_ret == JoinRoomResult::ROOM_FULL) {
        send_to_client(fd, "房间已满，无法加入\n");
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
        send_to_client(fd, "[错误] 请指定要踢出的用户\n");
        return 0;
    }

    std::string target = args["user"];
    std::cout << "要踢的人是" << target << std::endl;
    std::cout << "uid是" << get_uid_by_username(target) << std::endl;

    if (target == get_name_of(idx)) {
        send_to_client(fd, "ERR 不能踢自己\n");
        return 0;
    }

    int target_uid = get_uid_by_username(target);
    if (target_uid == -1) {
        send_to_client(fd, "ERR 房间内无此用户\n");
        return 0;
    }

    printf("要被踢出去的客户端uid = %d\n", target_uid);

    int room_id = get_current_room_id(idx);
    if (!is_room_member(room_id, target_uid)) {
        send_to_client(fd, "ERR 房间内无此用户\n");
        return 0;
    }

    bool is_owner = is_room_owner(room_id, idx);
    bool is_admin = is_room_admin(room_id, idx);
    bool is_target_common = !is_room_owner(room_id, target_uid) && !is_room_admin(room_id, target_uid);

    if (is_owner || (is_admin && is_target_common)) {
        leave_room_passive(target_uid);
        send_to_client(fd, ">>> 已将 " + target + " 踢出房间 <<<\n");
        post_to_uid(target_uid, ">>> 你已被踢出房间 <<<\n");
    } else {
        send_to_client(fd, "ERR 状态错误，无法踢人\n");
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
        std::string list_msg = get_all_rooms_list();
        send_to_client(fd, list_msg);
    } else {
        std::string list_msg = get_room_member_list(room_id);
        send_to_client(fd, list_msg);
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
        send_to_client(fd, "ERR 只能在大厅创建房间，请先离开当前房间\n");
        return 0;
    }

    if (!args.contains("room")) {
        send_to_client(fd, "ERR 请输入房间名称\n");
        return 0;
    }

    std::string room_name = args["room"];
    int new_id = create_room(room_name, idx);
    if (new_id == -1) {
        send_to_client(fd, "ERR 房间已存在\n");
        return 0;
    }

    // 内存修改：房间已在 create_room 中加好，这里只补充 online_members_uid
    {
        std::shared_lock<std::shared_mutex> rooms_lock(rooms_mtx);
        std::unique_lock<std::shared_mutex> room_lock(rooms[new_id].mtx);
        rooms[new_id].online_members_uid.insert(idx);
    }

    {
        std::unique_lock<std::shared_mutex> map_lock(conn_map_mtx);
        auto it = uid_to_connections.find(idx);
        if (it != uid_to_connections.end() && it->second != nullptr) {
            it->second->current_room_id = new_id;
        }
    }

    printf("名字是%s，uid是%d，现在的房间是%d\n",
           get_name_of(idx).c_str(), idx, get_current_room_id(idx));

    std::string ok_msg = ">>> 已创建房间 " + room_name + " <<<\n";
    send_to_client(fd, ok_msg);
    std::string create_broadcast = ">>> " + get_name_of(idx) + " 创建了房间 <<<\n";
    broadcast_to_room(defaultRoomId, create_broadcast, idx);

    return 0;
}

// ============================================================
// /leave
// ============================================================
static int cmd_leave(int idx, const json& args) {
    if (!conn_exists(idx)) return 0;

    if (get_current_room_id(idx) == defaultRoomId) {
        post_to_uid(idx, "ERR 大厅无法离开\n");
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
        send_to_client(fd, "ERR 参数错误\n");
        return 0;
    }

    std::string toUser = args["to"];
    std::string msg = args["text"];

    if (toUser == get_name_of(idx)) {
        send_to_client(fd, "ERR 不能私聊自己\n");
        return 0;
    }

    std::string prv_msg = ">>> " + get_name_of(idx) + " 私聊 " + toUser + " <<<\n" + msg + "\n";

    int send_uid = get_uid_by_username(toUser);
    if (!conn_exists(send_uid)) {
        send_to_client(fd, "ERR 用户不存在\n");
        return 0;
    }

    post_to_uid(send_uid, prv_msg);
    send_to_client(fd, prv_msg);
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
        send_to_client(fd, ">>> 已设置房间密码 <<<\n");
    } else {
        send_to_client(fd, "ERR 状态错误，无法设置密码\n");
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
        {
            std::shared_lock<std::shared_mutex> rooms_lock(rooms_mtx);
            std::unique_lock<std::shared_mutex> room_lock(rooms[room_id].mtx);
            if (args["lock"] == "on") {
                rooms[room_id].locked = true;
                locked = true;
                send_to_client(fd, ">>> 已锁定房间 <<<\n");
            } else if (args["lock"] == "off") {
                rooms[room_id].locked = false;
                locked = false;
                send_to_client(fd, ">>> 已解锁房间 <<<\n");
            } else {
                send_to_client(fd, "ERR 参数错误\n");
                return 0;
            }
        }
        DatabaseHandler::getInstance().updateRoomLocked(room_id, locked);
    } else {
        send_to_client(fd, "ERR 状态错误，无法锁定房间\n");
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
            send_to_client(fd, ">>> 已设置房间主题 <<<\n");
        }
    } else {
        send_to_client(fd, "ERR 状态错误，无法设置主题\n");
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
    std::string name, topic, locked_str, pwd;
    {
        std::shared_lock<std::shared_mutex> rooms_lock(rooms_mtx);
        std::shared_lock<std::shared_mutex> room_lock(rooms[room_id].mtx);
        name = rooms[room_id].name;
        topic = rooms[room_id].topic;
        locked_str = rooms[room_id].locked ? "已锁定" : "未锁定";
        pwd = rooms[room_id].password;
    }

    std::string info_msg = ">>> 房间名: " + name + " " + topic + "\n";
    info_msg += ">>> 是否锁定: " + locked_str + "\n";
    info_msg += ">>> 房间密码: " + pwd + "\n";
    send_to_client(fd, info_msg);
    return 0;
}

// ============================================================
// /setadmin 设置管理员
// ============================================================
static int cmd_setadmin(int idx, const json& args) {
    int fd = get_fd_of(idx);
    if (fd == -1) return 0;

    int room_id = get_current_room_id(idx);
    if (is_room_owner(room_id, idx) && args.contains("user")) {
        int target_uid = get_uid_by_username(args["user"]);
        if (target_uid == -1) {
            send_to_client(fd, "ERR 用户不存在\n");
            return 0;
        }
        {
            std::shared_lock<std::shared_mutex> rooms_lock(rooms_mtx);
            std::unique_lock<std::shared_mutex> room_lock(rooms[room_id].mtx);
            rooms[room_id].admins_uid.insert(target_uid);
        }
        DatabaseHandler::getInstance().addAdmin(room_id, target_uid);
        send_to_client(fd, ">>> 已设置管理员 <<<\n");
    } else {
        send_to_client(fd, "ERR 状态错误，无法设置管理员\n");
    }
    return 0;
}

// ============================================================
// /unsetadmin 取消管理员
// ============================================================
static int cmd_unsetadmin(int idx, const json& args) {
    int fd = get_fd_of(idx);
    if (fd == -1) return 0;

    int room_id = get_current_room_id(idx);
    if (is_room_owner(room_id, idx) && args.contains("user")) {
        int target_uid = get_uid_by_username(args["user"]);
        if (target_uid == -1) {
            send_to_client(fd, "ERR 用户不存在\n");
            return 0;
        }
        {
            std::shared_lock<std::shared_mutex> rooms_lock(rooms_mtx);
            std::unique_lock<std::shared_mutex> room_lock(rooms[room_id].mtx);
            rooms[room_id].admins_uid.erase(target_uid);
        }
        DatabaseHandler::getInstance().removeAdmin(room_id, target_uid);
        send_to_client(fd, ">>> 已取消管理员 <<<\n");
    } else {
        send_to_client(fd, "ERR 状态错误，无法取消管理员\n");
    }
    return 0;
}

// ============================================================
// /else 未知命令
// ============================================================
static int cmd_else(int idx, const json& args) {
    post_to_uid(idx, "未知命令，可用命令：/list, /join, /create, /leave, /prv, /psw, /lock, /topic, /info, /setadmin, /unsetadmin\n");
    return 0;
}

// ============================================================
// /exit 退出
// ============================================================
static int cmd_exit(int idx, const json& args) {
    int fd = get_fd_of(idx);
    if (fd == -1) return -1;
    send_to_client(fd, ">>> 已退出聊天室 <<<\n");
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
        send_to_client(fd, "ERR 参数错误\n");
        return 0;
    }

    std::string new_password = args["new_password"];
    if (!is_valid_password(new_password)) {
        send_to_client(fd, "ERR 密码格式不合法\n");
        return 0;
    }

    if (DatabaseHandler::getInstance().updateUserPassword(idx, new_password)) {
        send_to_client(fd, ">>> 已修改密码 <<<\n");
    } else {
        send_to_client(fd, "ERR 修改密码失败\n");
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
    cmd_map["else"]     = cmd_else;
    cmd_map["exit"]     = cmd_exit;
    cmd_map["help"]     = cmd_else;
    cmd_map["cgpsw"]    = cmd_cgpsw;
    cmd_map["ping"]     = [](int idx, const json& args) { return 0; };
}

// ============================================================
// 数据包入口
// ============================================================
int handle_packet(int fd, const json& j) {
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
                post_to_fd(fd, "ERR 格式不合法\n");
                push_to_close_queue(fd);
                return -1;
            }

            std::cout << "Before findUserByName" << std::endl;
            Client client = DatabaseHandler::getInstance().findUserByName(username);
            std::cout << "After findUserByName" << std::endl;
            std::cout << client.name << client.current_room_id << client.password << client.uid << '\n';

            int uid = client.uid;

            if (uid == -1) {
                // 注册
                bool isRegisterSuccess = DatabaseHandler::getInstance().registerUser(username, password, defaultRoomId);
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

                    std::string welcome = ">>> 欢迎 " + username + " 加入聊天室 <<<\n";
                    post_to_fd(fd, welcome);
                    printf("新用户 %s (UID=%d) 登录成功\n", username.c_str(), uid);
                    std::string join_msg = ">>> " + username + " 加入了房间 <<<\n";
                    printf("用户的id是%d\n", uid);
                    printf("用户的现在房间是%d\n", client.current_room_id);
                    broadcast_to_room(defaultRoomId, join_msg, uid);
                    DatabaseHandler::getInstance().updateUserRoom(uid, defaultRoomId);

                    return 0;
                } else {
                    post_to_fd(fd, "ERR 注册失败\n");
                    push_to_close_queue(fd);
                    return -1;
                }
            }

            // 登录
            if (client.password == password) {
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
                    post_to_fd(fd, "欢迎回到 " + room_name + "\n");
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

                std::string join_msg = ">>> " + client.name + " 回到了房间 <<<\n";
                broadcast_to_room(room_id, join_msg, uid);

                std::string room_name;
                {
                    std::shared_lock<std::shared_mutex> rooms_lock(rooms_mtx);
                    std::shared_lock<std::shared_mutex> room_lock(rooms[room_id].mtx);
                    room_name = rooms[room_id].name;
                }
                post_to_fd(fd, "欢迎回到 " + room_name + "\n");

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
                post_to_fd(fd, "ERR 密码错误\n");
                push_to_close_queue(fd);
                return -1;
            }
        } else {
            post_to_fd(fd, "ERR 请先登录\n");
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
        std::string out = "[" + get_name_of(uid) + "]: " + msg + "\n";
        printf("收到聊天请求\n");
        post_to_fd(fd, "服务端收到\n");
        int roomId = get_current_room_id(uid);
        std::cout << "roomId是" << roomId << '\n';
        broadcast_to_room(roomId, out, uid);
        return 0;
    }

    json args = j.value("args", json::object());
    int ret = handle_cmd(conn_uid, type, args);
    return ret;
}
