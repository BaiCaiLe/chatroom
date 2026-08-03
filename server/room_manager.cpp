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
    if(newRoomId==-1) std::cout<<"创建失败"<<'\n';
    else std::cout<<"创建成功"<<'\n';
    return newRoomId;
}

//加入房间应该分为离开原房间和加入新房间两个步骤
JoinRoomResult join_room(int client_idx, const std::string& room_name,const std::string&password) {
    auto it = roomNameToId.find(room_name);
    if (it == roomNameToId.end()) return JoinRoomResult::ROOM_NOT_FOUND;//房间不存在（没找到）
    if(rooms[it->second].locked) return JoinRoomResult::ROOM_LOCKED;//房间已锁定（管理员禁止进入）
    //密码错误
    if (!rooms[it->second].password.empty()&&rooms[it->second].password != password) {
        return JoinRoomResult::WRONG_PASSWORD;   // 密码错误
    }
    //若以上情况均未出现，则加入成功了，执行步骤为：先离开，再加入

    //离开原房间，函数内自动清除原房间关联
    leave_room(client_idx);
    //加入新房间
    int new_room_id = it->second;
    uid_to_connections[client_idx].current_room_id = new_room_id;
    rooms[new_room_id].online_members_uid.insert(client_idx);
    DatabaseHandler::getInstance().updateUserRoom(client_idx,new_room_id);
    DatabaseHandler::getInstance().addFixedMember(new_room_id, client_idx);
    std::cout<<"客户端的uid是"<<client_idx<<",他的fd对connection的房间是"<<fd_to_connections[uid_to_fd[client_idx]].current_room_id<<",uid对connection的房间是"<<uid_to_connections[client_idx].current_room_id<<'\n';
    std::cout<<"房间的id是"<<new_room_id<<",房间的名字是"<<rooms[new_room_id].name<<",房间的主题是"<<rooms[new_room_id].topic<<",房间的锁定状态是"<<rooms[new_room_id].locked<<",房间的密码是"<<rooms[new_room_id].password<<'\n';
    return JoinRoomResult::SUCCESS;
}
//离开房间需要做一些判断：房间无人，要清除；是房主要转交房主，且房间对应的主人也要变；是管理员要清除
//离开房间，函数内需要做的就是清除掉原房间关联
int leave_room(int client_idx) {
    int old_room = uid_to_connections[client_idx].current_room_id;
    RoomSession&room=rooms[old_room];
    std::string old_room_name = rooms[old_room].name;
    //Client&client=clients[client_idx];
    //是房主
    if(room.owner_uid == client_idx){
        if (room.members_uid.size() > 1) {
            // 不能选自己（因为还没从 members 移除）
            for (int member_uid: room.members_uid) {
                if (member_uid != client_idx) {
                    int new_owner_idx = member_uid;
                    if (new_owner_idx != -1) {
                        room.owner_uid = member_uid;
                        // 广播通知：新房主是 XXX
                        broadcast_to_room(client_idx, ">>> " + uid_to_name[new_owner_idx]+ " 成为新房主 <<<\n", -1);
                        break;
                    }
                }
            }
        }
    }
    // 从原房间移除
    rooms[old_room].members_uid.erase(client_idx);
    // 是管理员，删除
    if(room.admins_uid.find(client_idx) != room.admins_uid.end()){
        room.admins_uid.erase(client_idx);
    }
    // 若房间为空且不是大厅，删除房间
    if (rooms[old_room].members_uid.empty()&&old_room != defaultRoomId) {
        rooms.erase(old_room);
        roomNameToId.erase(old_room_name);
    }
    return old_room;
}

void leave_room_passive(int client_idx) {
    //被动离开，不会在大厅离开，所以不用做判断，即被踢出房间
    int is_leave_success = leave_room(client_idx);
    // 被踢回大厅，加入大厅
    uid_to_connections[client_idx].current_room_id = defaultRoomId;
    rooms[defaultRoomId].online_members_uid.insert(client_idx);
    DatabaseHandler::getInstance().updateUserRoom(client_idx,defaultRoomId);
    DatabaseHandler::getInstance().removeFixedMember(defaultRoomId, client_idx);
    std::string join_msg = ">>> " + uid_to_name[client_idx] + " 加入了大厅 <<<\n";
    broadcast_to_room(defaultRoomId, join_msg, client_idx);
    std::string leave_msg = ">>> " + uid_to_name[client_idx] + " 被踢出聊天室 <<<\n";
    broadcast_to_room(is_leave_success, leave_msg, -1);
}
void leave_room_initiative(int client_idx){
    //主动离开，在大厅离开的时候要做出禁止
    if(uid_to_connections[client_idx].current_room_id==defaultRoomId){
        std::string leave_msg = ">>> 大厅禁止离开 <<<\n";
        broadcast_to_room(client_idx, leave_msg, -1);
        return ;
    }
    // 主动离开房间，加入大厅
    int is_leave_success = leave_room(client_idx);
    uid_to_connections[client_idx].current_room_id = defaultRoomId;
    rooms[defaultRoomId].members_uid.insert(client_idx);
    std::string join_msg = ">>> " + uid_to_name[client_idx] + " 加入了大厅 <<<\n";
    broadcast_to_room(defaultRoomId, join_msg, client_idx);
    std::string leave_msg = ">>> " + uid_to_name[client_idx] + " 离开了聊天室 <<<\n";
    broadcast_to_room(is_leave_success, leave_msg, -1);
}
void broadcast_to_room(int room_id, const std::string& msg, int exclude_uid) {
    auto it = rooms.find(room_id);
    if (it == rooms.end()) return;
    for (int member_uid : it->second.members_uid) {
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
    for (int uid : it->second.members_uid) {
        result += uid_to_name[uid] + "\n";
        std::cout<<"uid是"<<uid<<','<<"uid_to_name[uid]是"<< uid_to_name[uid]<<'\n';
    }
    return result;
}

std::string get_all_rooms_list() {
    std::string result = ">>> 房间列表 <<<\n";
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
    printf("房间 %d 成员数量: %zu，查找 uid=%d\n", roomId, it->second.members_uid.size(), client_uid);
    bool found = it->second.members_uid.find(client_uid) != it->second.members_uid.end();
    printf("查找结果: %s\n", found ? "找到了" : "没找到");
    return found;
}


void save_rooms() {
    json j;
    j["next_room_id"] = nextRoomId;

    json rooms_array = json::array();
    for (const auto& [id, room] : rooms) {
        json room_json;
        room_json["id"] = room.id;
        room_json["name"] = room.name;
        room_json["members_uid"] = room.members_uid;   // set<int> 自动转 JSON 数组
        room_json["topic"] = room.topic;
        room_json["owner_uid"] = room.owner_uid;
        room_json["admins_uid"] = room.admins_uid;
        room_json["locked"] = room.locked;
        room_json["password"] = room.password;
        rooms_array.push_back(room_json);
    }
    j["rooms"] = rooms_array;

    std::ofstream file("rooms.json");
    if (file.is_open()) {
        file << j.dump(4);
        std::cout << "[系统] 房间数据已保存到 rooms.json" << std::endl;
    } else {
        std::cerr << "[错误] 无法写入 rooms.json" << std::endl;
    }
}

void load_rooms() {
    std::ifstream file("rooms.json");
    if (!file.is_open()) {
        std::cout << "[系统] 未找到房间数据文件，使用全新初始化" << std::endl;
        return;
    }

    try {
        json j;
        file >> j;

        nextRoomId = j.value("next_room_id", 1);
        rooms.clear();
        roomNameToId.clear();

        for (const auto& room_json : j["rooms"]) {
            Room room;
            room.id = room_json["id"];
            room.name = room_json["name"];
            room.members_uid = room_json.value("members_uid", std::set<int>{});
            room.topic = room_json.value("topic", "");
            room.owner_uid = room_json["owner_uid"];
            room.admins_uid = room_json.value("admins_uid", std::set<int>{});
            room.locked = room_json.value("locked", false);
            room.password = room_json.value("password", "");

            rooms[room.id] = room;
            roomNameToId[room.name] = room.id;

            if (room.id >= nextRoomId) {
                nextRoomId = room.id + 1;
            }
        }

        std::cout << "[系统] 成功加载 " << rooms.size() << " 个房间" << std::endl;

    } catch (const std::exception& e) {
        std::cerr << "[错误] 加载房间数据失败: " << e.what() << std::endl;
        rooms.clear();
        roomNameToId.clear();
        nextRoomId = 1;
    }
}
