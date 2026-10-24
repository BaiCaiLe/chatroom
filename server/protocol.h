#ifndef PROTOCOL_H
#define PROTOCOL_H

// ============================================================
// 协议信封（JSON 化改造：请求与响应同构，均为单行 JSON + '\n' 分帧）
//
//   命令应答 response:
//     成功 {"type":"response","cmd":"join","ok":true,"data":{...}}
//     失败 {"type":"response","cmd":"join","ok":false,
//           "error":{"code":"ROOM_NOT_FOUND","message":"房间不存在"}}
//   服务端推送 event（无对应请求：广播/私聊转发/被踢/系统）:
//     {"type":"event","event":"chat","data":{...}}
//
//   约定：
//   1. dump() 会把文本内换行转义为 \\n，单行性有保证，客户端按行收包；
//   2. error.code 是机器可读枚举（客户端分支逻辑用它），message 仅为人读兜底；
//   3. 业务代码禁止再手拼字符串发送，一律走本文件 helper。
// ============================================================

#include <string>
#include "json.hpp"
#include "net_send.h"       // post_to_fd / post_to_uid
#include "room_manager.h"   // broadcast_to_room

using nlohmann::json;

// json → 单行报文（NDJSON 分帧）
inline std::string proto_line(const json& j) { return j.dump() + "\n"; }

// ---------- 命令应答：response ----------

inline void resp_ok_fd(int fd, const std::string& cmd, const json& data = json::object()) {
    json j{{"type", "response"}, {"cmd", cmd}, {"ok", true}, {"data", data}};
    post_to_fd(fd, proto_line(j));
}

inline void resp_err_fd(int fd, const std::string& cmd,
                        const std::string& code, const std::string& message) {
    json j{{"type", "response"}, {"cmd", cmd}, {"ok", false},
           {"error", {{"code", code}, {"message", message}}}};
    post_to_fd(fd, proto_line(j));
}

inline void resp_ok_uid(int uid, const std::string& cmd, const json& data = json::object()) {
    json j{{"type", "response"}, {"cmd", cmd}, {"ok", true}, {"data", data}};
    post_to_uid(uid, proto_line(j));
}

inline void resp_err_uid(int uid, const std::string& cmd,
                         const std::string& code, const std::string& message) {
    json j{{"type", "response"}, {"cmd", cmd}, {"ok", false},
           {"error", {{"code", code}, {"message", message}}}};
    post_to_uid(uid, proto_line(j));
}

// ---------- 服务端推送：event ----------

inline void event_fd(int fd, const std::string& event, const json& data) {
    json j{{"type", "event"}, {"event", event}, {"data", data}};
    post_to_fd(fd, proto_line(j));
}

inline void event_uid(int uid, const std::string& event, const json& data) {
    json j{{"type", "event"}, {"event", event}, {"data", data}};
    post_to_uid(uid, proto_line(j));
}

// 房间广播（exclude_uid 语义与原 broadcast_to_room 一致）
inline void event_room(int room_id, const std::string& event, const json& data,
                       int exclude_uid = -1) {
    json j{{"type", "event"}, {"event", event}, {"data", data}};
    broadcast_to_room(room_id, proto_line(j), exclude_uid);
}

// 系统事件（连接级异常：心跳超时/服务器满/坏包），code 供客户端区分处理
inline std::string sys_event_line(const std::string& code, const std::string& message) {
    json j{{"type", "event"}, {"event", "system"},
           {"data", {{"code", code}, {"message", message}}}};
    return proto_line(j);
}

inline void sys_event_fd(int fd, const std::string& code, const std::string& message) {
    post_to_fd(fd, sys_event_line(code, message));
}

// ---------- 错误码常量（全局唯一枚举） ----------
namespace errc {
    inline constexpr const char* PARAM_ERROR        = "PARAM_ERROR";        // 缺参数/参数非法
    inline constexpr const char* FORMAT_INVALID     = "FORMAT_INVALID";     // 用户名/密码格式不合法
    inline constexpr const char* NOT_LOGGED_IN      = "NOT_LOGGED_IN";      // 未认证就发命令
    inline constexpr const char* UNKNOWN_COMMAND    = "UNKNOWN_COMMAND";    // 未知命令
    inline constexpr const char* WRONG_PASSWORD     = "WRONG_PASSWORD";     // 登录/进房密码错误
    inline constexpr const char* REGISTER_FAILED    = "REGISTER_FAILED";    // 注册失败
    inline constexpr const char* ROOM_NOT_FOUND     = "ROOM_NOT_FOUND";     // 房间不存在
    inline constexpr const char* ROOM_EXISTS        = "ROOM_EXISTS";        // 创建时房间已存在
    inline constexpr const char* ROOM_LOCKED        = "ROOM_LOCKED";        // 房间已锁定
    inline constexpr const char* ROOM_FULL          = "ROOM_FULL";          // 房间已满
    inline constexpr const char* ALREADY_IN_ROOM    = "ALREADY_IN_ROOM";    // 已在目标房间
    inline constexpr const char* NOT_IN_LOBBY       = "NOT_IN_LOBBY";       // 创建房间需先回大厅
    inline constexpr const char* NOT_IN_ROOM        = "NOT_IN_ROOM";        // 在大厅无法 leave
    inline constexpr const char* PERMISSION_DENIED  = "PERMISSION_DENIED";  // 非房主/管理员等权限不足
    inline constexpr const char* CANNOT_TARGET_SELF = "CANNOT_TARGET_SELF"; // 不能踢/私聊自己
    inline constexpr const char* NO_SUCH_USER       = "NO_SUCH_USER";       // 目标用户不存在/不在线
    inline constexpr const char* DB_ERROR           = "DB_ERROR";           // 数据库操作失败
    inline constexpr const char* SERVER_FULL        = "SERVER_FULL";        // 聊天室已满
}

#endif // PROTOCOL_H
