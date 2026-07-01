#include "client_manager.h"
#include "globals.h"
#include "room_manager.h"   // 因为 remove_client 需要操作房间
#include <unistd.h>
#include <cstring>

int add_client(int fd) {
    // 检查是否已存在
    if (connections.find(fd) != connections.end()) return -1;
    
    // 插入新连接（未认证状态）
    Connection conn;
    conn.fd = fd;
    conn.uid = -1;
    conn.recv_buffer.clear();
    conn.phase = PHASE_AUTH;
    conn.last_ping = time(NULL);   // ⭐ 记录接入时间
    
    connections[fd] = conn;
    printf("add_client，fd = %d（待认证）\n", fd);
    return fd;
}

// client_manager.cpp
void remove_client(int uid) {
    // 1. 通过 O(1) 表找到 fd
    auto fd_it = uid_to_fd.find(uid);
    if (fd_it == uid_to_fd.end()) return;
    int fd = fd_it->second;

    // 2. 从所有房间移除成员（业务逻辑，完全不动）
    for (auto &room_pair : rooms) {
        room_pair.second.members_uid.erase(uid);
    }

    // 3. 清理网络层三张表（⭐ 新增 g_connections 的删除）
    connections.erase(fd);      // 从连接池移除
    uid_to_fd.erase(uid);         // O(1) 表移除
    fd_to_uid.erase(fd);          // O(1) 表移除

    // 4. 关闭 socket
    close(fd);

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

