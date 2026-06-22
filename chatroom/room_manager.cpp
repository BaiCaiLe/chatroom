#include "room_manager.h"
#include "globals.h"
#include "client_manager.h"
#include <cstdio>

void init_default_room() {
    Room defaultRoom;
    defaultRoom.id = defaultRoomId;
    defaultRoom.name = "大厅";
    defaultRoom.owner_fd = -1;
    defaultRoom.topic = "欢迎来到聊天室大厅！";
    rooms[defaultRoomId] = defaultRoom;
}

int create_room(const std::string& name, int owner_fd) {
    if (roomNameToId.find(name) != roomNameToId.end()) return -1;
    Room newRoom;
    newRoom.id = nextRoomId++;
    newRoom.name = name;
    newRoom.owner_fd = owner_fd;
    rooms[newRoom.id] = newRoom;
    roomNameToId[name] = newRoom.id;
    return newRoom.id;
}


bool join_room(int client_idx, const std::string& room_name,const std::string&password) {
    auto it = roomNameToId.find(room_name);
    if (it == roomNameToId.end()) return false;
    int old_room = clients[client_idx].current_room_id;
    if (old_room != -1) {
        rooms[old_room].members.erase(clients[client_idx].fd);
    }
    if (!rooms[it->second].password.empty()&&rooms[it->second].password != password) {
        return false;   // 密码错误
    }
    int new_room_id = it->second;
    clients[client_idx].current_room_id = new_room_id;
    rooms[new_room_id].members.insert(clients[client_idx].fd);
    return true;
}

void leave_room(int client_idx) {
    int old_room = clients[client_idx].current_room_id;
    if (old_room == defaultRoomId) return; // 大厅不可离开
    Room&room=rooms[old_room];
    std::string old_room_name = rooms[old_room].name;
    if(room.owner_fd == clients[client_idx].fd){
        if (room.members.size() > 1) {
            // 不能选自己（因为还没从 members 移除）
            for (int member_fd : room.members) {
                if (member_fd != clients[client_idx].fd) {
                    int new_owner_idx = find_client_by_fd(member_fd);
                    if (new_owner_idx != -1) {
                        room.owner_fd = member_fd;
                        room.owner = clients[new_owner_idx].name;
                        // 广播通知：新房主是 XXX
                        broadcast_to_room(client_idx, ">>> " + clients[new_owner_idx].name + " 成为新房主 <<<\n", -1);
                        break;
                    }
                }
            }
        }
    }
    // 从原房间移除
    rooms[old_room].members.erase(clients[client_idx].fd);
    std::string leave_msg = ">>> " + clients[client_idx].name + " 离开了房间 <<<\n";
    broadcast_to_room(old_room, leave_msg, clients[client_idx].fd);

    // 若房间为空且不是大厅，删除房间
    if (rooms[old_room].members.empty()) {
        rooms.erase(old_room);
        roomNameToId.erase(old_room_name);
    }

    // 加入大厅
    clients[client_idx].current_room_id = defaultRoomId;
    rooms[defaultRoomId].members.insert(clients[client_idx].fd);
    std::string join_msg = ">>> " + clients[client_idx].name + " 加入了大厅 <<<\n";
    broadcast_to_room(defaultRoomId, join_msg, clients[client_idx].fd);
}

void broadcast_to_room(int room_id, const std::string& msg, int exclude_fd) {
    auto it = rooms.find(room_id);
    if (it == rooms.end()) return;
    for (int member_fd : it->second.members) {
        if (member_fd != exclude_fd) {
            send(member_fd, msg.c_str(), msg.size(), 0);
        }
    }
}

std::string get_room_member_list(int room_id) {
    auto it = rooms.find(room_id);
    if (it == rooms.end()) return "房间不存在\n";
    std::string result = ">>> 成员列表 <<<\n";
    for (int fd : it->second.members) {
        result += get_client_name_by_fd(fd) + "\n";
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