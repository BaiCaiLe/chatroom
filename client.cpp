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
using json=nlohmann::json;
#define SERVER_IP "127.0.0.1"
struct sockaddr_in server_addr;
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
            // 处理完整的一行消息
            std::cout << line << std::endl;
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
int connect_and_auth(const std::string &username){
    int sock=socket(AF_INET,SOCK_STREAM,0);
    if(sock<0){
        perror("socket");
        return -1;
    }
    struct sockaddr_in server_addr;
    memset(&server_addr,0,sizeof(server_addr));
    server_addr.sin_family=AF_INET;
    server_addr.sin_port=htons(8009);
    inet_pton(AF_INET,SERVER_IP,&server_addr.sin_addr);
    if(connect(sock,(struct sockaddr*)&server_addr,sizeof(server_addr))<0){
        perror("connect");
        return -1;
    }
    json user;
    user["username"]=username;
    user["type"]="chat";
    user["message"]="NULL";
    std::string send_name=user.dump()+"\n";
    if(send(sock,send_name.c_str(),send_name.size(),0)<0){
        perror("send username");
        close(sock);
        return -1;
    }
    char ack[10];
    int n=recv(sock,ack,sizeof(ack)-1,0);
    if(n<=0){
        printf("服务器无响应\n");
        close(sock);
        return -1;
    }
    ack[n]='\0';
    if(strcmp(ack,"OK\n")!=0){
        printf("用户名无效或已被使用\n");
        close(sock);
        return -1;
    }
    return sock;
}
int main() {
    std::string username;
    int sock=-1;
    while (sock < 0) {
        // 1. 输入用户名并本地校验
        printf("请输入用户名（数字/字母/下划线，不超过8个字符）: ");
        std::getline(std::cin, username);
        while (username.empty() || username.length() > 8) {
            printf("长度不合法，请重新输入: ");
            std::getline(std::cin, username);
        }
        // 简单本地字符校验（可根据需要添加）
        bool ok = true;
        for (char c : username) {
            if (!isalnum(c) && c != '_') { ok = false; break; }
        }
        if (!ok) {
            printf("用户名只能包含字母、数字、下划线\n");
            continue;
        }

        // 2. 尝试连接并验证
        sock = connect_and_auth(username);
        if (sock < 0) {
            printf("验证失败，请重新输入用户名。\n");
        }
    }
    int clientfd=sock;
    printf("验证成功，开始聊天（输入 exit 退出）\n");

    // 启动接收线程
    pthread_t tid;
    pthread_create(&tid, NULL, recv_thread, (void*)(long)clientfd);
    pthread_detach(tid);

    // 主线程负责发送消息
    std::string line;
    while (1) {
        // 清空缓冲区并读取一行
       line.clear();
        std::getline(std::cin, line);
        // 去掉末尾换行符，但保留给服务器发送时加上换行
        size_t len =line.length();
        json user;
        user["type"]="chat";
        user["username"]=username;
        user["message"]="NULL";
        if (len > 0 && line[len-1] == '\n') line[len-1] = '\0';
        //退出
        if (line=="exit") {
            send(clientfd, user.dump().c_str(), user.dump().size(),0);
            break;
        }
        user["message"] = std::string(line);
        if(line[0]=='/'){
            int firstArgv=0;
            while(firstArgv<line.length()&&line[firstArgv]!=' ') firstArgv++;
            user["type"]=line.substr(1,firstArgv-1);
            while(firstArgv<line.length()&&line[firstArgv]==' ') firstArgv++;
            user["message"]=line.substr(firstArgv,line.length()-firstArgv);
            //std::cout<<user["message"]<<std::endl;
        }
        // 发送消息（加上换行作为协议分隔符）
        
        std::string msg=user.dump()+"\n";
        if (send(clientfd, msg.c_str(), msg.size(), 0) < 0) {
            perror("send");
            break;
        }
        printf("\r[%s]: %s\n", username.c_str(), line.c_str());
    }

    shutdown(clientfd, SHUT_RDWR);
    close(clientfd);
    return 0;
}