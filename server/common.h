#ifndef COMMON_H
#define COMMON_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <arpa/inet.h>
#include <errno.h>
#include <map>
#include <string>
#include <deque>
#include <pthread.h>
#include <set>
#include <cctype>
#include <ctime>
#include <cstdint>
#include <mutex>
#include <shared_mutex>
#include <atomic>
#include <openssl/ssl.h>
#define BUFFER_SIZE 1024
#define MAX_CLIENTS 100
enum SessionPhase{
    PHASE_AUTH,//未登录，等待确认
    PHASE_ACTIVE//已经登录
};
// TLS 状态（只有 reactor 线程读写）
enum class TlsState {
    PLAINTEXT,    // 明文连接（8009），还没挂 SSL
    HANDSHAKING,  // TLS 握手进行中
    READY,        // 握手完成
};
// 客户端结构体，只保留永久化数据
struct Client {
    std::string name;
    int current_room_id = -1;     // 当前所在房间
    int uid;//用户id,作为唯一标识符
    std::string password;  // 用户密码
};

// 房间结构体
struct Room {
    int id;//房间id
    std::string name;//房间名
    std::set<int> members_uid;//成员 uid 集合
    std::string topic;//房间主题
    //房主
    int owner_uid;
    std::set<int> admins_uid;//管理员的uid集合
    bool locked = false;//是否锁定
    std::string password;//房间密码
};
// 连接
struct Connection{
    int fd;
    int uid;
    int current_room_id;
    // 连接代次（在 add_client 里分配，进程内单调递增）。
    // 存在的唯一目的：识别"fd 被关闭后又被复用"的情况 —— 任务里带的是 fd 这个数字，
    // 执行前用 conn_id 核对一下这个号码上还是不是当初那条连接。
    uint64_t conn_id = 0;
    std::string recv_buffer; //缓冲区
    SessionPhase phase=PHASE_AUTH;
    time_t last_ping;
    time_t connected_at;                    // 接入时刻：未认证超时从这一刻算，不随收包续命
    std::atomic<bool> pending_close{false}; // 连接是否待关闭（worker 写 / 主循环读，需原子）

    // ---- 发送队列（outbox）：worker 只入队，主线程负责真正写 socket ----
    // 为什么：TLS 的 SSL* 不能跨线程，写必须收敛到 reactor 线程；
    // 顺便让 worker 不再因对端不读而被阻塞。
    std::mutex outbox_mtx;               // 保护 outbox / outbox_off
    std::deque<std::string> outbox;      // 待发消息（保持入队顺序）
    size_t outbox_off = 0;               // outbox.front() 已写出的字节数
    std::atomic<size_t> outbox_bytes{0}; // 待发总字节，水位判断用（可无锁读）
    bool write_interest = false;         // 是否已注册 EPOLLOUT（仅主线程读写）

    // ---- TLS（SSL* 只能 reactor 线程碰） ----
    SSL *ssl = nullptr;                  // 空 = 明文连接
    TlsState tls_state = TlsState::PLAINTEXT;
    bool tls_want_write = false;         // SSL 层在等 socket 可写才能前进（握手/读路径都可能置位）
    bool tls_want_read = false;          // SSL_write 在等 socket 可读：此时不能再挂 EPOLLOUT，否则水平触发空转
};
struct RoomSession{
    int id;
    std::set<int> online_members_uid;
    std::set<int> admins_uid;
    bool locked=false;
    int owner_uid;
    std::string password;
    std::string name ;
    std::string topic;
    mutable std::shared_mutex mtx;  // 房间内所有操作的锁
};
// 加入房间的结果状态
enum class JoinRoomResult {
    SUCCESS,                // 加入成功
    ROOM_NOT_FOUND,         // 房间不存在
    WRONG_PASSWORD,         // 密码错误
    ROOM_LOCKED,            // 房间已锁定
    ALREADY_IN_ROOM,        // 已经在房间里
    ROOM_FULL,              // 房间已满
    OWNER_CANNOT_LEAVE,      // 房主不能离开房间
    FAILED_TO_MOVE,          // 数据库迁移失败
};
#endif
