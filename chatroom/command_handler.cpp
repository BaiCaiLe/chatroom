#include "command_handler.h"
#include "globals.h"
#include "client_manager.h"
#include "room_manager.h"
#include <cstdio>
#include <string>
extern Client clients[MAX_CLIENTS];

void handle_cmd_list(){

}
void handle_cmd(int idx, const std::string& type,const json&args) {
    std::string command = type;

    // /list
    if (type=="list") {
        if (clients[idx].current_room_id == defaultRoomId) {
            std::string list_msg = get_all_rooms_list();
            send_to_client(clients[idx].fd, list_msg);
        } else {
            std::string list_msg = get_room_member_list(clients[idx].current_room_id);
            send_to_client(clients[idx].fd, list_msg);
        }
        return;
    }

    // /join <room_name>
    else if (type=="join") {
        if (!args.contains("room")) {
            send_to_client(clients[idx].fd, "ERR 请输入房间名称\n");
            return;
        }
        std::string room_name = args["room"];
        std::string pwd=args.value("pwd","");
        if (join_room(idx, room_name,pwd)) {
            std::string ok_msg = ">>> 已加入房间 " + room_name + " <<<\n";
            send_to_client(clients[idx].fd, ok_msg);
            std::string join_broadcast = ">>> " + clients[idx].name + " 加入了房间 <<<\n";
            broadcast_to_room(clients[idx].current_room_id, join_broadcast, clients[idx].fd);
        } else {
            send_to_client(clients[idx].fd, "房间不存在或密码错误，请在加入的房间后，添加输入密码\n");
        }
        return;
    }

    // /create <room_name>
    else if (type=="create") {
        if (!args.contains("room")) {
            send_to_client(clients[idx].fd, "ERR 请输入房间名称\n");
            return;
        }
        std::string room_name = args["room"];
        int new_id = create_room(room_name, clients[idx].fd);
        if (new_id == -1) {
            send_to_client(clients[idx].fd, "ERR 房间已存在\n");
            return;
        }
        // 离开当前房间（若有）
        if (clients[idx].current_room_id != -1) {
            int old_room = clients[idx].current_room_id;
            rooms[old_room].members.erase(clients[idx].fd);
        // 如果旧房间为空且不是大厅，删除它
            if (rooms[old_room].members.empty() && old_room != defaultRoomId) {
            roomNameToId.erase(rooms[old_room].name);
            rooms.erase(old_room);
            }
        }
        clients[idx].current_room_id = new_id;
        rooms[new_id].members.insert(clients[idx].fd);
        clients[idx].own_room= room_name;
        std::string ok_msg = ">>> 已创建房间 " + room_name + " <<<\n";
        send_to_client(clients[idx].fd, ok_msg);
        std::string create_broadcast = ">>> " + clients[idx].name + " 创建了房间 <<<\n";
        broadcast_to_room(new_id, create_broadcast, clients[idx].fd);
        return;
    }

    // /leave
    else if (type=="leave") {
        if (clients[idx].current_room_id == defaultRoomId) {
            send_to_client(clients[idx].fd, "ERR 大厅无法离开\n");
            return;
        }
        leave_room(idx);
        send_to_client(clients[idx].fd, ">>> 已离开房间，回到大厅 <<<\n");
        return;
    }

    else if(type=="prv"){
        if(!args.contains("to")||!args.contains("text")){
            send_to_client(clients[idx].fd,"ERR 参数错误\n");
            return;
        }
        std::string toUser=args["to"];
        std::string msg=args["text"];
        if(toUser==clients[idx].name){
            send_to_client(clients[idx].fd,"ERR 不能私聊自己\n");
            return;
        }
        std::string prv_msg = ">>> " + clients[idx].name + " 私聊 " + toUser + " <<<\n" + msg + "\n";
        //发送给目标用户
        int send_fd=get_fd_by_username(toUser);
        if(send_fd!=-1){
            send_to_client(send_fd,prv_msg);
            send_to_client(clients[idx].fd,prv_msg);
        }
        else{
            send_to_client(clients[idx].fd,"ERR 用户不存在\n");
        }
        return;
    }
    else if(type=="psw"){
        //确实是房主
        if(clients[idx].state==CONNECTED&&clients[idx].current_room_id!=defaultRoomId&&
        !clients[idx].own_room.empty()){
            rooms[clients[idx].current_room_id].password=args["password"];
            send_to_client(clients[idx].fd,">>> 已设置房间密码 <<<\n");
        }
        else{
            send_to_client(clients[idx].fd,"ERR 状态错误，无法设置密码\n");
        }
    }
    // 未知命令
    else {
        send_to_client(clients[idx].fd, "未知命令，可用命令：/list, /join, /create, /leave\n");
    }
}