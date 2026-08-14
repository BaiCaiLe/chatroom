#include "room_manager.h"
#include "globals.h"
#include "client_manager.h"
#include <cstdio>
#include <fstream>
#include "json.hpp"
#include <iostream>
#include "database_manager.h"
using json = nlohmann::json;
void init_default_room() {
    RoomSession defaultRoom;
    defaultRoom.id = defaultRoomId;
    defaultRoom.name = "大厅";
    defaultRoom.owner_uid= -1;
    defaultRoom.topic = "欢迎来到聊天室大厅！";
    rooms[defaultRoomId] = defaultRoom;
}

int create_room(const std::string& name, int owner_uid) {
    int newRoomId = DatabaseHandler::getInstance().createRoom(name, owner_uid);
    roomNameToId[name] = newRoomId;
    rooms[newRoomId].name = name;
    rooms[newRoomId].owner_uid = owner_uid;
    rooms[newRoomId].online_members_uid.insert(owner_uid);
    if(newRoomId==-1) std::cout<<"创建失败"<<'\n';
    else std::cout<<"创建成功"<<'\n';
    return newRoomId;
}

//加入房间改成原子操作
JoinRoomResult join_room(int client_idx, const std::string& room_name,const std::string&password) {
    auto it = roomNameToId.find(room_name);
    if (it == roomNameToId.end()) return JoinRoomResult::ROOM_NOT_FOUND;//房间不存在（没找到）
    if(rooms[it->second].locked) return JoinRoomResult::ROOM_LOCKED;//房间已锁定（管理员禁止进入）
    //密码错误
    if (!rooms[it->second].password.empty()&&rooms[it->second].password != password) {
        return JoinRoomResult::WRONG_PASSWORD;   // 密码错误
    }
    if(is_room_owner(it->second,client_idx)) {
        return JoinRoomResult::OWNER_CANNOT_LEAVE;
    }
    //若以上情况均未出现，则加入成功了在数据库内执行加入
    //加入新房间
    int new_room_id = it->second;
    int old_room_id = uid_to_connections[client_idx]->current_room_id;
    rooms[old_room_id].online_members_uid.erase(client_idx);
    uid_to_connections[client_idx]->current_room_id = new_room_id;
    rooms[new_room_id].online_members_uid.insert(client_idx);
    bool is_success=DatabaseHandler::getInstance().moveUserToRoom(client_idx,old_room_id,new_room_id);
    if(!is_success) {
        std::cout<<"迁移失败\n";
        return JoinRoomResult::FAILED_TO_MOVE;
    }
    std::cout<<"客户端的uid是"<<client_idx<<",他的fd对connection的房间是"<<fd_to_connections[uid_to_fd[client_idx]].current_room_id<<",uid对connection的房间是"<<uid_to_connections[client_idx]->current_room_id<<'\n';
    std::cout<<"房间的id是"<<new_room_id<<",房间的名字是"<<rooms[new_room_id].name<<",房间的主题是"<<rooms[new_room_id].topic<<",房间的锁定状态是"<<rooms[new_room_id].locked<<",房间的密码是"<<rooms[new_room_id].password<<'\n';
    return JoinRoomResult::SUCCESS;
}
//现在直接通过数据库和原子操作实现离开房间功能。规定房主禁止离开房间。

void leave_room_passive(int client_idx) {
    //被动离开,被踢出房间
    int old_room_id = DatabaseHandler::getInstance().getUserCurrentRoom(client_idx);
    if(old_room_id==-1){
        std::cout<<"数据库里没有这个用户的房间信息"<<'\n';
        return ;
    }
    std::cout<<uid_to_name[client_idx]<<"被踢出房间"<<'\n';
    bool is_leave_success = DatabaseHandler::getInstance().moveUserToRoom(client_idx,old_room_id,defaultRoomId);
    // 被踢回大厅，加入大厅
    if(!is_leave_success) {
        std::cout << "迁移失败\n";
        return;
    }
    rooms[old_room_id].online_members_uid.erase(client_idx);
    if(is_room_admin(old_room_id,client_idx)){
        rooms[old_room_id].admins_uid.erase(client_idx);
    }
    auto it = uid_to_connections.find(client_idx);
    if (it == uid_to_connections.end()) {
        return;//若不在线，没有在线状态，不更新在线状态
    }
    uid_to_connections[client_idx]->current_room_id = defaultRoomId;
    rooms[defaultRoomId].online_members_uid.insert(client_idx);
    std::string join_msg = ">>> " + uid_to_name[client_idx] + " 加入了大厅 <<<\n";
    broadcast_to_room(defaultRoomId, join_msg, client_idx);
    std::string leave_msg = ">>> " + uid_to_name[client_idx] + " 被踢出聊天室 <<<\n";
    broadcast_to_room(is_leave_success, leave_msg, -1);
}
void leave_room_initiative(int client_idx){
    //主动离开，在大厅离开的时候要做出禁止
    std::cout<<uid_to_name[client_idx]<<"想主动离开"<<'\n';
    if(uid_to_connections[client_idx]->current_room_id==defaultRoomId){
        std::string leave_msg = ">>> 大厅禁止离开 <<<\n";
        send_to_client(client_idx, leave_msg);
        return ;
    }
    //房主禁止离开房间，需要转移房主。否则，应该是解散命令
    int member_count = DatabaseHandler::getInstance().countRoomMembers(uid_to_connections[client_idx]->current_room_id);
    std::cout<<"房间人数是"<<member_count;
    if(member_count<=0){
        std::cout<<"房间人数小于等于0，可能是数据库错误"<<'\n';
        return ;
    }
    if(is_room_owner(uid_to_connections[client_idx]->current_room_id,client_idx)&&member_count>1){
        std::string leave_msg = ">>> 房主禁止离开房间，请使用命令转移房主,或者选择解散房间 <<<\n";
        send_to_client(uid_to_fd[client_idx], leave_msg);
        return ;
    }

    // 主动离开房间，加入大厅
    int old_room_id = uid_to_connections[client_idx]->current_room_id;
    bool is_leave_success = DatabaseHandler::getInstance().moveUserToRoom(client_idx,uid_to_connections[client_idx]->current_room_id,defaultRoomId);
    uid_to_connections[client_idx]->current_room_id = defaultRoomId;
    rooms[old_room_id].online_members_uid.erase(client_idx);
    if(is_room_admin(old_room_id,client_idx)){
        rooms[old_room_id].admins_uid.erase(client_idx);
    }
    rooms[defaultRoomId].online_members_uid.insert(client_idx);
    std::string join_msg = ">>> " + uid_to_name[client_idx] + " 加入了大厅 <<<\n";
    broadcast_to_room(defaultRoomId, join_msg, client_idx);
    std::string leave_msg = ">>> " + uid_to_name[client_idx] + " 离开了聊天室 <<<\n";
    broadcast_to_room(is_leave_success, leave_msg, -1);
}
void broadcast_to_room(int room_id, const std::string& msg, int exclude_uid) {
    auto it = rooms.find(room_id);
    if (it == rooms.end()) return;
    //显式只广播在线成员
    for (int member_uid : it->second.online_members_uid) {
        if (member_uid != exclude_uid) {
            auto it_fd = uid_to_fd.find(member_uid);
            if (it_fd == uid_to_fd.end()) continue;
            send(it_fd->second, msg.c_str(), msg.size(), 0);
        }
    }
}

std::string get_room_member_list(int room_id) {
    auto it = rooms.find(room_id);
    if (it == rooms.end()) return "房间不存在\n";
    std::string result = ">>> 成员列表 <<<\n";
    result+="在线成员\n";
    for (int uid : it->second.online_members_uid) {
        result += uid_to_name[uid] + "\n";
        std::cout<<"uid是"<<uid<<','<<"uid_to_name[uid]是"<< uid_to_name[uid]<<'\n';
    }
    std::vector<std::string> all_members;
    result+="全体成员\n";
    DatabaseHandler::getInstance().getRoomAllMemberNames(room_id,all_members);
    for(const auto&name:all_members){
        result+=name+'\n';
    }
    result+="房主是"+uid_to_name[it->second.owner_uid]+'\n';
    return result;
}

std::string get_all_rooms_list() {
    std::string result = ">>> 房间列表 <<<\n";
    result+="活跃房间\n";
    for (const auto& pair : rooms) {
        result += pair.second.name + "\n";
    }
    return result;
}

bool is_room_owner(int room_id,int client_uid){
    auto it = rooms.find(room_id);
    if (it == rooms.end()) {
        return false; // 房间不存在，肯定不是房主
    }
    return it->second.owner_uid == client_uid;
}
//判断是不是管理员
bool is_room_admin(int roomId,int uid){
    auto it = rooms.find(roomId);
    if (it == rooms.end()) {
        return false; // 房间不存在，肯定不是管理员
    }
    return it->second.admins_uid.find(uid) != it->second.admins_uid.end();
}

bool is_room_member(int roomId, int client_uid) {
    auto it = rooms.find(roomId);
    if (it == rooms.end()) {
        printf("房间不存在\n");
        return false;
    }
    printf("房间 %d 成员数量: %zu，查找 uid=%d\n", roomId, it->second.online_members_uid.size(), client_uid);
    bool found = it->second.online_members_uid.find(client_uid) != it->second.online_members_uid.end();
    printf("查找结果: %s\n", found ? "找到了" : "没找到");
    std::set<int> all_members;
    DatabaseHandler::getInstance().loadRoomFixedMembers(it->first, all_members);
    if (all_members.find(client_uid) != all_members.end()) {
        found = true;
        printf("在固定成员中找到了 uid=%d\n", client_uid);
    }
    return found;
}


void save_rooms() {
   DatabaseHandler::getInstance().syncAllRoomsToDB(rooms);
}