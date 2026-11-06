#include "client_manager.h"
#include "globals.h"
#include "room_manager.h"
#include "net_send.h"
#include "tls.h"
#include <unistd.h>
#include <cstring>
#include "database_manager.h"
// 仅主线程调用，连接登记和 SSL 对象创建不交给 worker。
int add_client(int fd, bool tls) {
    std::unique_lock<std::shared_mutex> map_lock(conn_map_mtx);
    static bool reserved = false;
    if (!reserved) {
        fd_to_connections.reserve(256);
        uid_to_connections.reserve(256);
        uid_to_fd.reserve(256);
        fd_to_uid.reserve(256);
        reserved = true;
    }

    if (fd_to_connections.find(fd) != fd_to_connections.end()) return -1;

    auto conn = std::make_shared<Connection>();
    conn->fd = fd;
    // fd 会复用；conn_id 区分新旧连接，不是用户 ID。
    static uint64_t next_conn_id = 0;
    conn->conn_id = ++next_conn_id;
    conn->uid = -1;
    conn->current_room_id = -1;
    conn->recv_buffer.clear();
    conn->phase = PHASE_AUTH;
    conn->last_ping = time(NULL);
    conn->connected_at = conn->last_ping;  // 握手/未认证超时起点，不随心跳刷新。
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
