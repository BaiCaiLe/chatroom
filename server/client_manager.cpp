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
    // 连接代次：进程内单调递增，用来区分"同一个 fd 号上的新旧两条连接"。
    // fd 是会被内核复用的 —— 一条连接关掉后，下一次 accept 很可能又拿到同一个号码；
    // 而 worker 排队执行的任务里携带的正是这个号码。任务落地执行前比一下代次，
    // 就知道"这个 fd 现在还是当初那条连接吗"（核对在 handle_packet 开头做）。
    // 计数器是函数内静态：只有 add_client 写它，而 add_client 只在主线程的 accept
    // 路径上调用，所以不需要原子/加锁。从 1 开始，0 留给"未分配"。
    static uint64_t next_conn_id = 0;
    conn->conn_id = ++next_conn_id;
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
