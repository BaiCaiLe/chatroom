#include "command_handler.h"
#include "globals.h"
#include "client_manager.h"
#include "room_manager.h"
#include <cstdio>
#include <string>
extern std::unordered_map<int,Client> clients;
static std::unordered_map<std::string,CommandHandler> cmd_map;
void handle_cmd(int idx, const std::string& type,const json&args) {
    auto it = cmd_map.find(type);
    auto it_fd=uid_to_fd.find(idx);
    if (it != cmd_map.end()) {
        it->second(idx, args);  // 调用对应的处理函数
    } else {
        if(it_fd!=uid_to_fd.end()) send_to_client(it_fd->second, "未知命令: " + type+ "\n");
    }
}


static void cmd_join(int idx,const json&args){
    //参数不对，直接拦截
    auto it_fd = uid_to_fd.find(idx);
    if(it_fd==uid_to_fd.end()) return;
    int fd=it_fd->second;
    if (!args.contains("room")) {
        send_to_client(fd, "ERR 请输入房间名称\n");
        return;
    }
    //提取参数
    std::string room_name = args["room"];
    std::string pwd=args.value("pwd","");
    //判断是否重复，不得加入重复加入房间
    if(clients[idx].current_room_id==roomNameToId[room_name]){
        std::string msg="不能重复加入房间或房间不存在\n";
        send_to_client(fd,msg);
        return;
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
    return;
}
static void cmd_kick(int idx,const json&args){
    auto it_fd = uid_to_fd.find(idx);
    if(it_fd==uid_to_fd.end()) return;
    int fd=it_fd->second;
        printf("kick\n");
        if (!args.contains("user") || args["user"].get<std::string>().empty()) {
            send_to_client(fd, "[错误] 请指定要踢出的用户\n");
            return;
        }   
        std::string target = args["user"];
        //不能踢自己
        if(target==clients[idx].name){
            send_to_client(fd,"ERR 不能踢自己\n");
            return;
        }
        //被踢除去的人的uid
        int target_uid=get_uid_by_username(target);
        if(target_uid==-1){
            //目标用户不存在
            send_to_client(fd,"ERR 房间内无此用户\n");
            return;
        }
        printf("要被踢出去的客户端fd = %d\n",target_uid);
        //根据客户端的fd判断是否在房间
        if(!is_room_member(clients[idx].current_room_id,target_uid)){
            send_to_client(fd,"ERR 房间内无此用户\n");
            return;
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
        }
        else{
            send_to_client(fd,"ERR 状态错误，无法踢人\n");
        }
}
static void cmd_list(int idx,const json&args){
    auto it_fd = uid_to_fd.find(idx);
    if(it_fd==uid_to_fd.end()) return;
    int fd=it_fd->second;
    if (clients[idx].current_room_id == defaultRoomId) {
            std::string list_msg = get_all_rooms_list();
            send_to_client(fd, list_msg);
    } else {
        std::string list_msg = get_room_member_list(clients[idx].current_room_id);
        send_to_client(fd, list_msg);
    }
    return;
}
static void cmd_create(int idx,const json&args){
    auto it_fd = uid_to_fd.find(idx);
    if(it_fd==uid_to_fd.end()) return;
    int fd=it_fd->second;
    if(clients[idx].current_room_id==defaultRoomId) rooms[defaultRoomId].members_uid.erase(clients[idx].uid);
        if (!args.contains("room")) {
            send_to_client(fd, "ERR 请输入房间名称\n");
            return;
        }
        std::string room_name = args["room"];
        int new_id = create_room(room_name, clients[idx].uid);
        if (new_id == -1) {
            send_to_client(fd, "ERR 房间已存在\n");
            return;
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
        return;
}
static void cmd_leave(int idx,const json&args){
    auto it_fd = uid_to_fd.find(idx);
    if(it_fd==uid_to_fd.end()) return;
    int fd=it_fd->second;
    if (clients[idx].current_room_id == defaultRoomId) {
            send_to_client(fd, "ERR 大厅无法离开\n");
            return;
        }
        leave_room_initiative(idx);
        send_to_client(fd, ">>> 已离开房间，回到大厅 <<<\n");
        return;
}
static void cmd_prv(int idx,const json&args){
    auto it_fd = uid_to_fd.find(idx);
    if(it_fd==uid_to_fd.end()) return;
    int fd=it_fd->second;
    if(!args.contains("to")||!args.contains("text")){
            send_to_client(fd,"ERR 参数错误\n");
            return;
        }
        std::string toUser=args["to"];
        std::string msg=args["text"];
        if(toUser==clients[idx].name){
            send_to_client(fd,"ERR 不能私聊自己\n");
            return;
        }
        std::string prv_msg = ">>> " + clients[idx].name + " 私聊 " + toUser + " <<<\n" + msg + "\n";
        //发送给目标用户
        int send_uid=get_uid_by_username(toUser);
        auto it=uid_to_fd.find(send_uid);
        if(it==uid_to_fd.end()) {
            send_to_client(fd,"ERR 用户不存在\n");
            return;
        }
        //发送给私聊对象
        send_to_client(it->second,prv_msg);
        //发送给发起人
        send_to_client(fd,prv_msg);
        return;
}
static void cmd_psw(int idx,const json&args){
    //确实是房主
    auto it_fd = uid_to_fd.find(idx);
    if(it_fd==uid_to_fd.end()) return;
    int fd=it_fd->second;
    if(is_room_owner(clients[idx].current_room_id,clients[idx].uid)){
        rooms[clients[idx].current_room_id].password=args["password"];
        send_to_client(fd,">>> 已设置房间密码 <<<\n");
    }
    else{
       send_to_client(fd,"ERR 状态错误，无法设置密码\n");
    }
}
static void cmd_lock(int idx,const json&args){
    auto it_fd = uid_to_fd.find(idx);
    if(it_fd==uid_to_fd.end()) return;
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
}
static void cmd_topic(int idx,const json&args){
    auto it_fd = uid_to_fd.find(idx);
    if(it_fd==uid_to_fd.end()) return;
    int fd=it_fd->second;
    if((is_room_owner(clients[idx].current_room_id,clients[idx].uid)||is_room_admin(clients[idx].current_room_id,clients[idx].uid))&&args.contains("topic")){
            rooms[clients[idx].current_room_id].topic=args["topic"];
            send_to_client(fd,">>> 已设置房间主题 <<<\n");
        }
        else{
            send_to_client(fd,"ERR 状态错误，无法设置主题\n");
        }
}
static void cmd_info(int idx,const json&args){
    auto it_fd = uid_to_fd.find(idx);
    if(it_fd==uid_to_fd.end()) return;
    int fd=it_fd->second;
    std::string roomnametopic=rooms[clients[idx].current_room_id].name+" "+rooms[clients[idx].current_room_id].topic;
    std::string info_msg=">>> 房间名: "+roomnametopic+"\n";
    std::string locked=rooms[clients[idx].current_room_id].locked?"已锁定":"未锁定";
    info_msg+=">>> 是否锁定: "+locked+"\n";
    info_msg+=">>> 房间密码: "+rooms[clients[idx].current_room_id].password+"\n";
    send_to_client(fd,info_msg);
}
static void cmd_setadmin(int idx,const json&args){
    auto it_fd = uid_to_fd.find(idx);
    if(it_fd==uid_to_fd.end()) return;
    int fd=it_fd->second;
    if(is_room_owner(clients[idx].current_room_id,clients[idx].uid)&&args.contains("user")){
        rooms[clients[idx].current_room_id].admins_uid.insert(clients[get_uid_by_username(args["user"])].uid);
        send_to_client(fd,">>> 已设置管理员 <<<\n");
    }
    else{
        send_to_client(fd,"ERR 状态错误，无法设置管理员\n");
    }
}
static void cmd_unsetadmin(int idx,const json&args){
    auto it_fd = uid_to_fd.find(idx);
    if(it_fd==uid_to_fd.end()) return;
    int fd=it_fd->second;
    if(is_room_owner(clients[idx].current_room_id,clients[idx].uid)&&args.contains("user")){
        rooms[clients[idx].current_room_id].admins_uid.erase(clients[get_uid_by_username(args["user"])].uid);
        send_to_client(fd,">>> 已取消管理员 <<<\n");
    }
    else{
        send_to_client(fd,"ERR 状态错误，无法取消管理员\n");
    }
}
static void cmd_else(int idx,const json&args){
    int fd=uid_to_fd[idx];
        send_to_client(fd, "未知命令，可用命令：/list, /join, /create, /leave,/prv,/psw,/lock,/topic,/info,/setadmin,/unsetadmin\n");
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
}