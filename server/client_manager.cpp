#include "client_manager.h"
#include "globals.h"
#include "room_manager.h"
#include "net_send.h"
#include "tls.h"
#include <unistd.h>
#include <cstring>
#include "database_manager.h"
int add_client(int fd, bool tls) {
    // P0：连接表的插入由主线程完成，持独占锁。
    // 连接对象用 make_shared 创建：表里存 shared_ptr，
    // 在途 worker 任务持拷贝保活，cleanup erase 后不会悬垂
    std::unique_lock<std::shared_mutex> map_lock(conn_map_mtx);
    static bool reserved = false;
    if (!reserved) {
        fd_to_connections.reserve(256);
        uid_to_connections.reserve(256);
        uid_to_fd.reserve(256);
        fd_to_uid.reserve(256);
        reserved = true;
    }

    // 检查是否已存在
    if (fd_to_connections.find(fd) != fd_to_connections.end()) return -1;

    // 插入新连接（未认证状态），逐字段初始化
    auto conn = std::make_shared<Connection>();
    conn->fd = fd;
    conn->uid = -1;
    conn->current_room_id = -1;
    conn->recv_buffer.clear();
    conn->phase = PHASE_AUTH;
    conn->last_ping = time(NULL);   //记录接入时间
    conn->connected_at = conn->last_ping;  // 未认证/握手阶段超时从这里算
    conn->pending_close = false;

    if (tls) {
        std::string err;
        SSL *ssl = tls_new_conn(fd, err);
        if (!ssl) {
            printf("TLS 初始化失败 fd=%d：%s\n", fd, err.c_str());
            return -1;
        }
        conn->ssl = ssl;
        conn->tls_state = TlsState::HANDSHAKING;
    }

    fd_to_connections.emplace(fd, std::move(conn));
    printf("add_client，fd = %d（待认证）\n", fd);
    return fd;
}

// P0：转发到线程安全的发送门面（完整写入 + 连接级发送锁）。
// P1 迁移 outbox 后此函数签名不变。
void send_to_client(int fd, const std::string& msg) {
    post_to_fd(fd, msg);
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
