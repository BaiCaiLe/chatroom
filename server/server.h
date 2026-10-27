// server.h服务器主干的"总头文件"
// 这里做两件事：
//   1) 声明 server.cpp 里定义的那几个核心函数，供 server.cpp 之外的文件调用；
//   2) 把整个服务器都要用到的头文件集中 include 一次 —— 凡是 #include "server.h"
//      的文件，就自动拿到了 Connection、全局表、json、epoll、线程池等一切基础设施。
//
// 目前有 3 个文件包含它：server.cpp 自己定义这些函数
//command_handler.cpp  worker 里要调用 push_to_close_queue（踢连接/退出登录）并调用 handle_packet
//   net_send.cpp outbox 积压超限时要调用 push_to_close_queue
//
// 文件带 include guard（下面的 CHATROOM_SERVER_H）：被间接重复 include 时
// 只展开一次，不会重复声明/定义。以后往这里加变量定义或类定义也是安全的。
#ifndef CHATROOM_SERVER_H
#define CHATROOM_SERVER_H


//项目内部头文件
#include "common.h"// Connection / Room / RoomSession 结构体、BUFFER_SIZE、MAX_CLIENTS、TlsState
#include "globals.h" // 所有全局表（连接表、房间表、用户名表）和它们的锁、send_wakeup_fd
#include "client_manager.h"  // add_client：把新连接登记进表；is_valid_username 等工具
#include "room_manager.h"// 房间业务：进房/退房/建房/建房主、init_default_room
#include "command_handler.h"// handle_packet（worker 真正执行的入口）、init_commands（命令名 、 处理函数）
#include "net_send.h"// post_to_fd / post_to_uid（往 outbox 塞消息）、flush_outbox、FlushResult

// 系统头文件
#include <sys/epoll.h>          // epoll_create / epoll_ctl / epoll_wait、EPOLLIN / EPOLLOUT、struct epoll_event
#include <arpa/inet.h>          // listen socket 用到的 sockaddr_in / htons / inet_addr

//第三方 / 项目内的重头依赖
#include "json.hpp" // nlohmann/json：消息就是 JSON，一行一个
#include <iostream> 
#include <signal.h> 
#include <fcntl.h>
#include <vector>             
#include <ctime>               
#include <unistd.h>             
#include <errno.h>              
#include "database_manager.h"   // DatabaseHandler 单例：登录、房间位置、密码等数据库操作
#include "threadpool.h"         // ThreadPool：4 个 worker 线程，跑 handle_packet
#include "serialized_executor.h"// SerializedExecutor：在 ThreadPool 之上保证"同一用户消息按序执行"

// 下面是 server.cpp 里定义的函数声明。每个都标了"谁可以调用"，这是本项目最重要的
// 并发约定之一：违反它就会出现"两个线程同时玩同一个 socket / 同一张表"的竞态。

// 启动阶段的"系统调用失败就退出"：val < 0 时 perror(msg) 打印原因并 exit。
// 只在 main 启动阶段调用（socket / bind / listen / epoll_create / pipe / eventfd）。
// 运行期不要用：单条连接的错误如果走这里，一条坏连接就能把整个服务器带走。
void handle_error(int val, const char *msg) ;

// 信号处理函数：SIGINT / SIGTERM 的接收者。
// 由内核在收到信号时自动调用（哪个线程被挑中都有可能），业务代码不要直接调它。
// 它只做一件事：往自管道的写端 write 一个字节 'x'，把"要退出了"这个事实交给主循环。
// 之所以只写一个字节，是因为信号处理函数里只能调异步信号安全的函数（详解见 server.cpp）。
void signal_handler(int sig);

// 把 fd 设成非阻塞（O_NONBLOCK）。
// 调用者：任何线程（实际只在主线程 accept 之后、以及启动时给自管道两端调用）。
// 一遍只碰 fd 自己的标志位，不涉及共享数据，所以不需要加锁。
void set_nonblocking(int fd) ;

// 彻底清理一条连接：flush 残留消息 、 发/释放 SSL 、 移出房间 、 写回数据库
//从各张表（内存的表）里删记录 、 epoll 摘除 、 close(fd)。
// 只允许主IO线程调用：全服务器唯一真正 close 客户端 fd 的地方，业务线程永远不拿fd做事情
// 其他线程（worker）想关连接只能用下面的 push_to_close_queue 登记。
void cleanup_connection(int fd) ;

// 退出前把所有在线用户"当前所在房间"写回数据库，下次登录才能回到原来的房间。
// 只由主线程在退出流程里调用一次（那时 worker 已经停下来了）
// 保证服务器突然/有预谋的掉线、重启可以保证服务器当时状态存下来
void save_users();

// 登记"这条连接该关了"：给连接置 pending_close 标记，把 fd 放进关闭队列，
// 由主线程在下一轮循环开头真正执行 cleanup_connection。
// 任何线程都可以调用
// worker 踢旧连接、outbox 积压超限等场景因为不能直接操作fd，要把他们扔到这个“关闭队列”里。
// 它自己只做"加锁置标记 + 入队"两件事，不碰 socket，所以对 worker 是安全的。
void push_to_close_queue(int fd);

#endif
