#include "client_manager.h"
#include "globals.h"
#include "room_manager.h"   // 因为 remove_client 需要操作房间
#include <unistd.h>
#include <cstring>

int add_client(int fd) {
    if (pending_clients.find(fd) != pending_clients.end()) return -1; // 已存在
    Client new_client;
    new_client.uid = -1;
    new_client.state = WAITING_FOR_USERNAME;
    new_client.name="";
    new_client.password="";
    new_client.recv_buffer.clear();
    pending_clients[fd] = new_client;
    printf("add_client，fd = %d\n", fd);
    return fd;
}

// client_manager.cpp
void remove_client(int uid) {
    auto it = clients.find(uid);
    if (it == clients.end()) return;

    // 1. 从所有房间的成员列表中移除
    for (auto &room_pair : rooms) {
        room_pair.second.members_uid.erase(uid);
    }

    // 2. 从在线映射表中删除，并关闭 socket
    auto fd_it = uid_to_fd.find(uid);
    if (fd_it != uid_to_fd.end()) {
        int fd = fd_it->second;
        close(fd);
        uid_to_fd.erase(fd_it);
        fd_to_uid.erase(fd);   // 新增：清理反向映射
    }

    // 3. 重置持久化状态（不涉及 fd）
    it->second.state = WAITING_FOR_USERNAME;
    it->second.recv_buffer.clear();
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
bool is_valid_password(const std::string& password) {
    if (password.empty() || password.size() > 20) return false;
    for (char c : password) {
        if (!isalnum(c) && c != '_') return false;
    }
    return true;
}
int get_uid_by_username(const std::string& name){
    auto it = name_to_uid.find(name);
    if(it == name_to_uid.end()) return -1;
    return it->second;
}

