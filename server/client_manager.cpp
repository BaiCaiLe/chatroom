#include "client_manager.h"
#include "globals.h"
#include "room_manager.h"
#include <unistd.h>
#include <cstring>
#include "database_manager.h"
int add_client(int fd) {
    // 检查是否已存在
    if (fd_to_connections.find(fd) != fd_to_connections.end()) return -1;
    
    // 插入新连接（未认证状态）
    Connection conn;
    conn.fd = fd;
    conn.uid = -1;
    conn.recv_buffer.clear();
    conn.phase = PHASE_AUTH;
    conn.last_ping = time(NULL);   //记录接入时间
    
    fd_to_connections[fd] = conn;
    printf("add_client，fd = %d（待认证）\n", fd);
    return fd;
}

void send_to_client(int fd, const std::string& msg) {
    send(fd, msg.c_str(), msg.size(), 0);
}

bool is_valid_username(const std::string& name) {
    if (name.empty() || name.size() < 3 || name.size() > 10) return false;
    for (char c : name) {
        if (!isalnum(c)) return false;
    }
    return true;
}
bool is_valid_password(const std::string& password) {
    if (password.empty() || password.size() < 6 || password.size() > 10) return false;
    for (char c : password) {
        if (!isalnum(c)) return false;
    }
    return true;
}
int get_uid_by_username(const std::string& name){
    int uid = -1;
    uid = DatabaseHandler::getInstance().getUidByName(name);
    return uid;
}



