#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <arpa/inet.h>
#include <pthread.h>
#include <string>
#include <iostream>
#include "json.hpp"
#include <atomic>
using json = nlohmann::json;
#define SERVER_IP "127.0.0.1"
std::atomic<bool> g_running(true);  // 线程退出标志
void handle_error(int val, const char *msg) {
    if (val < 0) {
        perror(msg);
        exit(EXIT_FAILURE);
    }
}

// 接收线程函数：只负责接收并打印服务器消息
void *recv_thread(void *arg) {
    int sockfd = (int)(long)arg;
    char buf[4096];
    std::string recv_buffer;
    while (1) {
        int n = recv(sockfd, buf, sizeof(buf), 0);
        if (n <= 0) {
            if (n == 0) std::cout << "\n[服务器关闭了连接]" << std::endl;
            else perror("\nrecv error");
            break;
        }
        recv_buffer.append(buf, n);
        size_t pos;
        while ((pos = recv_buffer.find('\n')) != std::string::npos) {
            std::string line = recv_buffer.substr(0, pos);
            recv_buffer.erase(0, pos + 1);
            // 直接打印服务器发来的内容（已经是格式化好的）
            std::cout << line << std::endl;
        }
    }
    return NULL;
}
//心跳线程函数，每隔一段时间，主动向服务器发送消息，用来更新时间戳，防止服务器断开连接
void *heartbeat_thread(void *arg) {
    int sockfd = (int)(long)arg;
    while (g_running) {
        sleep(20);  // 每20秒发一次心跳
        if (!g_running) break;
        json ping;
        ping["type"] = "ping";
        std::string msg = ping.dump() + "\n";
        if (send(sockfd, msg.c_str(), msg.size(), 0) < 0) {
            // 发送失败，可能连接已断，退出线程
            break;
        }
    }
    return NULL;
} 

bool isLegalUsername(const std::string &username) {
    if (username.empty() || username.length() > 8) return false;
    for (char c : username) {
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
int connect_and_auth(const std::string &username, const std::string &password) {
    int sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0) {
        perror("socket");
        return -1;
    }
    struct sockaddr_in server_addr;
    memset(&server_addr, 0, sizeof(server_addr));
    server_addr.sin_family = AF_INET;
    server_addr.sin_port = htons(8009);
    inet_pton(AF_INET, SERVER_IP, &server_addr.sin_addr);
    if (connect(sock, (struct sockaddr*)&server_addr, sizeof(server_addr)) < 0) {
        perror("connect");
        return -1;
    }

    // 发送认证 JSON
    json auth;
    auth["type"] = "auth";
    auth["username"] = username;
    auth["password"] = password;
    std::string auth_msg = auth.dump() + "\n";
    if (send(sock, auth_msg.c_str(), auth_msg.size(), 0) < 0) {
        perror("send auth");
        close(sock);
        return -1;
    }

    // ----- 修改开始：读取完整响应行 -----
    std::string response;
    char buf[256];
    bool found_newline = false;
    while (!found_newline) {
        int n = recv(sock, buf, sizeof(buf) - 1, 0);
        if (n <= 0) {
            printf("服务器无响应\n");
            close(sock);
            return -1;
        }
        buf[n] = '\0';
        response.append(buf, n);
        // 检查是否包含换行符
        size_t pos = response.find('\n');
        if (pos != std::string::npos) {
            // 只保留第一行（包含换行符），其余数据留在缓冲区（但实际已全部读入，因为recv可能多读，但没关系）
            // 为了简单，我们截取到换行符，并忽略多余数据（但多余数据会在后续接收线程中处理）
            response = response.substr(0, pos + 1); // 包含换行符
            found_newline = true;
            // 注意：如果recv读入了多于一行，多余数据会在接收线程中继续读取，但因为我们是在这里recv，而接收线程还没启动，所以多余数据还在socket缓冲区，不影响。
            // 但是我们不希望将多余数据留在应用程序缓冲区，所以就不管了，让内核缓冲区保留。
            // 因为我们只读了第一行，多余的仍在socket缓冲区，接收线程会读取。
            break;
        }
    }
    // 判断响应
    if (response.rfind("ERR", 0) == 0) {   // 如果以 "ERR" 开头
    printf("认证失败: %s", response.c_str());
    close(sock);
    return -1;
}
    // 响应成功，但可能还有后续消息（如广播），这些将由接收线程处理
    // ----- 修改结束 -----

    return sock;
}
void show_cmd();
int main() {
    std::string username;
    int sock = -1;
    while (sock < 0) {
        printf("请输入用户名（数字/字母/下划线，不超过8个字符）: ");
        std::getline(std::cin, username);
        while (username.empty() || username.length() > 8) {
            printf("长度不合法，请重新输入: ");
            std::getline(std::cin, username);
        }
        bool ok = true;
        for (char c : username) {
            if (!isalnum(c) && c != '_') { ok = false; break; }
        }
        if (!ok) {
            printf("用户名只能包含字母、数字、下划线\n");
            continue;
        }
        printf("请输入密码:");
        std::string password;
        std::getline(std::cin, password);
        // 先校验密码合法性
        while (!is_valid_password(password)) {
            printf("密码不合法，只能含有字母、数字、下划线，请重新输入: ");
            std::getline(std::cin, password);
        }

        // 密码合法后再尝试连接
        sock = connect_and_auth(username, password);
        if (sock < 0) {
            printf("验证失败，请重新输入用户名。\n");
        }
    }
    int clientfd = sock;
    printf("验证成功，开始聊天（输入 exit 退出）\n");

    // 启动接收线程
    pthread_t tid;
    pthread_create(&tid, NULL, recv_thread, (void*)(long)clientfd);
    pthread_detach(tid);
    printf("欢迎来到聊天室\n");

    // 启动心跳线程
    pthread_t heartbeat_tid;
    pthread_create(&heartbeat_tid, NULL, heartbeat_thread, (void*)(long)clientfd);
    pthread_detach(heartbeat_tid);
    //千万不能删掉↓
    /*谁动屎山↑谁死→*///send(clientfd, "1\n", 2, 0);//祖传屎山←
    //神秘屎山代码承重墙↑
    // 主线程负责发送消息
    std::string line;
    while (g_running) {
        std::getline(std::cin, line);
        if (line == "exit") {
            // 发送 exit 作为聊天消息（服务器识别 message=="exit" 断开）
            json exit_msg;
            exit_msg["type"] = "chat";
            exit_msg["message"] = "exit";
            std::string msg = exit_msg.dump() + "\n";
            send(clientfd, msg.c_str(), msg.size(), 0);
            break;
        }

        // 判断是否是命令（以 '/' 开头）
        if (!line.empty() && line[0] == '/') {
            // 去掉 '/'
            std::string cmd_line = line.substr(1);
            size_t pos = cmd_line.find(' ');
            std::string type;
            std::string args_str;
            if (pos != std::string::npos) {
                type = cmd_line.substr(0, pos);
                args_str = cmd_line.substr(pos + 1);
            } else {
                type = cmd_line;
                args_str = "";
            }

            json j;
            json args = json::object();
            j["type"]=type;
            // 根据命令解析参数
            if (type == "join") {
                // 解析 "房间名 密码" 格式
                std::string room_name = args_str;
                std::string pwd;
                size_t space = args_str.find(' ');
                if (space != std::string::npos) {
                room_name = args_str.substr(0, space);
                pwd = args_str.substr(space + 1);
            }
                args["room"] = room_name;
                if (!pwd.empty()) {
                args["pwd"] = pwd;
                }
            }else if (type == "create") {
                args["room"] = args_str;   // 创建房间暂不支持密码，保持原样
            }else if (type == "prv") {
                // 格式：/prv 用户名 消息
                size_t sp = args_str.find(' ');
                if (sp != std::string::npos) {
                    args["to"] = args_str.substr(0, sp);
                    args["text"] = args_str.substr(sp + 1);
                } else {
                    std::cout << "私聊格式错误，应为：/prv 用户名 消息" << std::endl;
                    continue;
                }
            } else if (type== "psw") {
                args["password"] = args_str;
            } else if (type== "list" || type == "leave"||type=="info") {
                // 无需参数
            } else if(type=="kick"){
                args["user"] = args_str;

            }else if(type=="lock"){
                args["lock"] = args_str;
                if(args_str.empty()||(args_str!="on"&&args_str!="off")){
                    std::cout<<"第二个参数需添加on或off，用来控制房间是否锁定"<<std::endl;
                    continue;
                }
            }else if(type=="help"){
                show_cmd();
                continue;
            }
            else if(type=="topic"){
                args["topic"] = args_str;
            }else if(type=="setadmin"||type=="unsetadmin"){
                args["user"] = args_str;
            }else if(type=="exit"){//此处把exit也升级为命令
                json exit_cmd;
                exit_cmd["type"] = "exit";
                exit_cmd["args"] = json::object();
                std::string msg = exit_cmd.dump() + "\n";
                send(clientfd, msg.c_str(), msg.size(), 0);
                g_running = false;
                break;
            }else if(type=="cgpsw"){
                args["new_password"] = args_str;

            }else {
                std::cout << "未知命令: " << type << std::endl;
                std::cout<<"若想获得帮助请使用/help"<<std::endl;
                continue;
            }
            j["args"] = args;
            std::string msg = j.dump() + "\n";
            if (send(clientfd, msg.c_str(), msg.size(), 0) < 0) {
                perror("send");
                break;
            }
        } else {
            // 普通聊天消息
            json chat;
            chat["type"] = "chat";
            chat["message"] = line;
            std::string msg = chat.dump() + "\n";
            if (send(clientfd, msg.c_str(), msg.size(), 0) < 0) {
                perror("send");
                break;
            }
        }
    }
    usleep(500000);
    shutdown(clientfd, SHUT_RDWR);
    close(clientfd);
    return 0;
}
void show_cmd(){
    std::cout<<"可用命令："<<std::endl;
    std::cout<<"/list - 查看所有房间"<<std::endl;
    std::cout<<"/join 房间名 [密码] - 加入房间"<<std::endl;
    std::cout<<"/create 房间名 - 创建房间"<<std::endl;
    std::cout<<"/leave - 离开当前房间"<<std::endl;
    std::cout<<"/prv 用户名 消息 - 私聊"<<std::endl;
    std::cout<<"/psw 新房间密码 - 修改房间密码（房主或管理员可用）"<<std::endl;
    std::cout<<"/lock on/off - 锁定/解锁房间（仅房主可用）"<<std::endl;
    std::cout<<"/topic 新主题 - 修改房间主题（仅房主可用）"<<std::endl;
    std::cout<<"/info - 查看当前房间信息"<<std::endl;
    std::cout<<"/setadmin 用户名 - 设置管理员（仅房主可用）"<<std::endl;
    std::cout<<"/unsetadmin 用户名 - 取消管理员（仅房主可用）"<<std::endl;
    std::cout<<"/kick 用户名 - 踢出用户（仅房主或管理员可用）"<<std::endl;
    std::cout<<"/cgpsw 新密码 - 修改个人密码"<<std::endl;
    std::cout<<"/exit - 退出聊天室，关闭客户端"<<std::endl;

}