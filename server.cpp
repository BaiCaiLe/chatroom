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

enum ClientState {
    WAITING_FOR_USERNAME,
    CONNECTED
};

typedef struct {
    int fd;
    std::string name;
    ClientState state;
    std::string recv_buffer;   // 粘包缓冲区
    int current_room_id;   // 当前所在的房间ID，-1 表示未加入任何房间
} Client;
struct Room {
    int id;                     // 房间唯一ID
    std::string name;           // 房间名称（如 "Room1"）
    std::set<int> members;      // 房间内成员的 socket fd 集合
    int owner_fd;               // 房主（可选），用于权限管理
    std::string topic;          // 房间主题（可选）
};

Client clients[MAX_CLIENTS];
int client_count = 0;
std::set<std::string> usernames;         // 已注册的用户名
std::map<int, Room> rooms;               // room_id -> Room 对象
std::map<std::string, int> roomNameToId; // 房间名 -> room_id
int nextRoomId = 1;                      // 自增ID
int defaultRoomId = 0;                   // 默认大厅ID
// 广播给所有人，可选择排除某个 fd
void broadcast_to_room(int room_id, const std::string& msg, int exclude_fd) {
    auto it = rooms.find(room_id);
    if (it == rooms.end()) return;
    for (int member_fd : it->second.members) {
        if (member_fd != exclude_fd) {
            send(member_fd, msg.c_str(), msg.size(), 0);
        }
    }
}

// 移除客户端，并广播离开消息（仅当已认证）
void remove_client(int idx) {
    if (clients[idx].state == CONNECTED && !clients[idx].name.empty()) {
        char leave_msg[BUFFER_SIZE];
        snprintf(leave_msg, sizeof(leave_msg), ">>> %s 离开了聊天室 <<<\n", clients[idx].name.c_str());
        broadcast_to_room(clients[idx].current_room_id, leave_msg, -1);
        usernames.erase(clients[idx].name);
    }
     if (clients[idx].current_room_id != -1) {
        rooms[clients[idx].current_room_id].members.erase(clients[idx].fd);
        if (rooms[clients[idx].current_room_id].members.empty() && clients[idx].current_room_id != defaultRoomId) {
            // 删除空房间（不删除大厅）
            roomNameToId.erase(rooms[clients[idx].current_room_id].name);
            rooms.erase(clients[idx].current_room_id);
        }
    }
    close(clients[idx].fd);
    // 用最后一个覆盖当前位置
    clients[idx] = clients[client_count - 1];
    client_count--;
}

void handle_error(int val, const char *msg) {
    if (val < 0) {
        perror(msg);
        exit(EXIT_FAILURE);
    }
}

bool is_valid_username(const std::string& name) {
    if (name.empty() || name.size() > 20) return false;
    for (char c : name) {
        if (!isalnum(c) && c != '_') return false;
    }
    return true;
}
void handle_cmd(int idx, const std::string& cmd) {
    //std::string command=cmd.substr(1); // 去掉 '/'
    std::string command=cmd;
    if(command.substr(0,5)=="/list"){
        printf("处理 list 命令\n");
        if(clients[idx].current_room_id==0){
            printf("列出所有房间\n");
            char list_msg[BUFFER_SIZE];
            snprintf(list_msg, sizeof(list_msg), ">>> 房间列表 <<<\n");
            for (const auto& pair : rooms) {
                snprintf(list_msg + strlen(list_msg), sizeof(list_msg) - strlen(list_msg), "%s\n", pair.second.name.c_str());
            }
            send(clients[idx].fd, list_msg, strlen(list_msg), 0);
            return;
        }
        printf("列出当前房间成员\n");
        char list_msg[BUFFER_SIZE];
        snprintf(list_msg,sizeof(list_msg),">>> 成员列表 <<<\n");
        for(const auto&pair:rooms[clients[idx].current_room_id].members){
            for(int i=0;i<client_count;i++){
                if(clients[i].fd==pair){
                    snprintf(list_msg+strlen(list_msg),sizeof(list_msg)-strlen(list_msg),"%s\n",clients[i].name.c_str());
                    break;
                }
            }
        }
        send(clients[idx].fd,list_msg,strlen(list_msg),0);
        printf("发送消息？\n");
        return;
    }

    else if(command.substr(0,5)=="/join"){
        if(cmd.length()<=5){
            std::string err_msg="ERR 请输入房间名称\n";
            send(clients[idx].fd,err_msg.c_str(),err_msg.size(),0);
            return;
        }
        command=command.substr(6); // 去掉 "join "
        auto it=roomNameToId.find(command);
        //没找到
        if(it==roomNameToId.end()){
            std::string err_msg="ERR 房间不存在\n";
            send(clients[idx].fd,err_msg.c_str(),err_msg.size(),0);
            return;
        }
        //找到了
        rooms[clients[idx].current_room_id].members.erase(clients[idx].fd); // 离开当前房间

        clients[idx].current_room_id = it->second;
        rooms[it->second].members.insert(clients[idx].fd);
        char join_msg[BUFFER_SIZE];
        snprintf(join_msg, sizeof(join_msg), ">>> %s 加入了房间 <<<\n", clients[idx].name.c_str());
        broadcast_to_room(it->second, join_msg, clients[idx].fd);
        snprintf(join_msg, sizeof(join_msg), ">>> 已加入房间 %s <<<\n", command.c_str());
        send(clients[idx].fd, join_msg, strlen(join_msg), 0);
    }
    else if(command.substr(0,7)=="/create"){
        printf("处理 create 命令\n");
        if(cmd.length()<=7){
            std::string err_msg="ERR 请输入房间名称\n";
            send(clients[idx].fd,err_msg.c_str(),err_msg.size(),0);
            return;
        }
        //进入创建房间流程
        command=command.substr(8); // 去掉 "create "
        if(roomNameToId.find(command)!=roomNameToId.end()){
            std::string err_msg="ERR 房间已存在\n";
            send(clients[idx].fd,err_msg.c_str(),err_msg.size(),0);
            return;
        }
        printf("创建房间: %s\n", command.c_str());
        rooms[clients[idx].current_room_id].members.erase(clients[idx].fd); // 离开当前房间
        Room newRoom;
        newRoom.id=nextRoomId++;
        newRoom.name=command;
        newRoom.owner_fd=clients[idx].fd;
        rooms[newRoom.id]=newRoom;
        roomNameToId[command]=newRoom.id;
        clients[idx].current_room_id=newRoom.id;
        rooms[newRoom.id].members.insert(clients[idx].fd);
        char join_msg[BUFFER_SIZE];
        snprintf(join_msg, sizeof(join_msg), ">>> %s 创建了房间 <<<\n", clients[idx].name.c_str());
        broadcast_to_room(newRoom.id, join_msg, clients[idx].fd);
        snprintf(join_msg, sizeof(join_msg), ">>> 已创建房间 %s <<<\n", command.c_str());
        send(clients[idx].fd, join_msg, strlen(join_msg), 0);
        printf("房间 %s 创建成功，id=%d\n", command.c_str(), newRoom.id);
        for(auto& pair:rooms){
            printf("当前房间: %s, 成员数: %lu\n", pair.second.name.c_str(), pair.second.members.size());
        }
    }

    else if(command.substr(0,6)=="/leave"){
        if(clients[idx].current_room_id==defaultRoomId){
            std::string err_msg="ERR 大厅无法离开\n";
            send(clients[idx].fd,err_msg.c_str(),err_msg.size(),0);

            return;
        }
        //继续普通逻辑，离开房间
        //用变量存储原来在的房间
        int tempRoomId=clients[idx].current_room_id;
        std::string roomString=rooms[clients[idx].current_room_id].name;
        //离开房间
        rooms[clients[idx].current_room_id].members.erase(clients[idx].fd); // 离开当前房间
        char leave_msg[BUFFER_SIZE];
        snprintf(leave_msg, sizeof(leave_msg), ">>> %s 离开了房间 <<<\n", clients[idx].name.c_str());
        broadcast_to_room(tempRoomId, leave_msg, clients[idx].fd);
        snprintf(leave_msg, sizeof(leave_msg), ">>> 已离开房间 <<<\n");
        send(clients[idx].fd, leave_msg, strlen(leave_msg), 0);

        //如果房间为空，删除
        if(rooms[tempRoomId].members.size()==0 && tempRoomId!=defaultRoomId){
            printf("房间id: %d, 成员数: %lu\n", tempRoomId, rooms[tempRoomId].members.size());
            rooms.erase(tempRoomId);
            roomNameToId.erase(roomString);
            for(auto& pair:rooms){
                printf("当前房间: %s, 成员数: %lu\n", pair.second.name.c_str(), pair.second.members.size());
            }
            for(auto& pair:roomNameToId){
                printf("房间名: %s, 房间id: %d\n", pair.first.c_str(), pair.second);
            }
            printf("删除房间\n");
        }
        //之后才是离开房间的操作，此时房间id已经变了
        clients[idx].current_room_id=defaultRoomId;
        rooms[clients[idx].current_room_id].members.insert(clients[idx].fd);
        char join_msg[BUFFER_SIZE];
        snprintf(join_msg, sizeof(join_msg), ">>> %s 加入了大厅 <<<\n", clients[idx].name.c_str());
        broadcast_to_room(clients[idx].current_room_id, join_msg, clients[idx].fd);
        snprintf(join_msg, sizeof(join_msg), ">>> 已加入大厅 <<<\n");
        send(clients[idx].fd, join_msg, strlen(join_msg), 0);
    }
}
int main(int argc, char *argv[]) {
    struct sockaddr_in server_addr, client_addr;
    socklen_t client_len = sizeof(client_addr);

    int serverfd = socket(AF_INET, SOCK_STREAM, 0);
    handle_error(serverfd, "socket");

    int opt = 1;
    setsockopt(serverfd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    memset(&server_addr, 0, sizeof(server_addr));
    server_addr.sin_family = AF_INET;
    server_addr.sin_port = htons(8009);
    server_addr.sin_addr.s_addr = INADDR_ANY;

    handle_error(bind(serverfd, (struct sockaddr*)&server_addr, sizeof(server_addr)), "bind");
    handle_error(listen(serverfd, 5), "listen");

    printf("聊天室服务器启动，端口 8009，等待连接...\n");
    Room defaultRoom;
    defaultRoom.id = defaultRoomId;
    defaultRoom.name = "大厅";
    defaultRoom.owner_fd = -1; // 大厅没有房主
    defaultRoom.topic = "欢迎来到聊天室大厅！";
    rooms[defaultRoomId] = defaultRoom;
    fd_set read_fds;
    int max_fd;

    while (1) {
        FD_ZERO(&read_fds);
        FD_SET(serverfd, &read_fds);
        max_fd = serverfd;

        for (int i = 0; i < client_count; i++) {
            if (clients[i].fd > 0) {
                FD_SET(clients[i].fd, &read_fds);
                if (clients[i].fd > max_fd) max_fd = clients[i].fd;
            }
        }

        int activity = select(max_fd + 1, &read_fds, NULL, NULL, NULL);
        if (activity < 0) {
            if (errno == EINTR) continue;
            perror("select");
            break;
        }

        // 新连接
        if (FD_ISSET(serverfd, &read_fds)) {
            int client_fd = accept(serverfd, (struct sockaddr*)&client_addr, &client_len);
            if (client_fd < 0) {
                perror("accept");
                continue;
            }
            if (client_count >= MAX_CLIENTS) {
                std::string msg = "聊天室已满，请稍后再试。\n";
                send(client_fd, msg.c_str(), msg.size(), 0);
                close(client_fd);
                continue;
            }
            clients[client_count].fd = client_fd;
            clients[client_count].name.clear();
            clients[client_count].state = WAITING_FOR_USERNAME;
            clients[client_count].recv_buffer.clear();
            client_count++;
            printf("新客户端连接，fd = %d\n", client_fd);
        }

        // 处理现有客户端的数据
        for (int i = 0; i < client_count; i++) {
            int fd = clients[i].fd;
            if (FD_ISSET(fd, &read_fds)) {
                char buffer[BUFFER_SIZE];
                int bytes = recv(fd, buffer, sizeof(buffer) - 1, 0);

                if (bytes <= 0) {
                    if (bytes == 0)
                        printf("客户端 %d 正常断开\n", fd);
                    else
                        perror("recv");
                    remove_client(i);
                    i--;
                    continue;
                }

                buffer[bytes] = '\0';
                clients[i].recv_buffer.append(buffer, bytes);

                size_t pos;
                while ((pos = clients[i].recv_buffer.find('\n')) != std::string::npos) {
                    std::string line = clients[i].recv_buffer.substr(0, pos);
                    clients[i].recv_buffer.erase(0, pos + 1);

                    if (clients[i].state == WAITING_FOR_USERNAME) {
                        // 等待用户名状态
                        if (is_valid_username(line) && usernames.find(line) == usernames.end()) {
                            clients[i].name = line;
                            clients[i].state = CONNECTED;
                            usernames.insert(line);
                            send(fd, "OK\n", 3, 0);
                            char welcome[BUFFER_SIZE];
                            snprintf(welcome, sizeof(welcome), ">>> %s 进入了大厅 <<<\n", line.c_str());
                            broadcast_to_room(defaultRoomId, welcome, fd);
                            printf("用户 %s 已加入，fd=%d\n", line.c_str(), fd);
                            clients[i].current_room_id = defaultRoomId;
                            rooms[defaultRoomId].members.insert(fd);
                        } else {
                            // 用户名不合法或重复，发送ERR并断开
                            send(fd, "ERR\n", 4, 0);
                            close(fd);
                            remove_client(i);
                            i--;
                            break;  // 退出 while 循环，因为该客户端已被移除
                        }
                    } 
                    else if (clients[i].state == CONNECTED) {
                        // 已认证，普通聊天消息
                        if (line == "exit") {
                            printf("客户端 %s 发送 exit，断开连接\n", clients[i].name.c_str());
                            remove_client(i);
                            i--;
                            break;
                        }
                        if(line[0]=='/'){
                            printf("客户端 %s 发送命令\n", clients[i].name.c_str());
                            printf("命令内容: %s\n", line.c_str());
                            handle_cmd(i, line);
                            continue;
                        }
                        std::string msg = "[" + clients[i].name + "]: " + line + "\n";
                        broadcast_to_room(clients[i].current_room_id, msg, fd);
                    }
                }
            }
        }
    }

    close(serverfd);
    return 0;
}