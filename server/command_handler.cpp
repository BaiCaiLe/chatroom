#include "command_handler.h"
#include "globals.h"
#include "client_manager.h"
#include "room_manager.h"
#include "server.h"
#include "database_manager.h"
#include <cstdio>
#include <string>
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
    std::cout<<"现在的房间号是"<<uid_to_connections[idx]->current_room_id<<"要加入"<<roomNameToId[room_name]<<std::endl;
    //判断是否重复，不得加入重复加入房间
    if(uid_to_connections[idx]->current_room_id==roomNameToId[room_name]){
        std::string msg="不能重复加入房间\n";
        send_to_client(fd,msg);
        return 0;
    }
    //加入房间
    JoinRoomResult join_ret=join_room(idx, room_name,pwd);
    //join函数内部修改用户、房间状态信息
    //根据不同的情况，返回不同的提示
    if (join_ret==JoinRoomResult::SUCCESS) {
        std::string ok_msg = ">>> 已加入房间 " + room_name + " <<<\n";
        send_to_client(fd, ok_msg);
        std::string join_broadcast = ">>> " + uid_to_name[idx]+ " 加入了房间 <<<\n";
        broadcast_to_room(uid_to_connections[idx]->current_room_id, join_broadcast, uid_to_connections[idx]->uid);
    }else if(join_ret==JoinRoomResult::WRONG_PASSWORD){
        send_to_client(fd, "密码错误,请在房间后输入空格并输入密码\n");
    }else if(join_ret==JoinRoomResult::ROOM_LOCKED){
        send_to_client(fd, "房间已锁定，暂时无法加入\n");
    }else if(join_ret==JoinRoomResult::ROOM_NOT_FOUND){
        send_to_client(fd, "房间不存在\n");
    }else if(join_ret==JoinRoomResult::FAILED_TO_MOVE){
        send_to_client(fd, "数据库迁移失败，请稍后再试\n");
    }else if(join_ret==JoinRoomResult::OWNER_CANNOT_LEAVE){
        send_to_client(fd, "房主不能离开房间,请使用命令转移房主\n");
    }else if(join_ret==JoinRoomResult::ALREADY_IN_ROOM){
        send_to_client(fd, "已经在房间里\n");
    }else if(join_ret==JoinRoomResult::ROOM_FULL){
        send_to_client(fd, "房间已满，无法加入\n");
    }
    printf("客户端的uid是%d,他的fd对connection的房间是%d,uid对connection的房间是%d\n",idx,fd_to_connections[fd].current_room_id,uid_to_connections[idx]->current_room_id);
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
        std::cout<<"要踢的人是"<<target<<std::endl;
        std::cout<<"uid是"<<get_uid_by_username(target)<<std::endl;
        //不能踢自己
        if(target==uid_to_name[idx]){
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
        //根据客户端的uid判断是否在房间
        if(!is_room_member(uid_to_connections[idx]->current_room_id,target_uid)){
            send_to_client(fd,"ERR 房间内无此用户\n");
            return 0;
        }
        //终于可以踢人了
        //发起人是房主
        bool is_owner=is_room_owner(uid_to_connections[idx]->current_room_id,idx);
        //发起人是管理员
        bool is_admin=is_room_admin(uid_to_connections[idx]->current_room_id,idx);
        //目标人是普通用户
        bool is_target_common=!is_room_owner(uid_to_connections[idx]->current_room_id,target_uid)&&!is_room_admin(uid_to_connections[idx]->current_room_id,target_uid);
        //房主||(管理员&&踢掉普通用户)
        if(is_owner||(is_admin&&is_target_common)){
                leave_room_passive(target_uid);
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
    if (uid_to_connections[idx]->current_room_id == defaultRoomId) {
            std::string list_msg = get_all_rooms_list();
            send_to_client(fd, list_msg);
    } else {
        std::string list_msg = get_room_member_list(uid_to_connections[idx]->current_room_id);
        send_to_client(fd, list_msg);
    }
    return 0;
}
static int cmd_create(int idx,const json&args){
    auto it_fd = uid_to_fd.find(idx);
    if(it_fd==uid_to_fd.end()) return 0;
    int fd=it_fd->second;
    if(uid_to_connections[idx]->current_room_id != defaultRoomId) {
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
    //房间保存到内存
    rooms[new_id].name = room_name;
    rooms[new_id].owner_uid = idx;
    rooms[uid_to_connections[idx]->current_room_id].online_members_uid.erase(idx);
    //加入新的房间
    DatabaseHandler::getInstance().moveUserToRoom(idx, defaultRoomId, new_id);
    uid_to_connections[idx]->current_room_id = new_id;
    printf("名字是%s，uid是%d，现在的fd对connection的房间是%d,uid对的房间是%d\n",uid_to_name[idx].c_str(),idx,
        fd_to_connections[uid_to_fd[idx]].current_room_id,uid_to_connections[idx]->current_room_id);
    rooms[new_id].online_members_uid.insert(idx);
    std::string ok_msg = ">>> 已创建房间 " + room_name + " <<<\n";
    send_to_client(fd, ok_msg);
    std::string create_broadcast = ">>> " + uid_to_name[idx]+ " 创建了房间 <<<\n";
    //创建房间广播
    broadcast_to_room(defaultRoomId, create_broadcast, uid_to_connections[idx]->uid);
    
    rooms[new_id].owner_uid = uid_to_connections[idx]->uid;
    return 0;
}

static int cmd_leave(int idx,const json&args){
    auto it_fd = uid_to_fd.find(idx);
    if(it_fd==uid_to_fd.end()) return 0;
    int fd=it_fd->second;
    if (uid_to_connections[idx]->current_room_id == defaultRoomId) {
            send_to_client(fd, "ERR 大厅无法离开\n");
            return 0;
        }
        leave_room_initiative(idx);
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
        if(toUser==uid_to_name[idx]){
            send_to_client(fd,"ERR 不能私聊自己\n");
            return 0;
        }
        std::string prv_msg = ">>> " + uid_to_name[idx]+ " 私聊 " + toUser + " <<<\n" + msg + "\n";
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
    if(is_room_owner(uid_to_connections[idx]->current_room_id,idx)){
        rooms[uid_to_connections[idx]->current_room_id].password=args["password"];
        DatabaseHandler::getInstance().updateRoomPassword(uid_to_connections[idx]->current_room_id, args["password"]);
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
    if(is_room_owner(uid_to_connections[idx]->current_room_id,uid_to_connections[idx]->uid)&&args.contains("lock")){
        if(args["lock"]=="on"){
            rooms[uid_to_connections[idx]->current_room_id].locked=true;
            send_to_client(fd,">>> 已锁定房间 <<<\n");
            DatabaseHandler::getInstance().updateRoomLocked(uid_to_connections[idx]->current_room_id, true);
        }
        else if(args["lock"]=="off"){
            rooms[uid_to_connections[idx]->current_room_id].locked=false;
            send_to_client(fd,">>> 已解锁房间 <<<\n");
            DatabaseHandler::getInstance().updateRoomLocked(uid_to_connections[idx]->current_room_id, false);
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
    if((is_room_owner(uid_to_connections[idx]->current_room_id,uid_to_connections[idx]->uid)||is_room_admin(uid_to_connections[idx]->current_room_id,uid_to_connections[idx]->uid))&&args.contains("topic")){
        if(DatabaseHandler::getInstance().updateRoomTopic(uid_to_connections[idx]->current_room_id, args["topic"])){
            rooms[uid_to_connections[idx]->current_room_id].topic=args["topic"];

        }    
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
    std::string roomnametopic=rooms[uid_to_connections[idx]->current_room_id].name+" "+rooms[uid_to_connections[idx]->current_room_id].topic;
    std::string info_msg=">>> 房间名: "+roomnametopic+"\n";
    std::string locked=rooms[uid_to_connections[idx]->current_room_id].locked?"已锁定":"未锁定";
    info_msg+=">>> 是否锁定: "+locked+"\n";
    info_msg+=">>> 房间密码: "+rooms[uid_to_connections[idx]->current_room_id].password+"\n";
    send_to_client(fd,info_msg);
    return 0;
}
static int cmd_setadmin(int idx,const json&args){
    auto it_fd = uid_to_fd.find(idx);
    if(it_fd==uid_to_fd.end()) return 0;
    int fd=it_fd->second;
    if(is_room_owner(uid_to_connections[idx]->current_room_id,uid_to_connections[idx]->uid)&&args.contains("user")){
        rooms[uid_to_connections[idx]->current_room_id].admins_uid.insert(uid_to_connections[get_uid_by_username(args["user"])]->uid);
        send_to_client(fd,">>> 已设置管理员 <<<\n");
        DatabaseHandler::getInstance().addAdmin(uid_to_connections[idx]->current_room_id, get_uid_by_username(args["user"]));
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
    if(is_room_owner(uid_to_connections[idx]->current_room_id,uid_to_connections[idx]->uid)&&args.contains("user")){
        DatabaseHandler::getInstance().removeAdmin(uid_to_connections[idx]->current_room_id, get_uid_by_username(args["user"]));
        rooms[uid_to_connections[idx]->current_room_id].admins_uid.erase(uid_to_connections[get_uid_by_username(args["user"])]->uid);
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
    push_to_close_queue(fd); // 将 fd 放入关闭队列，等待主线程处理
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
    if(DatabaseHandler::getInstance().updateUserPassword(idx,new_password)){
        send_to_client(fd,">>> 已修改密码 <<<\n");

    }else {
        send_to_client(fd,"ERR 修改密码失败\n");
    }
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
    auto it = fd_to_connections.find(fd);
    if (it == fd_to_connections.end()) return -1;
    Connection &conn = it->second;

    std::string type = j.value("type", "");

    // 1. 未认证分支 
    if (conn.uid == -1) {
        if (type == "auth") {
            // 认证
            std::string username = j.value("username", "");
            std::string password = j.value("password", "");
            
            std::cout<<"进入认证分支，用户名："<<username<<'\n';
            if (!is_valid_username(username) || !is_valid_password(password)) {
                send(fd, "ERR 格式不合法\n", 20, 0);
                 push_to_close_queue(fd);; // 将 fd 放入关闭队列，等待主线程处理
                return -1;
            }
            //从数据库查找
            std::cout << "Before findUserByName" << std::endl;
            Client client = DatabaseHandler::getInstance().findUserByName(username);
            std::cout << "After findUserByName" << std::endl;
            
            std::cout<<client.name<<client.current_room_id<<client.password<<client.uid<<'\n';
            int uid = client.uid;
            if(uid==-1){//没有查找到，需要注册
                //注册成功了，数据库添加了这个人的信息
                bool isRegisterSuccess=DatabaseHandler::getInstance().registerUser(username, password,defaultRoomId);
                if(isRegisterSuccess){
                    uid = DatabaseHandler::getInstance().getUidByName(username);
                    name_to_uid[username] = uid;
                    uid_to_fd[uid] = fd;
                    fd_to_uid[fd] = uid;
                    conn.phase = PHASE_ACTIVE;
                    conn.last_ping = time(NULL);
                    conn.fd = fd;
                    conn.uid = uid;
                    uid_to_connections[uid]=&conn;
                    uid_to_connections[uid]->uid = uid;
                    uid_to_connections[uid]->current_room_id = defaultRoomId;
                    rooms[defaultRoomId].online_members_uid.insert(uid);
                    uid_to_name[uid] = username;
                    std::string welcome = ">>> 欢迎 " + username + " 加入聊天室 <<<\n";
                    send(fd, welcome.c_str(), welcome.size(), 0);
                    printf("新用户 %s (UID=%d) 登录成功\n", username.c_str(), next_uid - 1);
                    rooms[defaultRoomId].online_members_uid.insert(next_uid - 1);
                    std::string join_msg = ">>> " + username + " 加入了房间 <<<\n";
                    printf("用户的id是%d\n", uid);
                    printf("用户的现在房间是%d\n", client.current_room_id);
                    broadcast_to_room(defaultRoomId, join_msg, uid);
                    //注册后立即保存到数据库应该保存到数据库和加载到redis
                    DatabaseHandler::getInstance().updateUserRoom(uid,defaultRoomId);

                    return 0;
                }else{
                     push_to_close_queue(fd);; // 将 fd 放入关闭队列，等待主线程处理
                    send(fd, "ERR 注册失败\n", 20, 0);
                    return -1;
                }
            }
            //找到了，需要判断对不对
            if(client.password==password){
                //验证成功
                std::cout<<"进入登陆"<<'\n';
                auto old_fd_it = uid_to_fd.find(uid);
                if (old_fd_it != uid_to_fd.end() && old_fd_it->second != fd) {
                    int old_fd = old_fd_it->second;
                    cleanup_connection(old_fd);   // 替换为 cleanup_connection，它会从 epoll 删除并清理业务
                }
                // 更新映射表
                uid_to_fd[uid] = fd;
                fd_to_uid[fd] = uid;
                uid_to_name[uid] = client.name;
                std::cout<<"登陆的时候，uid对应的名字是"<<uid_to_name[uid]<<'\n';
                // 更新连接状态
                conn.uid = uid;
                conn.phase = PHASE_ACTIVE;
                conn.last_ping = time(NULL);
                // 恢复房间（如果之前有）
                int room_id = client.current_room_id;
                std::cout<<"恢复房间的时候，他的房间id是"<<room_id<<'\n';
                conn.current_room_id= room_id;
                uid_to_connections[uid]=&conn;
                uid_to_connections[uid]->uid=uid;
                uid_to_connections[uid]->current_room_id=room_id;
                name_to_uid[client.name] = uid;
                std::cout<<"登陆时候，房间的id是"<<conn.current_room_id<<'\n';
                //内存里没有这个房间，他是这个房间的第一个用户 
                if (rooms.find(room_id) == rooms.end()) {
                     // 内存没有：尝试从数据库加载（内置了存在性检查） 
                    RoomSession session;
                    session.id = room_id;
                    std::set<int> admins;
                    
                    // 关键一步：这里返回 false，就代表数据库里没有这个房间
                    if (!DatabaseHandler::getInstance().loadRoomForInit(room_id, 
                                session.name,   
                                session.topic,     // 新增的字段
                                session.owner_uid, 
                                session.locked, 
                                session.password, 
                                admins)) {
                        std::cerr << "用户 " << uid << " 所在的房间 " << room_id 
                                << " 在数据库中不存在！" << std::endl;
                        room_id = defaultRoomId;
                        uid_to_connections[uid]->current_room_id=room_id;
                        uid_to_connections[uid]->fd=fd;
                        uid_to_connections[uid]->uid=uid;
                        conn.current_room_id = room_id;
                        std::cout<<"登陆的时候，他的房间id是"+conn.current_room_id<<'\n';
                        rooms[defaultRoomId].online_members_uid.insert(uid);
                        // 回复欢迎
                        std::string welcome = "欢迎回到 " + rooms[room_id].name + "\n";
                        send(fd, welcome.c_str(), welcome.size(), 0);
                        return 0;
                    }
                    //找到了，数据库里面有，那就加载到内存里面
                    session.admins_uid = admins;
                    rooms[room_id] = session;
                    printf("房间id%d的名字是%s，主人uid是%d\n", room_id, session.name.c_str(), session.owner_uid);
                    roomNameToId[session.name] = room_id;  // 同步房间名到ID的映射
                    //数据库有这个房间，只是不在内存，需要加载到内存里面
                }
                //  加载成功，填充内存 
                std::cout << "房间 " << room_id << " 从数据库加载成功" << std::endl;
                        rooms[room_id].online_members_uid.insert(uid);
                // 广播上线
                std::string join_msg = ">>> " + client.name + " 回到了房间 <<<\n";
                broadcast_to_room(room_id, join_msg, uid);

                // 回复欢迎
                std::string welcome = "欢迎回到 " + rooms[room_id].name + "\n";
                send(fd, welcome.c_str(), welcome.size(), 0);

                printf("用户 %s (UID=%d) 登录成功\n", client.name.c_str(), uid);
                for (int uid : rooms[room_id].online_members_uid) {
                // 对每个 uid 做处理，例如发送消息、统计等
                    std::cout << "成员UID: " << uid << std::endl;
                }
                return 0;
                }else if(client.password!=password){
                     push_to_close_queue(fd);; // 将 fd 放入关闭队列，等待主线程处理
                    send(fd, "ERR 密码错误\n", 20, 0);
                    return -1;
                }
            else {
                send(fd, "ERR 请先登录\n", 20, 0);
                 push_to_close_queue(fd);; // 将 fd 放入关闭队列，等待主线程处理
                return -1;
            }
        }
    }

    // 2. 已认证分支           
    // 处理聊天 
    if (type == "chat") {
        std::string msg = j.value("message", "");
        // 直接广播，不再特殊处理 exit（现在由 /exit 命令处理）
        std::string out = "[" + uid_to_name[fd_to_uid[fd]]+ "]: " + msg + "\n";
        printf("收到聊天请求\n");
        send_to_client(fd,"服务端收到\n");
        int uid=fd_to_uid[fd];
        int roomId=uid_to_connections[uid]->current_room_id;
        std::cout<<"conn的房间id是"<<conn.current_room_id<<'\n';
        std::cout<<"roomId是"<<roomId<<'\n';
        broadcast_to_room(roomId, out,uid);
        return 0;
    }

    //  处理命令（包括 /exit）
    json args = j.value("args", json::object());
    int ret = handle_cmd(conn.uid, type, args);
    // 如果命令返回 -1（如 exit 命令），上层会调用 cleanup_connection
    return ret;
}
