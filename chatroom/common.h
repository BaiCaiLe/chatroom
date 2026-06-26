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
#include <pthread.h>
#include <set>
#include <cctype>

#define BUFFER_SIZE 1024
#define MAX_CLIENTS 100

// 客户端状态
enum ClientState {
    WAITING_FOR_USERNAME,
    CONNECTED
};

// 客户端结构体
struct Client {
    int fd;
    std::string name;
    ClientState state;
    std::string recv_buffer;   // 粘包缓冲区
    int current_room_id = -1;     // 当前所在房间
    int uid;//用户id,作为唯一标识符
    std::string password;//用户密码
};
//std::string own_room;

// 房间结构体
struct Room {
    int id;//房间id
    std::string name;//房间名
    std::set<int> members;      // 成员 socket fd 集合
    std::set<int> members_uid;//成员 uid 集合
    std::string topic;//房间主题
    //房主
    int owner_uid;
    std:: string owner;//房主名
    std::set<int> admins;   // 管理员的fd集合
    std::set<int> admins_uid;//管理员的uid集合
    bool locked = false;//是否锁定
    std::string password;//房间密码
};
// 加入房间的结果状态
enum class JoinRoomResult {
    SUCCESS,                // 加入成功
    ROOM_NOT_FOUND,         // 房间不存在
    WRONG_PASSWORD,         // 密码错误
    ROOM_LOCKED,            // 房间已锁定（管理员禁止进入）
    ALREADY_IN_ROOM,        // 已经在房间里（可选）
    ROOM_FULL               // 房间已满（预留，虽然你暂时没限制人数）
};
#endif