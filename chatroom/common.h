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
    int current_room_id;       // 当前所在的房间ID，-1表示未加入任何房间
};

// 房间结构体
struct Room {
    int id;
    std::string name;
    std::set<int> members;      // 成员 socket fd 集合
    int owner_fd;
    std::string topic;
};

#endif