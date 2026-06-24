#include "client_manager.h"
#include "globals.h"
#include "room_manager.h"   // 因为 remove_client 需要操作房间
#include <unistd.h>
#include <cstring>

int add_client(int fd) {
    if (client_count >= MAX_CLIENTS) return -1;
    clients[client_count].fd = fd;
    clients[client_count].name.clear();
    clients[client_count].state = WAITING_FOR_USERNAME;
    clients[client_count].recv_buffer.clear();
    clients[client_count].current_room_id = -1;
    return client_count++;
}

void remove_client(int idx) {
    if (idx < 0 || idx >= client_count) return;

    // 已认证用户：广播离开消息并清理用户名
    if (clients[idx].state == CONNECTED && !clients[idx].name.empty()) {
        std::string leave_msg = ">>> " + clients[idx].name + " 离开了聊天室 <<<\n";
        broadcast_to_room(clients[idx].current_room_id, leave_msg, -1);
        usernames.erase(clients[idx].name);
    }

    // 从房间中移除成员
    if (clients[idx].current_room_id != -1) {
        auto it = rooms.find(clients[idx].current_room_id);
        if (it != rooms.end()) {
            it->second.members.erase(clients[idx].fd);
            // 房间为空且不是大厅 -> 删除房间
            if (it->second.members.empty() && clients[idx].current_room_id != defaultRoomId) {
                roomNameToId.erase(it->second.name);
                rooms.erase(it);
            }
        }
    }

    close(clients[idx].fd);
    // 用最后一个覆盖当前
    clients[idx] = clients[client_count - 1];
    client_count--;
}

int find_client_by_fd(int fd) {
    for (int i = 0; i < client_count; ++i) {
        if (clients[i].fd == fd) return i;
    }
    return -1;
}

std::string get_client_name_by_fd(int fd) {
    int idx = find_client_by_fd(fd);
    if (idx != -1) return clients[idx].name;
    return "";
}

void send_to_client(int fd, const std::string& msg) {
    send(fd, msg.c_str(), msg.size(), 0);
}

bool is_valid_username(const std::string& name) {
    if (name.empty() || name.size() > 20) return false;
    for (char c : name) {
        if (!isalnum(c) && c != '_') return false;
    }
    return true;
}
int get_fd_by_username(std::string name){
    for (int i = 0; i < client_count; ++i) {
        if (clients[i].name == name&&clients[i].state == CONNECTED) return clients[i].fd;
    }
    return -1;
}
int get_idx_by_username(std::string name){
    printf("clientcount=%d\n",client_count);
    for (int i = 0; i < client_count; ++i) {
        if (clients[i].name == name&&clients[i].state == CONNECTED) {
            printf("找到了客户端fd为%d\n,client_count = %d",clients[i].fd,client_count);
            return i;
        }
    }
    return -1;
}