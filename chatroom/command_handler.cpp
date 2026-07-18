#include "command_handler.h"
#include "globals.h"
#include "client_manager.h"
#include "room_manager.h"
#include <cstdio>
#include <string>
extern std::unordered_map<int,Client> clients;
static std::unordered_map<std::string,CommandHandler> cmd_map;
int handle_cmd(int idx, const std::string& type, const json& args) {
    auto it = cmd_map.find(type);
    if (it != cmd_map.end()) {
        return it->second(idx, args);   // 执行命令，返回其返回值
    } else {
        auto it_fd = uid_to_fd.find(idx);
        if (it_fd != uid_to_fd.end()) {
            send_to_client(it_fd->second, "未知命令: " + type + "\n");
        }
        return 0;
    }
}


static int cmd_join(int idx,const json&args){
    //参数不对，直接拦截
    auto it_fd = uid_to_fd.find(idx);
    if(it_fd==uid_to_fd.end()) return 0;
    int fd=it_fd->second;
    if (!args.contains("room")) {
        send_to_client(fd, "ERR 请输入房间名称\n");
        return 0 ;
    }
    //提取参数
    std::string room_name = args["room"];
    std::string pwd=args.value("pwd","");
    //判断是否重复，不得加入重复加入房间
    if(clients[idx].current_room_id==roomNameToId[room_name]){
        std::string msg="不能重复加入房间或房间不存在\n";
        send_to_client(fd,msg);
        return 0;
    }
    //加入房间
    JoinRoomResult join_ret=join_room(idx, room_name,pwd);
    //离开大厅
    //if(clients[idx].current_room_id==defaultRoomId) rooms[defaultRoomId].members.erase(clients[idx].fd);
        
        if (join_ret==JoinRoomResult::SUCCESS) {
            std::string ok_msg = ">>> 已加入房间 " + room_name + " <<<\n";
            send_to_client(fd, ok_msg);
            std::string join_broadcast = ">>> " + clients[idx].name + " 加入了房间 <<<\n";
            broadcast_to_room(clients[idx].current_room_id, join_broadcast, clients[idx].uid);
        }else if(join_ret==JoinRoomResult::WRONG_PASSWORD){
            send_to_client(fd, "密码错误,请在房间后输入空格并输入密码\n");
        }else if(join_ret==JoinRoomResult::ROOM_LOCKED){
            send_to_client(fd, "房间已锁定，暂时无法加入\n");
        }else if(join_ret==JoinRoomResult::ROOM_NOT_FOUND){
            send_to_client(fd, "房间不存在\n");
    }
    return 0;
}
static int cmd_kick(int idx,const json&args){
    auto it_fd = uid_to_fd.find(idx);
    if(it_fd==uid_to_fd.end()) return 0;
    int fd=it_fd->second;
        printf("kick\n");
        if (!args.contains("user") || args["user"].get<std::string>().empty()) {
            send_to_client(fd, "[错误] 请指定要踢出的用户\n");
            return 0;
        }   
        std::string target = args["user"];
        //不能踢自己
        if(target==clients[idx].name){
            send_to_client(fd,"ERR 不能踢自己\n");
            return 0;
        }
        //被踢除去的人的uid
        int target_uid=get_uid_by_username(target);
        if(target_uid==-1){
            //目标用户不存在
            send_to_client(fd,"ERR 房间内无此用户\n");
            return 0;
        }
        printf("要被踢出去的客户端fd = %d\n",target_uid);
        //根据客户端的fd判断是否在房间
        if(!is_room_member(clients[idx].current_room_id,target_uid)){
            send_to_client(fd,"ERR 房间内无此用户\n");
            return 0;
        }
        //终于可以踢人了
        //发起人是房主
        bool is_owner=is_room_owner(clients[idx].current_room_id,idx);
        //发起人是管理员
        bool is_admin=is_room_admin(clients[idx].current_room_id,idx);
        //目标人是普通用户
        bool is_target_common=!is_room_owner(clients[idx].current_room_id,target_uid)&&!is_room_admin(clients[idx].current_room_id,target_uid);
        //房主||(管理员&&踢掉普通用户)
        if(is_owner||(is_admin&&is_target_common)){
                leave_room_passive(get_uid_by_username(target));
                send_to_client(fd, ">>> 已将 " + target + " 踢出房间 <<<\n");
                //通知被踢的人
                auto it_target_fd = uid_to_fd.find(target_uid);
                if(it_target_fd!=uid_to_fd.end()){
                    send_to_client(it_target_fd->second, ">>> 你已被踢出房间 <<<\n");
                }
        }
        else{
            send_to_client(fd,"ERR 状态错误，无法踢人\n");
        }
        return 0;
}
static int cmd_list(int idx,const json&args){
    auto it_fd = uid_to_fd.find(idx);
    if(it_fd==uid_to_fd.end()) return 0;
    int fd=it_fd->second;
    if (clients[idx].current_room_id == defaultRoomId) {
            std::string list_msg = get_all_rooms_list();
            send_to_client(fd, list_msg);
    } else {
        std::string list_msg = get_room_member_list(clients[idx].current_room_id);
        send_to_client(fd, list_msg);
    }
    return 0;
}
static int cmd_create(int idx,const json&args){
    auto it_fd = uid_to_fd.find(idx);
    if(it_fd==uid_to_fd.end()) return 0;
    int fd=it_fd->second;
    if(clients[idx].current_room_id==defaultRoomId) rooms[defaultRoomId].members_uid.erase(clients[idx].uid);
        if (!args.contains("room")) {
            send_to_client(fd, "ERR 请输入房间名称\n");
            return 0;
        }
        std::string room_name = args["room"];
        int new_id = create_room(room_name, clients[idx].uid);
        if (new_id == -1) {
            send_to_client(fd, "ERR 房间已存在\n");
            return 0;
        }
        // 离开当前房间（若有）
        if (clients[idx].current_room_id != -1) {
            leave_room(idx);
        }
        //加入新的房间
        clients[idx].current_room_id = new_id;
        rooms[new_id].members_uid.insert(clients[idx].uid);
        std::string ok_msg = ">>> 已创建房间 " + room_name + " <<<\n";
        send_to_client(fd, ok_msg);
        std::string create_broadcast = ">>> " + clients[idx].name + " 创建了房间 <<<\n";
        //创建房间广播
        broadcast_to_room(defaultRoomId, create_broadcast, clients[idx].uid);
        
        rooms[new_id].owner_uid = clients[idx].uid;
        rooms[new_id].owner = clients[idx].name;
        return 0;
}
static int cmd_leave(int idx,const json&args){
    auto it_fd = uid_to_fd.find(idx);
    if(it_fd==uid_to_fd.end()) return 0;
    int fd=it_fd->second;
    if (clients[idx].current_room_id == defaultRoomId) {
            send_to_client(fd, "ERR 大厅无法离开\n");
            return 0;
        }
        leave_room_initiative(idx);
        send_to_client(fd, ">>> 已离开房间，回到大厅 <<<\n");
        return 0;
}
static int cmd_prv(int idx,const json&args){
    auto it_fd = uid_to_fd.find(idx);
    if(it_fd==uid_to_fd.end()) return 0;
    int fd=it_fd->second;
    if(!args.contains("to")||!args.contains("text")){
            send_to_client(fd,"ERR 参数错误\n");
            return 0;
        }
        std::string toUser=args["to"];
        std::string msg=args["text"];
        if(toUser==clients[idx].name){
            send_to_client(fd,"ERR 不能私聊自己\n");
            return 0;
        }
        std::string prv_msg = ">>> " + clients[idx].name + " 私聊 " + toUser + " <<<\n" + msg + "\n";
        //发送给目标用户
        int send_uid=get_uid_by_username(toUser);
        auto it=uid_to_fd.find(send_uid);
        if(it==uid_to_fd.end()) {
            send_to_client(fd,"ERR 用户不存在\n");
            return 0;
        }
        //发送给私聊对象
        send_to_client(it->second,prv_msg);
        //发送给发起人
        send_to_client(fd,prv_msg);
        return 0;
}
static int cmd_psw(int idx,const json&args){
    //确实是房主
    auto it_fd = uid_to_fd.find(idx);
    if(it_fd==uid_to_fd.end()) return 0;
    int fd=it_fd->second;
    if(is_room_owner(clients[idx].current_room_id,clients[idx].uid)){
        rooms[clients[idx].current_room_id].password=args["password"];
        send_to_client(fd,">>> 已设置房间密码 <<<\n");
    }
    else{
       send_to_client(fd,"ERR 状态错误，无法设置密码\n");
    }
    return 0;
}
static int cmd_lock(int idx,const json&args){
    auto it_fd = uid_to_fd.find(idx);
    if(it_fd==uid_to_fd.end()) return 0;
    int fd=it_fd->second;
    if(is_room_owner(clients[idx].current_room_id,clients[idx].uid)&&args.contains("lock")){
        if(args["lock"]=="on"){
            rooms[clients[idx].current_room_id].locked=true;
            send_to_client(fd,">>> 已锁定房间 <<<\n");
        }
        else if(args["lock"]=="off"){
            rooms[clients[idx].current_room_id].locked=false;
            send_to_client(fd,">>> 已解锁房间 <<<\n");
        }
    }
    else{
        send_to_client(fd,"ERR 状态错误，无法锁定房间\n");
    }
    return 0;
}
static int cmd_topic(int idx,const json&args){
    auto it_fd = uid_to_fd.find(idx);
    if(it_fd==uid_to_fd.end()) return 0;
    int fd=it_fd->second;
    if((is_room_owner(clients[idx].current_room_id,clients[idx].uid)||is_room_admin(clients[idx].current_room_id,clients[idx].uid))&&args.contains("topic")){
            rooms[clients[idx].current_room_id].topic=args["topic"];
            send_to_client(fd,">>> 已设置房间主题 <<<\n");
        }
        else{
            send_to_client(fd,"ERR 状态错误，无法设置主题\n");
        }
    return 0;
}
static int cmd_info(int idx,const json&args){
    auto it_fd = uid_to_fd.find(idx);
    if(it_fd==uid_to_fd.end()) return 0;
    int fd=it_fd->second;
    std::string roomnametopic=rooms[clients[idx].current_room_id].name+" "+rooms[clients[idx].current_room_id].topic;
    std::string info_msg=">>> 房间名: "+roomnametopic+"\n";
    std::string locked=rooms[clients[idx].current_room_id].locked?"已锁定":"未锁定";
    info_msg+=">>> 是否锁定: "+locked+"\n";
    info_msg+=">>> 房间密码: "+rooms[clients[idx].current_room_id].password+"\n";
    send_to_client(fd,info_msg);
    return 0;
}
static int cmd_setadmin(int idx,const json&args){
    auto it_fd = uid_to_fd.find(idx);
    if(it_fd==uid_to_fd.end()) return 0;
    int fd=it_fd->second;
    if(is_room_owner(clients[idx].current_room_id,clients[idx].uid)&&args.contains("user")){
        rooms[clients[idx].current_room_id].admins_uid.insert(clients[get_uid_by_username(args["user"])].uid);
        send_to_client(fd,">>> 已设置管理员 <<<\n");
    }
    else{
        send_to_client(fd,"ERR 状态错误，无法设置管理员\n");
    }
    return 0;
}
static int cmd_unsetadmin(int idx,const json&args){
    auto it_fd = uid_to_fd.find(idx);
    if(it_fd==uid_to_fd.end()) return 0;
    int fd=it_fd->second;
    if(is_room_owner(clients[idx].current_room_id,clients[idx].uid)&&args.contains("user")){
        rooms[clients[idx].current_room_id].admins_uid.erase(clients[get_uid_by_username(args["user"])].uid);
        send_to_client(fd,">>> 已取消管理员 <<<\n");
    }
    else{
        send_to_client(fd,"ERR 状态错误，无法取消管理员\n");
    }
    return 0;
}
    
static int cmd_else(int idx,const json&args){
    int fd=uid_to_fd[idx];
        send_to_client(fd, "未知命令，可用命令：/list, /join, /create, /leave,/prv,/psw,/lock,/topic,/info,/setadmin,/unsetadmin\n");
    return 0;
}
static int cmd_exit(int idx,const json&args){
    auto it_fd = uid_to_fd.find(idx);
    if(it_fd==uid_to_fd.end()) return -1;
    int fd=it_fd->second;
    send_to_client(fd, ">>> 已退出聊天室 <<<\n");
    remove_client(idx);
    return -1;
}
static int cmd_cgpsw(int idx,const json&args){
    auto it_fd = uid_to_fd.find(idx);
    if(it_fd==uid_to_fd.end()) return 0;
    int fd=it_fd->second;
    if(!args.contains("new_password")){
        send_to_client(fd,"ERR 参数错误\n");
        return 0;
    }
    std::string new_password=args["new_password"];
    if(!is_valid_password(new_password)){
        send_to_client(fd,"ERR 密码格式不合法\n");
        return 0;
    }
    clients[idx].password=new_password;
    send_to_client(fd,">>> 已修改密码 <<<\n");
    save_users();
    return 0;
}
void init_commands() {
    cmd_map["join"]   = cmd_join;
    cmd_map["kick"]   = cmd_kick;
    cmd_map["list"]   = cmd_list;
    cmd_map["create"] = cmd_create;
    cmd_map["leave"]  = cmd_leave;
    cmd_map["prv"]    = cmd_prv;
    cmd_map["psw"]    = cmd_psw;
    cmd_map["lock"]   =cmd_lock;
    cmd_map["topic"]  =cmd_topic;
    cmd_map["info"]   =cmd_info;
    cmd_map["setadmin"]   =cmd_setadmin;
    cmd_map["else"]   =cmd_else;
    cmd_map["unsetadmin"]   =cmd_unsetadmin;
    cmd_map["exit"]   = cmd_exit;
    cmd_map["help"]   = cmd_else; // help 显示命令列表
    cmd_map["cgpsw"] = cmd_cgpsw; // 修改密码 
    cmd_map["ping"]  = [](int idx, const json& args) { return 0; }; // ping 不做任何处理
}

int handle_packet(int fd, const json& j) {
    // 查找连接
    auto it = connections.find(fd);
    if (it == connections.end()) return -1;
    Connection &conn = it->second;

    std::string type = j.value("type", "");

    // 1. 未认证分支 
    if (conn.uid == -1) {
        if (type == "auth") {
            // 认证
            std::string username = j.value("username", "");
            std::string password = j.value("password", "");

            if (!is_valid_username(username) || !is_valid_password(password)) {
                send(fd, "ERR 格式不合法\n", 20, 0);
                return -1;
            }

            auto name_it = name_to_uid.find(username);
            if (name_it == name_to_uid.end()) {
                printf("在准备认证新用户的uid是%d\n", next_uid);
                //新用户自身数据，未来升级为数据库
                Client new_client;
                new_client.name = username;
                new_client.password = password;
                new_client.uid = next_uid;
                new_client.current_room_id = defaultRoomId;
                conn.uid = next_uid;

                //用于查找，未来升级为redis数据库
                clients[next_uid] = new_client;
                //网络层映射表
                name_to_uid[username] = next_uid;
                usernames.insert(username);
                uid_to_fd[next_uid] = fd;
                fd_to_uid[fd] = next_uid;
                next_uid++;
                conn.phase = PHASE_ACTIVE;
                conn.last_ping = time(NULL);
                conn.fd = fd;
                std::string welcome = ">>> 欢迎 " + username + " 加入聊天室 <<<\n";
                send(fd, welcome.c_str(), welcome.size(), 0);
                printf("新用户 %s (UID=%d) 登录成功\n", username.c_str(), next_uid - 1);
                rooms[defaultRoomId].members_uid.insert(next_uid - 1);
                std::string join_msg = ">>> " + username + " 加入了房间 <<<\n";
                printf("用户的id是%d\n", new_client.uid);
                printf("用户的现在房间是%d\n", new_client.current_room_id);
                broadcast_to_room(defaultRoomId, join_msg, next_uid - 1);
                save_users();
                return 0;
            }
            
            int uid = name_it==name_to_uid.end()?next_uid:name_it->second;
            auto client_it = clients.find(uid);
            if (client_it->second.password != password) {
                send(fd, "ERR 密码错误\n", 20, 0);
                return -1;
            }

            // 认证成功 
            // 顶号处理：如果该 uid 已有连接，关闭旧的
            auto old_fd_it = uid_to_fd.find(uid);
            if (old_fd_it != uid_to_fd.end() && old_fd_it->second != fd) {
                remove_client(uid);   // 业务层 API，清理旧连接
                // 注意：remove_client 会删除 connections 中的旧 fd，
                // 但当前新 fd 的 connection 还在，不受影响。
            }
            // 更新映射表
            uid_to_fd[uid] = fd;
            fd_to_uid[fd] = uid;

            // 更新连接状态
            conn.uid = uid;
            conn.phase = PHASE_ACTIVE;
            conn.last_ping = time(NULL);

            // 恢复房间（如果之前有）
            Client &user = clients[uid];
            int room_id = user.current_room_id;
            if (rooms.find(room_id) == rooms.end()) {
                room_id = defaultRoomId;
                user.current_room_id = defaultRoomId;
            }
            rooms[room_id].members_uid.insert(uid);

            // 广播上线
            std::string join_msg = ">>> " + user.name + " 回到了房间 <<<\n";
            broadcast_to_room(room_id, join_msg, uid);

            // 回复欢迎
            std::string welcome = "欢迎回到 " + rooms[room_id].name + "\n";
            send(fd, welcome.c_str(), welcome.size(), 0);

            printf("用户 %s (UID=%d) 登录成功\n", user.name.c_str(), uid);
            return 0;
        } else {
            send(fd, "ERR 请先登录\n", 20, 0);
            return -1;
        }
    }

    // 2. 已认证分支           
    // 处理聊天 
    if (type == "chat") {
        std::string msg = j.value("message", "");
        // 直接广播，不再特殊处理 exit（现在由 /exit 命令处理）
        std::string out = "[" + clients[conn.uid].name + "]: " + msg + "\n";
        broadcast_to_room(clients[conn.uid].current_room_id, out, conn.uid);
        return 0;
    }

    //  处理命令（包括 /exit）
    json args = j.value("args", json::object());
    int ret = handle_cmd(conn.uid, type, args);
    // 如果命令返回 -1（如 exit 命令），上层会调用 cleanup_connection
    return ret;
}