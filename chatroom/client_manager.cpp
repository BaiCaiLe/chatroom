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

