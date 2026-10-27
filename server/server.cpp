// server.cpp 聊天室服务器的进程入口与"主反应堆"（reactor）
//采用Reactor模型，主线程+4个工作线程（工作线程数量可以改）
//  主线程（IO线程，这个mian里面的线程），有他唯一控制fd
//    accept、recv/SSL_read、send/SSL_write、close 全归它干。它的本体是一个
//    epoll 事件循环：epoll_wait 等事件 → 按 fd 的类型分派处理 → 回到 epoll_wait。
//    这种"一个线程 + 事件多路复用"的结构叫 reactor（反应堆）模式。
//
//  4 个 worker 线程（threadpool.h / threadpool.cpp）：只跑 handle_packet 里的
//    业务逻辑（校验参数、查数据库、组响应包）。它们不碰socket本体，但可以
//     通过队列，告诉主线程，对IO干什么
//    要发消息就调 post_to_fd / post_to_uid（net_send.cpp），
//     把消息追加到目标连接的 outbox 队列，再往 eventfd 写一次来唤醒主线程，由主线程统一写出去。
//
//  为什么要这么切：
//    1) 业务里藏着同步数据库调用（登录查用户、进房查成员……）。这些如果放在
//       主线程，一条慢 SQL 就把连接手法卡了；放进 worker 后，
//       主线程永远只做"拷数据、发数据"这类不会长期阻塞的事。
//    2) 让多个线程同时写同一个 socket，会让两条 JSON 的字节交错拼在一起，
//       收端直接解析失败；而"一个线程在写、另一个线程在 close"更是经典竞态
//       （写到一半 fd 被关，甚至被内核复用给新连接，数据就发错人了）。
//       把 socket 的读写权收归主线程一个线程，这类竞态从根上不存在。

// 二、一条消息的完整路径
//  入站（客户端 → 服务器）：
//    epoll_wait 报告某连接 fd 可读
//       read_and_dispatch：recv / SSL_read 读进 conn->recv_buffer（TCP传字节流的缓冲区）
//       按 '\n' 切成一条条完整消息（协议是 NDJSON：一行一个紧凑 JSON）
//       json::parse
//       未认证（uid == -1）交给 pool.enqueue 直接跑
//        已认证        交给 executor.submit(uid, ...)，保证同一用户的消息串行

//  出站（服务器 → 客户端）：
//    worker 里 post_to_fd：消息追加进 conn->outbox，再 wake_reactor() 写 eventfd
//       主线程的 epoll_wait 立刻返回
//       flush_pending_writes → flush_outbox 真正写 socket
//       如果内核发送缓冲区满了（EAGAIN），refresh_write_interest 给这个连接
//        加上 EPOLLOUT 关注位，等可写事件来了再继续写，写空后把 EPOLLOUT 摘掉
//  关闭：
//    worker 想让某条连接断开（重复登录踢掉旧连接、outbox 积压超过 1MB……）时
//    不能自己 close，只能 push_to_close_queue(fd)：置位 pending_close，并把 fd
//    塞进 closed_fds 队列。主线程每轮循环开头排空这个队列，真正执行
//    cleanup_connection。
//    主线程自己发现的问题（读到 EOF、读出错、心跳超时、TLS 握手失败）则直接
//    调 cleanup_connection，不用绕队列。

// 三、epoll 里同时监听的 5 类 fd（主循环靠 fd 的数值区分是谁）

//    plain_listen_fd  明文监听口 127.0.0.1:8009  可读 = 有新连接要 accept
//    tls_listen_fd    TLS 监听口 0.0.0.0:9443    可读 = 有新连接要 accept
//    sig_pipe[0]      自管道读端                 可读 = 收到了 SIGINT / SIGTERM
//    send_wakeup_fd   eventfd                    可读 = worker 刚往某个 outbox 塞了消息
//    客户端 fd 普通用户 可读 = 有数据或对端关闭；可写（仅按需注册时）= 发送缓冲区腾出来了
// 四、本项目没有设置 EPOLLET，默认就是 LT

//  只要"可读/可写"这个条件还成立，每次 epoll_wait 都会继续报告它。
//  由此带来三条必须遵守的规则：
//    1 读事件要读到 EAGAIN（没数据了）才算处理完，否则下一轮还会重复报告。
//       （read_and_dispatch 就是这么循环的；主循环读 eventfd / 自管道也是读到空为止。）
//    2 EPOLLOUT 不能一直注册着。socket 的发送缓冲区大部分时候都是空的、随时可写，
//       如果一直挂着 EPOLLOUT，epoll_wait 会立刻返回、返回、返回……CPU 直接 100% 空转。
//       所以只有在"确实还有东西要写"时才临时注册，写空立刻摘掉
//       —— 这就是 refresh_write_interest 的职责。
//    3 eventfd / pipe 这种计数器型 fd，必须读到读不出来为止，否则一直"可读"。
//
// 五、本文件的函数索引

//    handle_error            启动阶段某个系统调用失败 → 打印原因并退出
//    signal_handler          信号处理函数：只往自管道写一个字节 'x'（详解见下）
//    set_nonblocking         给 fd 加上 O_NONBLOCK
//    make_listener           创建一个监听 socket
//    cleanup_connection      彻底清理一条连接（唯一真正 close 客户端 fd 的地方）
//    refresh_write_interest  按需给连接增/删 EPOLLOUT 关注位
//    flush_pending_writes    eventfd 唤醒后，把所有有积压的连接写一遍
//    read_and_dispatch       读空一个连接、按行切包、派发给线程池
//    main                    初始化一切 + 主循环
//    save_users              退出前把在线用户所在房间写回数据库
//    push_to_close_queue     登记"这个连接该关了"（任意线程都能调）


#include "server.h"
#include "protocol.h"
#include "tls.h"

#include <sys/eventfd.h>
#include <cstdint>

using json = nlohmann::json;

// 一次 epoll_wait 最多取 1024 个就绪事件，剩下的下一轮再取，可根据服务器人数调整
#define MAX_EVENTS 1024

// 单个连接"还没凑成一行"的接收缓冲上限。
// 正常一行消息不到 1KB，这里给 64KB 已经极宽松；防止用户恶意发送大量消息
// 若攒到这个量还没出现 '\n'，只能是恶意或故障客户端在灌数据
// 超限时的处理：回一条 FORMAT_INVALID 然后断开，见 read_and_dispatch。
static const size_t MAX_RECV_BUFFER_BYTES = 64 * 1024;

// 心跳阈值（秒），都用在主循环的心跳扫描里。
// 已认证连接：客户端每 30 秒 ping 一次（ClientCore::startHeartbeat），
//   这里取 3 倍余量 —— 客户端偶尔晚到一两次 ping 也不会把活人误杀；
//   真正掉线的连接最迟 90 秒也会被回收，占用的名额不会一直挂着。
// 未认证连接：从接入那一刻起算的硬期限，且不随收包续命，
// 用来回收"连上不说话"的连接和卡死在握手里的 TLS 连接，防止它们长期占名额。
static const int AUTH_IDLE_TIMEOUT_SEC = 90;
static const int UNAUTH_TIMEOUT_SEC    = 10;

// epoll 实例的 fd。定义成模块级变量而不是 main 的局部变量：
// cleanup_connection / refresh_write_interest 等函数也要用它。
int epoll_fd;

// 启动阶段的"失败就退出"工具。
// val < 0 表示系统调用失败：perror 把 errno 翻成人话打印出来，然后 exit(EXIT_FAILURE)。
// 只用于启动期（socket / bind / listen / epoll_create / pipe / eventfd），
// 这些步骤任何一步失败，服务器就算起来了也是坏的，早退早发现。
// 运行期单条连接的错误不走这里 —— 那会用一条坏连接拖垮整个服务。
// 主循环里的错误一律是"打日志 + cleanup_connection 关这一条连接"。
void handle_error(int val, const char *msg) {
    if (val < 0) {
        perror(msg);
        exit(EXIT_FAILURE);
    }
}

// 退出信号：为什么收到 SIGINT/SIGTERM 不直接退出，而是往管道里写一个 'x'
// 背景：Ctrl+C 发 SIGINT，kill / systemctl stop 默认发 SIGTERM。
// 这两个信号的默认动作是立刻终止进程，一行清理代码都不跑：
//   在线用户的房间位置还没来得及写回数据库，下次登录就从大厅开始了；
//   4 个 worker 可能正拿着指针跑任务，进程"啪"一下没了，数据库操作也断在半路。
// 所以要用 signal() 接管这两个信号，做"优雅退出"。
//
// 但信号处理函数里不能干正事，最多只能写一两个字节，原因有三个：
//   1) 处理函数可能在任何一个线程的任何一条指令处被插入执行。
//      被中断的线程此刻可能正持着 conn_map_mtx / rooms_mtx 之类的锁。
//      如果处理函数里也去拿这些锁（比如调 save_users），
//      ——同一线程对 std::mutex 重复加锁 = 自己把自己锁死；
//      ——对 shared_mutex 重复加读锁是未定义行为，同样可能死锁。
//   2) 处理函数里只能安全调用"异步信号安全"（async-signal-safe）的函数。
//      printf / malloc / free / C++ 的 iostream / std::string 都不在这个名单里：
//      如果被中断那一刻，另一个线程正持有堆或 stdio 的内部锁，
//      这里再 malloc / printf 就会死锁；更糟的是内部数据结构可能只改了一半，
//      此时介入会造成内存损坏或崩溃。很多程序就是"在信号处理函数里 printf"
//      而随机卡死的。
//   3) 更不能在处理函数里调 exit()：exit 会触发静态对象析构，而此刻 4 个 worker
//      还在跑、还持有指针，也不会去 join 它们，属于典型的资源竞态。
//      （当时 TSan 报的 signal-unsafe 就是在说这件事。）
//
// 于是用经典的 self-pipe trick（自管道技巧）：
//  1 处理函数收到信号后只做一件事：往管道的写端 write 一个字节 'x'。
//     write 是异步信号安全的，而且"要么写进去、要么立刻失败"，不可能死锁。
//  2 管道的读端早就注册进了 epoll，所以主线程的 epoll_wait 会立刻返回。
//  3 主循环把 'x' 读掉、看到"有人要求退出"，然后自己按正常顺序收尾：
//     等 worker 干完手里的活、保存用户状态、关监听 fd、退出循环。
//   真正的工作全部由主线程在"正常上下文"里完成：没有别人意外持锁，也没有并发方在跑，一切都在掌控之中。

// 细节：
//   1 管道两端都必须设成非阻塞（main 里调用 set_nonblocking）：
//     写端非阻塞 —— 万一管道满了（读端没读、攒够 64KB），write 不会把处理函数
//                   卡住，而是直接失败返回 EAGAIN；丢一个字节没关系，
//                   只要有一个字节就足以唤醒主循环。
//     读端非阻塞 —— 主循环用 while (read(...) > 0) {} 把管道读空，
//                   没有非阻塞的话，读完之后会永远卡在 read 上。
//   2 信号是发给"进程"的，内核可能挑任意一个线程来执行处理函数。
//     不管挑中谁，效果都一样：写进同一个管道，然后主线程醒来。
//     也正因为如此，处理函数里不能假设"我在主线程"，更不能碰主线程的数据结构。
//   3 epoll_wait 是少数几个"即使设了 SA_RESTART 也照样返回 EINTR"的调用之一
//     （见 man 7 signal 的"Interruption of system calls"列表）。所以信号落在主线程时
//     epoll_wait 会返回 -1 / EINTR，主循环对此直接 continue
//     下一轮马上就因为管道可读而醒来，不会白等。
//   4 glibc 的 signal() 是 BSD 语义：处理函数装一次就一直有效（不用每次重新注册），
//     并且自动带 SA_RESTART。连按两次 Ctrl+C 也只是多写一个 'x'，没有任何副作用。
//   5 SIGKILL（kill -9）无法被捕获，这套机制管不了；systemd 在 stop 超时
//     （默认 TimeoutStopSec=90 秒）后会用它兜底强杀。
//   6 小瑕疵：处理函数没有保存/恢复 errno。write 成功时不动 errno，
//     只有写失败（管道满 EAGAIN）时才可能覆盖被中断线程的 errno。
//     处理函数会直接忽略信号 —— 启动那一瞬间按 Ctrl+C 可能"按了没反应"。

//进程管道通讯
static int sig_pipe[2] = {-1, -1};   // [0] = 读端（注册进 epoll）  [1] = 写端（处理函数里写）

// 信号处理函数：只写 1 个字节，别的什么都不做（原因见上面那一大段）。
// 参数 sig 用不上：SIGINT 和 SIGTERM 的处理方式完全一样。
void signal_handler(int sig) {
    (void)sig;
    if (sig_pipe[1] >= 0) {                      // 管道还没建好（启动极早期）就忽略
        ssize_t r = write(sig_pipe[1], "x", 1);  // 异步信号安全，只会成功或立刻失败
        (void)r;                                  // 返回值和 errno 都无所谓，丢弃即可
    }
}

// 把 fd 设成非阻塞（O_NONBLOCK）。
// 本服务器是一个线程服务所有连接，任何一次阻塞等待都会让其他所有连接跟着停摆。
// 而且本文件里两个循环都靠读到 EAGAIN 为止来收手：
//   1 read_and_dispatch 里 while 循环反复 recv / SSL_read 直到 EAGAIN；
//     如果是阻塞 fd，这个"探一探还有没有更多数据"的 recv 会一直挂住；
//   2 主循环读 eventfd / 读自管道也是 while (read(...) > 0) {} 读到空为止。
// 只有非阻塞，这些"读空为止"的写法才能收敛。
// 另外，即使 epoll 报告了可读，也不保证这次 read 一定有数据
// （比如 TLS 记录只到了一半），非阻塞是必需的保险。

// 实现：先 F_GETFL 取出原有标志位，把 O_NONBLOCK "或"进去再 F_SETFL 写回 ——
// 直接 F_SETFL 一个 O_NONBLOCK 会把原来的标志位一起冲掉。
// 失败不做处理：调用它时 fd 都是刚创建或刚 accept 的，实际不会失败。
void set_nonblocking(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) {
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
}

// 两个监听口：
//   9443 —— 原生 TLS（OpenSSL），客户端的正式入口。绑 0.0.0.0，公网可达。
//           全程加密，密码和聊天内容不会以明文出现在网络上。
//   8009 —— 明文口，只绑 127.0.0.1：只有本机进程连得上
//           用途：本机冒烟测试脚本直连（省掉 TLS 握手，测业务逻辑更快），
//           以及 stunnel 这类本地 TLS 网关回连。
// 本机验证更方便
// static：只在本文件内可见（内部链接），不会和别的编译单元里的同名变量打架。
static const int PLAIN_PORT = 8009;
static const int TLS_PORT   = 9443;
static int plain_listen_fd = -1;   // 主循环靠这两个 fd 判断"这是监听口的事件，要 accept"
static int tls_listen_fd = -1;

// 创建一个监听 socket 并开始 listen。
// 监听 socket 不负责收发聊天数据，它只负责"接收新连接"：客户端发起连接、内核把
// 三次握手做完的连接放进它的 accept 队列，于是它变成"可读"，accept 就能取出一个 fd。
//模板化的操作，创建网络服务器永远都是这几个步骤
static int make_listener(int port, const char *bind_addr) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);   // IPv4 + TCP；还没 bind，只是个"空壳"
    handle_error(fd, "socket");

    // SO_REUSEADDR：允许在端口还处于 TIME_WAIT 状态时重新 bind
    // 没有它，重启服务器可能直接报 "bind: Address already in use"
    int opt = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));             // sin_zero 填充字段清零
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);                // 端口要用网络字节序（大端）
    addr.sin_addr.s_addr = inet_addr(bind_addr);// 字符串IP转32位网络字节序地址

    handle_error(bind(fd, (struct sockaddr*)&addr, sizeof(addr)), "bind");//绑定端口
    handle_error(listen(fd, 5), "listen");// 开始监听；5 是 backlog

    // 监听 fd 本身也设成非阻塞：accept 取不到连接时返回 EAGAIN，而不是把主线程挂住。
    // 本项目主循环每轮都会马上 accept、几乎不可能空等，但一个主线程负责所有连接的模型中
    // 任何一处潜在阻塞都值得消除 —— 主线程一卡，全体连接跟着停。
    set_nonblocking(fd);
    return fd;
}

// 监听 fd 是非阻塞的
// accept 在没有连接可取时返回 -1 / EAGAIN，所以主循环里对 EAGAIN 要静默跳过，
// 那是"报告可读之后连接又被抢走/消失"的正常现象，不是错误。
// 其他 errno（EMFILE 进程 fd 用光、ECONNABORTED 等）才值得打一行日志。
// 不管哪种，都直接 continue：水平触发下如果问题还在，下一轮还会报可读，不会漏连接。
// cleanup_connection —— 清理一条连接（全服务器唯一真正 close 客户端 fd 的地方）
//主线程自己发现问题（读到 EOF / 读出错 / 心跳超时 / TLS 握手失败）直接调用即可
// 多线程都直接 close 客户端 fd，是这类服务器最容易踩的坑：A 线程在 close 的同一刻，
// B 线程可能正在 send 同一个 fd；甚至 close 之后 fd 号立刻被内核复用给新连接，
// 那之后所有"按 fd 号"的操作都会作用到别人头上。收敛到主线程执行，问题就不存在。

// 同一个 fd 可能被多个 worker 各自判定要关，关闭队列里也可能有它的好几条记录；
// 第二次进来时表里已经没它了，必须什么都不做。若是傻乎乎地再 close 一次，
// 那个 fd 号可能已经被内核分配给了全新连接 —— 等于误杀别人。

// 清理步骤（顺序是有讲究的，每一步的原因都写在下面）：
//   1. 共享锁里取出连接对象，以及 uid / room_id 快照
//   2. flush_outbox：尽力把还没发出去的消息发完，再发 TLS close_notify、释放 SSL*
//   3. 判断是否已被同一 uid 的新连接顶替（重复登录时会出现）
//   4. 没被顶替：把它从房间的在线成员里移除，房间空了就顺手释放内存
//   5. 没被顶替：把它最后所在的房间写回数据库
//   6. 独占锁里把本 fd 的相关记录从各张表里删掉
//   7. epoll_ctl DEL + close(fd)

// 全文件统一的加锁顺序：rooms_mtx → 单个房间的 mtx → roomNameToId_mtx，再轮到
// conn_map_mtx。到处都按同一个顺序拿锁，才不会有“A 等 B、B 等 A”的死锁。
void cleanup_connection(int fd) {
    int uid = -1;
    int room_id = -1;
    std::shared_ptr<Connection> dying;
    {
        // 共享锁：这里只是"查表 + 拷一份指针"，不改容器，多个线程可以同时读。
        // 拷贝出来，之后把连接从表里 erase
        // 只要手里还攥着这份拷贝，Connection 对象就不会被销毁；
        // 此刻若还有别的worker 也握着同一份拷贝，大家都不悬垂 —— 对象活到最后一个 owner 放手为止。
        std::shared_lock<std::shared_mutex> map_lock(conn_map_mtx);
        auto it = fd_to_connections.find(fd);
        if (it == fd_to_connections.end() || !it->second) return;   // 已清理过 / 压根没建过：什么都不做
        dying = it->second;
        // uid / current_room_id 都是由 worker 在 conn_map_mtx 独占锁里写的
        // （登录、进房、退房……），所以这里持共享锁读到的是一致快照。
        uid = dying->uid;
        room_id = dying->current_room_id;
    }
    // 尽力把 outbox 里剩下的消息写出去再关。
    // 心跳超时、重复登录踢旧连接这类路径，都是"先往 outbox 塞一句告别消息，再立刻
    // 调用本函数"——不 flush 的话，客户端永远收不到那句"连接超时，请重新连接"。
    // flush_outbox 内部自己拿锁（conn_map 共享锁 + outbox 锁），所以这里必须处在
    // 无锁状态；非阻塞 send/SSL_write，写不完就算了 —— 走到这里往往说明对端已经
    // 不在了，能写多少算多少。
    // 例外：TLS 还在握手阶段（tls_state != READY）时 flush_outbox 会直接返回
    // DRAINED 而什么都不写，因为握手没完成不能 SSL_write。
    FlushResult flushed = flush_outbox(fd);

    // SSL* 必须在最后一次 flush 之后才释放
    // （flush 走的就是 SSL_write，用的是这个SSL*）
    // SSL_free 不会关底层 fd —— fd 的生命周期仍归本函数末尾的 close。
    // close_notify 只在数据排空后才发：它表示"我这边的数据发完了"。
    // outbox 还有积压就说明对端根本收不动了，这时候发 close_notify 既在说谎，
    // 发送缓冲区满的情况下也挤不进去，不如直接断 —— 让对端看到的是"异常断连"，
    // 语义上也更诚实。tls_shutdown 内部是非阻塞、不重试的（见 tls.cpp）。
    if (dying->ssl) {
        if (flushed == FlushResult::DRAINED) tls_shutdown(dying->ssl);
        tls_free(dying->ssl);
        dying->ssl = nullptr;   // 置空：之后任何代码再看到这个连接，都会把它当明文连接处理，而不是去解引用野指针
    }

    // 顶号检查（重复登录场景，只可能发生在 worker 那边踢旧连接的时候）：
    //   用户 A 在旧连接上，又用同一个账号从新地方登录。登录命令里会先
    //   push_to_close_queue(旧 fd)，然后把 uid_to_fd[uid] 改成新 fd。
    //   而旧 fd 的清理是延后到主线程排空关闭队列时才做的 —— 那时候 uid 已经指向
    //   新 fd 了。若这里不检查，就会：
    //     · 把 A 从房间在线成员里移除 —— 可是新连接刚刚才进房，
    //       于是 A 明明在线、却不在任何房间的名单里（房间对其他人少显示一个人）；
    //     · 用旧连接的 room_id 覆盖数据库 —— 新连接的房间才是对的。
    //   所以下面这些"动房间、写数据库"的步骤，只在没被顶替时才做；
    //   fd 自己的记录（第 6 步）无论如何都要删。
    bool superseded = false;
    if (uid != -1) {
        std::shared_lock<std::shared_mutex> map_lock(conn_map_mtx);
        auto it = uid_to_fd.find(uid);
        superseded = (it != uid_to_fd.end() && it->second != fd);
    }

    // 从所在房间的在线成员中移除。
    // 拿 rooms_mtx 的独占锁：会修改 rooms 里某个房间的成员集合，而其他线程在
    // 共享锁下遍历房间（列房间、广播……），不加锁直接改就是数据竞争。
    if (!superseded && room_id >= 0) {
        // 临界区前再复查一次顶替状态：从上面那次检查到这里之间，新连接有可能刚好
        // 完成了登录注册。这里再查一遍，把"误删新成员"的时间窗口压到最小。
        // （注意：这只是压缩窗口，并没有彻底消除 —— 检查和下面真正删成员之间
        //   仍然有一小段空隙，真正的根治需要用同一把锁把两步包起来。）
        {
            std::shared_lock<std::shared_mutex> map_lock(conn_map_mtx);
            auto it = uid_to_fd.find(uid);
            superseded = (it != uid_to_fd.end() && it->second != fd);
        }
    }
    if (!superseded && room_id >= 0) {
        std::unique_lock<std::shared_mutex> rooms_lock(rooms_mtx);   // 独占：下面可能要 remove 整个房间
        // C++17 的 node handle：把房间节点从 map 里"摘下来"但不销毁，
        // 销毁推迟到房间自身的锁退场之后。
        // 为什么要这么绕：erase 会析构 RoomSession，而 RoomSession 里有一把 shared_mutex。
        // 如果直接 erase，就会在"还持有房间锁"的状态下销毁这把锁 ——
        // 随后 room_lock 析构时对一块已释放的内存解锁会出错，
        // 所以用 extract 把节点搬到一个独立的句柄里，
        // 内层作用域先结束（房间锁放掉），句柄最后才析构，锁对象始终活着。
        std::unordered_map<int, RoomSession>::node_type dead_room;
        {
            auto rooms_it = rooms.find(room_id);
            if (rooms_it != rooms.end()) {
                // 每个房间自己有一把锁：房间内部成员的增删互斥，其他房间不受影响
                std::unique_lock<std::shared_mutex> room_lock(rooms_it->second.mtx);
                if (rooms_it->second.online_members_uid.find(uid) != rooms_it->second.online_members_uid.end()) {
                    rooms_it->second.online_members_uid.erase(uid);
                    // 最后一个人走了，而且这不是大厅 → 房间解散。
                    // 大厅（defaultRoomId = 1）是所有人默认待的地方，永远不能删。
                    if (rooms_it->second.online_members_uid.empty() && room_id != defaultRoomId) {
                        // 只摘除、不销毁：原因见上面 dead_room 的说明
                        dead_room = rooms.extract(rooms_it);
                    }
                }
            }
        }   // room_lock 在这里放锁，RoomSession 仍然活在 dead_room 句柄里

        if (dead_room) {
            // 此时房间已经从 rooms 里摘掉，别的线程再也查不到它，
            // 所以可以放心地同步清掉"名字 → 房间号"的反查表，保持两边一致。
            std::unique_lock<std::shared_mutex> name_lock(roomNameToId_mtx);
            auto name_it = roomNameToId.find(dead_room.mapped().name);
            if (name_it != roomNameToId.end()) roomNameToId.erase(name_it);
            std::cout << "房间 " << room_id << " 不占用内存" << std::endl;
        }
    }   // dead_room 在这里析构：房间的锁已经没人持有，销毁它才安全

    // 把用户最后所在的房间写回数据库，下次登录就能回到原来的房间。
    // 这是主线程上的同步数据库调用：执行期间整个 reactor 是停摆的。
    // 放在这里（而不是第 6 步的独占锁里）是为了别在持连接表独占锁的时候去等数据库；
    // 代价：这一小段时间所有连接的收发都会被拖住。
    if (!superseded && uid != -1) {
        DatabaseHandler::getInstance().updateUserRoom(uid, room_id);
    }

    //6：从连接表里删记录（独占锁）
    // 独占锁的意义：下面要改四张 unordered_map 的结构（erase 会挪动节点），
    // 而 worker 随时可能持共享锁在查表 / 拷 shared_ptr，必须互斥。
    {
        std::unique_lock<std::shared_mutex> map_lock(conn_map_mtx);
        // 以 fd 为键的两张表只属于本连接，直接删。
        // （这里只是从表里拿走 shared_ptr，Connection 对象要等最后一个引用消失才析构 ——
        //  如果还有 worker 手里攥着拷贝，对象会继续活着，它手里的数据依然有效。）
        fd_to_uid.erase(fd);
        fd_to_connections.erase(fd);
        if (uid != -1) {
            // 以 uid 为键的表要先确认归属再删：同一 uid 可能已经被新连接占用（重复登录）
            // 之前的写法是在锁外查一次、再进锁删，中间留了一条缝
            // 新连接刚注册好就被这里误删，worker 拿到的是空指针/悬垂指针。
            // 所以查和删必须放在同一个临界区里做。
            bool still_mine = false;
            auto uid_it = uid_to_fd.find(uid);
            if (uid_it != uid_to_fd.end() && uid_it->second == fd) {
                still_mine = true;
                uid_to_fd.erase(uid_it);
            }
            if (still_mine) {
                // uid_to_connections 要和 uid_to_fd 同进退：uid 已经不属于本 fd 时，
                // 这张表里存的是新连接的指针，绝对不能删。
                auto conn_it = uid_to_connections.find(uid);
                if (conn_it != uid_to_connections.end()) {
                    uid_to_connections.erase(conn_it);
                }
            }
        }
    }

    // 7：从 epoll 摘掉并 close
    // 顺序很关键：必须在上面"从表里删干净"之后再 close。
    // 因为 fd 一关，这个号码立刻可以被内核分给下一条新连接；如果先 close 再删表，
    // 中间这一瞬间按这个号码操作，就可能删掉/命中别人的记录。
    epoll_ctl(epoll_fd, EPOLL_CTL_DEL, fd, NULL);
    close(fd);
    printf("连接 fd=%d 已清理\n", fd);
}


// refresh_write_interest —— 按需给连接加/摘 EPOLLOUT 关注位
// 本项目采用水平触发LT，只要"可以写"这个条件成立，每次 epoll_wait 都会报告 EPOLLOUT
// 而 TCP socket 的发送缓冲区绝大多数时候都是空的、随时可写 —— 这就意味着：
// 一旦把 EPOLLOUT 挂上又不摘，epoll_wait 会每次都立刻返回这个事件，
// 主循环空转，CPU 直接跑满。所以 EPOLLOUT 只能按需挂、写完立刻摘，
// 这个函数就是唯一的开关。
//
// 以下为用到EPOLLOUT的情况
//   1 TLS 握手还没完成，SSL_accept 返回 WANT_WRITE（握手包也走 socket 写）
//   2 TLS 读路径上 SSL_read 返回 WANT_WRITE（极少见：处理某些需要回写的
//      控制消息时，比如对端发来 TLS 1.3 的 KeyUpdate 要求我们也更新密钥）
//   3 outbox 里还压着没发完的数据（上一次写遇到了 EAGAIN）

// 唯一的例外是 tls_want_read：SSL_write 返回了"我要先读点东西才能继续写"
// （TLS 1.3 握手后半段的典型状态）。这时候 socket 本身是"可写"的，
// 挂上 EPOLLOUT 会立刻不停触发、却什么都写不出去 —— 纯粹空转。
// 这时正确的做法是不挂 EPOLLOUT，只等 EPOLLIN：等读到数据后，
// 调用方会再调一次本函数，那时 tls_want_read 已经被清掉，EPOLLOUT 自然就挂上了。

// 只有主线程调用它，也只改主线程独占的字段（write_interest / tls_want_*），
// 所以不需要加锁。outbox_bytes 是 atomic，用 relaxed 读就够：
// 这里拿到的是"某一瞬间的水位"，就算读到的值稍旧，wake_reactor 的 eventfd
// 唤醒也一定会让主线程再走一遍 flush + refresh，不会漏掉。
static void refresh_write_interest(Connection &conn) {
    bool want = conn.tls_want_write ||
                (conn.outbox_bytes.load(std::memory_order_relaxed) > 0 && !conn.tls_want_read);
    if (conn.write_interest == want) return;   // 状态没变就不碰内核，省一次系统调用

    // EPOLL_CTL_MOD 是"整组替换"而不是"追加"：所以 EPOLLIN 必须一起写上，
    // 否则就把读事件给弄丢了。
    struct epoll_event ev;
    ev.events = EPOLLIN | (want ? EPOLLOUT : 0);
    ev.data.fd = conn.fd;
    if (epoll_ctl(epoll_fd, EPOLL_CTL_MOD, conn.fd, &ev) < 0) {
        perror("epoll_ctl MOD");
        return;   // 缓存不更新，下次再试
    }
    conn.write_interest = want;   // 记住当前状态，下次才能判断"要不要真的去改"
}

// flush_pending_writes  把所有有积压的连接挨个写一遍
// 什么时候跑：只有收到 eventfd 唤醒时（也就是确实有 worker 刚往 outbox 里塞过东西），
// 不是每轮循环都跑。所以不必担心"每 1 秒的 epoll 超时都要扫一遍全表"。

// 做法分两段，中间一定不持锁：
//   第一段（持 conn_map 共享锁）：把"有积压、且没在关闭流程里"的连接
//        shared_ptr 拷进一个局部 vector。持锁期间只做查表和拷指针，很快。
//   第二段（完全不持锁）：逐个 flush。
//
// 不能就在共享锁里 flush：flush_outbox 内部又要拿 conn_map 共享锁。
// shared_mutex 不允许同一线程重复加读锁（标准里是未定义行为，pthread 实现上
// 可能和正在等写锁的线程互相卡死），所以必须先把名单拷出来、放开锁再干。
// 且写 socket 本来就是可能耗时的操作，不该占着容器锁做。
static void flush_pending_writes() {
    std::vector<std::shared_ptr<Connection>> pending;
    {
        std::shared_lock<std::shared_mutex> map_lock(conn_map_mtx);
        pending.reserve(fd_to_connections.size());
        for (auto &pair : fd_to_connections) {
            if (!pair.second || pair.second->pending_close) continue;     // 已在关闭流程里，交给 cleanup 处理
            if (pair.second->outbox_bytes.load(std::memory_order_relaxed) == 0) continue;   // 没积压
            // 拷的是 shared_ptr：等会儿放开锁，连接有可能被 cleanup 从表里 erase，
            // 但只要 vector 里还攥着这份拷贝，对象就活着，flush 不会踩空。
            pending.push_back(pair.second);
        }
    }

    for (auto &conn : pending) {
        FlushResult r = flush_outbox(conn->fd);
        if (r == FlushResult::ERROR) {
            // 对端已经坏了（EPIPE / ECONNRESET / TLS 致命错误）。
            // 这里只登记、不当场 cleanup：让"所有关闭动作都由主循环开头那一处统一执行"，
            // 避免 flush 过程中重入 cleanup（cleanup 里还会再 flush 一次），逻辑更简单。
            push_to_close_queue(conn->fd);
            continue;
        }
        // 写空（DRAINED）就摘掉 EPOLLOUT；写不完（PENDING）就挂上等可写
        refresh_write_interest(*conn);
    }
}

// ============================================================================
// read_and_dispatch —— 读空一条连接，按行切包，交给线程池
// ============================================================================
// 只由主线程调用。返回值是一个约定：
//   true  —— 连接还活着，调用方可以继续对它做别的事（比如刷新 EPOLLOUT）
//   false —— 这条连接已经在函数内部被 cleanup_connection 清理掉了，
//            调用方**必须立刻停手**，不能再碰 conn，也不能再让它触发事件
// （因为 fd 可能已经被关掉、甚至被复用，继续操作就是踩别人的内存/连接。）
//
// 为什么是"循环读到没有为止"：
//   水平触发下，一次事件只保证"至少有一个字节可读"，不保证一次 recv 就能读干净。
//   而且对 TLS 来说，OpenSSL 解密是**按整条记录**来的：一条 4KB 的 TLS 记录
//   解密后，SSL_read 完全可能只还给你 1023 字节（缓冲区装不下），剩下 3KB
//   停在 OpenSSL 自己的内部缓冲区里（SSL_pending() > 0），
//   这时候内核 socket 缓冲区已经是空的 —— epoll 不会再报 EPOLLIN。
//   如果每次事件只读一次，这几 KB 就会"卡"在 OpenSSL 里，直到客户端再发新数据
//   才被顺带读出来 —— 表现就是消息延迟、甚至像丢了一样。
//   所以必须一直读到 EAGAIN / WANT_READ 为止：那才说明"内核和 OpenSSL 都空了"。
//
// 为什么一次最多读 256KB（MAX_BYTES_PER_WAKEUP）：
//   防止某条狂发数据的连接把主循环死死占住 —— 如果不设上限，一个不停塞数据的
//   客户端可以让这个 while 永远转下去，其他所有连接都得不到服务（饿死）。
//   读够 256KB 就先让出来，因为水平触发，剩下的数据下一轮 epoll_wait 还会再报，
//   轮转几圈就都读完了 —— 用"公平"换来整体不被单条连接拖垮。
static bool read_and_dispatch(int fd, const std::shared_ptr<Connection> &conn,
                              ThreadPool &pool, SerializedExecutor &executor) {
    char buffer[BUFFER_SIZE];   // 每次从内核/OpenSSL 读到栈上的中转站（BUFFER_SIZE = 1024）
    const size_t MAX_BYTES_PER_WAKEUP = 256 * 1024;   // 单次事件最多处理 256KB，防饿死
    size_t total = 0;

    while (total < MAX_BYTES_PER_WAKEUP) {
        ssize_t n = 0;

        if (!conn->ssl) {
            // ---- 明文连接（8009 口）：普通 recv ----
            // 长度传 sizeof(buffer) - 1：留一个字节给 '\0'。其实本项目用不上
            // （追加是按长度来的，不靠 NUL 结尾），照经典写法留的，无害。
            n = ::recv(fd, buffer, sizeof(buffer) - 1, 0);
            if (n < 0) {
                if (errno == EINTR) continue;      // 被信号打断：不是错误，重读一次
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;   // 读干净了，收工
                printf("fd=%d 读错误：%s\n", fd, strerror(errno));
                cleanup_connection(fd);
                return false;                      // 连接已清理，调用方必须停手
            }
            if (n == 0) {
                // recv 返回 0 = 对端发了 FIN（正常关闭）。这里不区分"优雅退出"和
                // "异常断开"，统一按断开处理，该保存的房间位置照常保存。
                printf("fd=%d 对端关闭连接\n", fd);
                cleanup_connection(fd);
                return false;
            }
        } else {
            // ---- TLS 连接（9443 口）：走 SSL_read ----
            bool want_write = false;
            std::string read_err;
            // 这次读本身就是"可读到了"的回应：写侧等可读的标记可以清了。
            // （tls_want_read 是 SSL_write 之前留下的"我要先读才能继续写"，
            //   既然现在真的读到了，就该让它失效，否则 EPOLLOUT 会一直被压着不挂。）
            conn->tls_want_read = false;
            TlsIoResult r = tls_read(conn->ssl, buffer, sizeof(buffer) - 1, n, want_write, read_err);
            if (r == TlsIoResult::RETRY) {
                // 暂时读不出东西：可能是内核没数据了（want_write=false），
                // 也可能是 OpenSSL 需要先写点东西才能继续（want_write=true）。
                // 这个标记决定 refresh_write_interest 要不要挂 EPOLLOUT；
                // 设完就 break —— 等对应的事件来了再继续。
                conn->tls_want_write = want_write;
                break;
            }
            if (r == TlsIoResult::CLOSED) {
                // 对端发了 close_notify，或者没发 close_notify 就直接断了 TCP
                // （OpenSSL 3 把后者报成 unexpected eof，tls.cpp 已经把它归到 CLOSED）。
                printf("fd=%d 对端关闭 TLS 连接\n", fd);
                cleanup_connection(fd);
                return false;
            }
            if (r == TlsIoResult::ERROR) {
                // 真·TLS 错误：证书、协议版本、MAC 校验失败……这条连接没救了
                printf("fd=%d TLS 读错误：%s\n", fd, read_err.c_str());
                cleanup_connection(fd);
                return false;
            }
        }

        // 走到这里说明本次读到了 n (>0) 个字节（两个分支都已经把 0 / 负数处理掉了）
        total += static_cast<size_t>(n);
        conn->recv_buffer.append(buffer, static_cast<size_t>(n));

        // 防御：缓冲区攒到上限还没切出任何一行，说明对端在灌数据，不是在发消息。
        // 这种连接不能留 —— 它每收一次数据都在刷新 last_ping，心跳超时永远轮不到它，
        // 缓冲区可以一路涨到把内存吃光。回一句格式错误（明确告诉对方为什么断），
        // 然后按正常流程清理（清理时会尽力把这句话发出去）。
        if (conn->recv_buffer.size() > MAX_RECV_BUFFER_BYTES) {
            printf("fd=%d 单行数据超过 %zu 字节仍无换行，判定为异常客户端，断开\n",
                   fd, MAX_RECV_BUFFER_BYTES);
            sys_event_fd(fd, errc::FORMAT_INVALID, "单条消息过长");
            cleanup_connection(fd);
            return false;
        }

        // 收到任何**入站数据**都算心跳（不只是 "ping" 命令）：发消息、进房间、
        // 点任何按钮都会顺带续命，只有真正"什么都不干"的客户端才需要靠 ping 保活。
        conn->last_ping = time(NULL);

        // ---- 按行切包 ----
        // TCP 是字节流，没有"消息边界"这个概念：一次 recv 可能只有半条消息，
        // 也可能正好三条消息粘在一起。本项目的协议是 NDJSON：
        //   每条消息是一行紧凑 JSON，以 '\n' 结尾；消息内部的换行会被转义成 \n，
        //   所以一行之内绝不会出现裸换行 —— 按 '\n' 切永远安全。
        // 因此做法是：把读到的字节全部追加进 recv_buffer，然后一个个地找 '\n'，
        // 找到一条就切走一条；最后剩下没有 '\n' 的尾巴留在缓冲区里，
        // 等下批数据到了再拼起来 —— 这就是"粘包/半包"的标准处理方式。
        size_t pos;
        while ((pos = conn->recv_buffer.find('\n')) != std::string::npos) {
            std::string line = conn->recv_buffer.substr(0, pos);   // [0, pos) 这一行
            conn->recv_buffer.erase(0, pos + 1);                    // 连同 '\n' 一起从缓冲区删掉
            // 调试输出：把这行原始 JSON 打出来。
            // 注意它会把登录包里的明文密码也打进日志 —— 这是本地调试版故意留的，
            // 公网部署用的那份副本里已经删掉了。
            std::cout << "[收包调试] 当前解析出的原始数据: " << line << std::endl;
            try {
                json j = json::parse(line);

                // 取"这条连接当前是否已认证"的快照（uid == -1 表示还没登录）。
                // 为什么要持共享锁重新查一次表，而不是直接用参数 conn：
                // 认证是 worker 在 conn_map_mtx 独占锁里写 conn->uid 的，
                // 这里用共享锁读表，才和那次写互斥，读到的不会是一个写了一半的值。
                // 但要知道这只是一个**快照**：刚发完登录包立刻又发下一条命令的客户端，
                // uid 可能还是 -1（登录任务还在 worker 手里排队），
                // 于是第二条命令会被当成"未认证"发给线程池 —— 所以协议上要求
                // 客户端必须等登录应答回来之后再发别的命令。
                int uid;
                uint64_t conn_id = 0;   // 连接代次：任务执行前用它确认这个 fd 号没被复用
                {
                    std::shared_lock<std::shared_mutex> map_lock(conn_map_mtx);
                    auto it2 = fd_to_connections.find(fd);
                    uid = (it2 != fd_to_connections.end() && it2->second) ? it2->second->uid : -1;
                    conn_id = (it2 != fd_to_connections.end() && it2->second) ? it2->second->conn_id : 0;
                }

                if (uid == -1) {
                    // 未认证（登录/注册阶段）：直接丢进线程池。
                    // 此时还没有 uid，也无所谓"顺序"，随便哪个 worker 跑都行。
                    // 注意参数是按值传的：std::bind 会把 j 拷一份放进任务里，
                    // 所以这里的局部变量 j 随后被销毁也没关系。
                    pool.enqueue(handle_packet, fd, conn_id, j);
                } else {
                    // 已认证：交给"按用户串行"的调度器，同一个 uid 的消息
                    // 一条一条按顺序执行（不然"发消息"和"进房间"并发跑，
                    // 顺序一乱结果就没法看了）。不同用户之间仍然并行。
                    executor.submit(uid, handle_packet, fd, conn_id, j);
                }
                // 关于"任务里带的是 fd 这个数字"这件事：
                // 从入队到真正执行之间，这条连接可能已经断开、fd 被 close，
                // 之后被内核复用给一条新连接 —— 迟到的任务就会作用到陌生人身上。
                // 所以把连接代次 conn_id 也一起带进任务：handle_packet 开头会核对
                // "这个 fd 号上还是不是当初那条连接"，不是就直接丢弃整条任务。
                // （残留：核对与随后查表之间仍有微秒级缝隙；要彻底封死得把连接对象
                //   本身传进任务，属于更大的改造。）
            } catch (const std::exception &e) {
                // JSON 解析失败（格式错、二进制垃圾、超长……）。
                // 只回一个格式错误事件，然后继续处理后面的行 —— **不**断开连接：
                // 客户端可能只是某个版本发错了一个包，没必要整条连接都作废。
                // sys_event_fd 内部是 post_to_fd：消息进 outbox + 唤醒主线程去发。
                std::cerr << "JSON 解析错误: " << e.what() << std::endl;
                sys_event_fd(fd, errc::FORMAT_INVALID, "数据格式错误");
            }
        }
    }
    return true;   // 连接仍然健康（可能还有没读完的数据被 256KB 上限截住了，下一轮接着读）
}

// ============================================================================
// main —— 启动流程 + 主循环 + 收尾
// ============================================================================
// 结构分三段：
//   ① 启动：装信号 → 连数据库 → 加载证书 → 建监听口 → 起线程池 → 建 epoll
//            → 把"信号管道 / eventfd / 两个监听口"都注册进 epoll → 初始化命令表
//   ② 主循环：while (!shutdown_requested) —— 排空关闭队列 → epoll_wait
//            → 心跳扫描 → 逐个处理就绪事件
//   ③ 收尾：等在途任务结束 → 保存用户状态 → 关 fd → return
// 注意 ③ 的顺序：executor.shutdown() 必须在 save_users() 之前，
// 否则数据库还在被 worker 写、主线程又写一遍，两张嘴改同一行。
int main() {
    // ---- 第一步：接管信号 ----
    // SIGINT（Ctrl+C）和 SIGTERM（kill / systemctl stop）交给 signal_handler，
    // 它只往自管道写一个字节 'x'，真正退出由主循环来做（原理见文件上部那一大段）。
    // 这两个信号必须要在建管道之前就装好也无妨：管道没建好时处理函数会直接忽略信号，
    // 也就是说启动的极早期按 Ctrl+C 可能不生效，属于可接受的边角。
    signal(SIGINT, signal_handler);
    signal(SIGTERM, signal_handler);

    // SIGPIPE 必须忽略（设为 SIG_IGN）。
    // 向一个已经被对端关闭的 socket 写数据时，内核会给进程发 SIGPIPE，
    // 它的**默认动作是直接杀死进程** —— 一条死连接就能把整个服务器干掉。
    // 普通 socket 可以用 send(..., MSG_NOSIGNAL) 单次规避，但 OpenSSL 的 SSL_write
    // 内部是自己调 write 的，没法传这个标志，所以只能全局忽略 SIGPIPE。
    // 忽略之后，写坏连接就变成普通的 EPIPE / ECONNRESET 错误码，
    // 代码里照常"记日志 + 关这条连接"即可。
    signal(SIGPIPE, SIG_IGN);

    // ---- 第二步：连数据库 ----
    // 连接参数全部从环境变量读（CHATROOM_DB_HOST / PORT / USER / PASSWORD / NAME），
    // 这样密码不会出现在源码和命令行里（ps 也看不到）。
    // 数据库连不上就没有任何业务可做，直接启动失败、退出。
    if (!DatabaseHandler::getInstance().initFromEnv()) {
        std::cerr << "数据库初始化失败，无法启动服务器（检查 CHATROOM_DB_* 环境变量）" << std::endl;
        return -1;
    }
    std::cout << "数据库初始化成功" << std::endl;

    // accept() 需要两个输出参数来回报"对端地址"。目前服务器并不使用这个地址
    // （没做 IP 白名单、也没记来源日志），但函数签名要求传，留一块栈上空间即可。
    // 另外 client_len 没有在每次 accept 前重置：对 IPv4 没有影响（结构体大小固定）。
    struct sockaddr_in client_addr;
    socklen_t client_len = sizeof(client_addr);

    // ---- 第三步：找证书 ----
    // 路径允许用环境变量覆盖（CHATROOM_CERT / CHATROOM_KEY），
    // 默认在 ~/chatroom/deploy/certs 下。证书和私钥都不进仓库
    // （deploy/certs 在 .gitignore 里），线上由 Let's Encrypt 续期后放到这个位置。
    const char *cert_env = getenv("CHATROOM_CERT");
    const char *key_env = getenv("CHATROOM_KEY");
    const char *home = getenv("HOME");
    std::string cert_base = home ? std::string(home) + "/chatroom/deploy/certs" : "deploy/certs";
    std::string cert_path = cert_env ? cert_env : cert_base + "/chatroom.crt";
    std::string key_path = key_env ? key_env : cert_base + "/chatroom.key";

    // 建 SSL_CTX（进程内只建一次，之后所有连接共享它）。放在起 worker 之前做，
    // 理由很简单：这一步是纯粹的初始化，单线程跑完最省心；之后再共享就是只读的。
    // 证书或私钥有问题（不存在、过期、不匹配）就启动失败 —— 与其带病上线，
    // 不如在这里就报清楚。
    std::string tls_err;
    if (!tls_init(cert_path, key_path, tls_err)) {
        std::cerr << "TLS 初始化失败：" << tls_err << std::endl;
        return -1;
    }

    // ---- 第四步：建两个监听口 ----
    // 明文口只绑 127.0.0.1：本机冒烟脚本、stunnel 之类本地工具用；
    // TLS 口绑 0.0.0.0：公网客户端用。
    plain_listen_fd = make_listener(PLAIN_PORT, "127.0.0.1");
    tls_listen_fd = make_listener(TLS_PORT, "0.0.0.0");

    printf("聊天室服务器启动：明文 %d（仅本机）/ TLS %d，等待连接...\n", PLAIN_PORT, TLS_PORT);

    // ---- 第五步：起线程池和调度器 ----
    // pool 里 4 个 worker 线程，创建后立刻进入条件变量等待，有任务才醒。
    // executor 是在 pool 之上加的一层"按 uid 串行"的调度器（见 serialized_executor.h）。
    //
    // 这两个是 main 的**局部变量**，析构顺序是声明的逆序：
    //   executor 先析构 → 然后才是 pool。
    // 这个顺序是必须的：executor 里存着 ThreadPool& 的引用，而且它析构时/
    // 等在途任务时可能还要往 pool 里投任务，所以 pool 必须活到最后。
    ThreadPool pool(4);
    SerializedExecutor executor(pool);

    // ---- 第六步：建 epoll 实例 ----
    // epoll_create 的参数从 Linux 2.6.8 起就被忽略了，只要传个 > 0 的数就行。
    epoll_fd = epoll_create(1);
    handle_error(epoll_fd, "epoll_create");

    // 把两个监听口注册进 epoll：它们"可读"的含义是"accept 队列里有新连接"。
    // data.fd 存的是 fd 本身，callback 时靠它区分是谁出事了。
    struct epoll_event ev;
    ev.events = EPOLLIN;
    ev.data.fd = plain_listen_fd;
    handle_error(epoll_ctl(epoll_fd, EPOLL_CTL_ADD, plain_listen_fd, &ev), "epoll_ctl ADD plain listener");

    ev.events = EPOLLIN;
    ev.data.fd = tls_listen_fd;
    handle_error(epoll_ctl(epoll_fd, EPOLL_CTL_ADD, tls_listen_fd, &ev), "epoll_ctl ADD tls listener");

    // ---- 第七步：建自管道并注册读端 ----
    // 这就是 signal_handler 里那个 "x" 的去处：信号 → 处理函数写一个字节 →
    // 读端可读 → epoll_wait 立刻返回 → 主循环知道该退出了。
    // 两端都设非阻塞（原因见 signal_handler 上方的说明）：
    // 写端不阻塞是为了信号处理函数永远不卡；读端不阻塞是为了 while(read) 能读空收手。
    handle_error(pipe(sig_pipe), "pipe");
    set_nonblocking(sig_pipe[0]);
    set_nonblocking(sig_pipe[1]);
    ev.events = EPOLLIN;
    ev.data.fd = sig_pipe[0];
    handle_error(epoll_ctl(epoll_fd, EPOLL_CTL_ADD, sig_pipe[0], &ev), "epoll_ctl ADD sig_pipe");

    // ---- 第八步：建 eventfd（worker → 主线程的发送唤醒通道）----
    // eventfd 是内核里的一个 64 位计数器，围绕它可以做 write/read：
    //   write 一个 1 → 计数器 += 1，fd 变成可读；
    //   read 一次   → 把当前计数取走并清零，fd 变回不可读。
    // 比 pipe 更省资源（只有一个 fd、没有缓冲区），而且天然带"合并"效果：
    // 多个 worker 连着写了 100 次，主线程读一次就把状态全收下，只处理一轮。
    //   EFD_NONBLOCK —— 计数为 0 时 read 返回 EAGAIN 而不是阻塞（while(read) 才收得住）
    //   EFD_CLOEXEC  —— 进程 exec 新程序时不把这个 fd 继承过去
    // 注意 send_wakeup_fd 是全局变量（定义在 globals.cpp），初值 -1，
    // 因为 net_send.cpp 的 wake_reactor 需要判断"这个通道建好没有"。
    send_wakeup_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    handle_error(send_wakeup_fd, "eventfd");
    ev.events = EPOLLIN;
    ev.data.fd = send_wakeup_fd;
    handle_error(epoll_ctl(epoll_fd, EPOLL_CTL_ADD, send_wakeup_fd, &ev), "epoll_ctl ADD eventfd");

    // ---- 第九步：初始化命令表和大厅 ----
    // init_commands() 把命令名（login / register / speak / join……）绑定到处理函数，
    // 必须在处理第一个数据包之前完成。
    init_commands();

    // 大厅（defaultRoomId = 1）是所有人默认待的地方，进程启动时内存里必须有一份。
    // 只有在内存里没有房间时才创建，避免覆盖已有状态。
    if (rooms.empty()) {
        init_default_room();
    }

    // epoll_wait 的输出数组：它把就绪的事件写进这个数组里，最多 MAX_EVENTS 个。
    struct epoll_event events[MAX_EVENTS];

    // 主循环的开关：只有"收到退出信号"这一种情况会让它变 true。
    bool shutdown_requested = false;
    while (!shutdown_requested) {
        // ==================== 主循环第 1 步：排空关闭队列 ====================
        // worker 想让某条连接断开时，只能往 closed_fds 里塞一个 fd 号
        // （push_to_close_queue），真正 close 在这里由主线程做。
        // 为什么放在每轮循环的最开头：这样"上一轮登记要关的连接"会在阻塞进
        // epoll_wait 之前先被处理掉，不会出现"fd 已经该关了，却还在等事件"的空窗。
        //
        // 生产端（push_to_close_queue）持 close_mtx 入队，
        // 消费端也必须持同一把锁出队 —— std::queue 本身不是线程安全的，
        // 一边 push 一边 front/pop 就是数据竞争（TSan 当时就报在这里）。
        // 锁里只"取出一个 fd"就放锁，真正的清理在锁外做：
        // cleanup_connection 里有数据库调用、可能阻塞，不能把生产端堵住，
        // 而且它会去拿 conn_map 独占锁，和 close_mtx 混在一起会让锁的层级变乱。
        while (true) {
            int close_fd = -1;
            {
                std::lock_guard<std::mutex> lock(close_mtx);
                if (closed_fds.empty()) break;
                close_fd = closed_fds.front();
                closed_fds.pop();
            }
            // 队列里可能有同一个 fd 的好几条记录（多个 worker 各自判定要关它）。
            // 第一条记录已经把连接清理掉、fd 也 close 了；后面的记录如果照做，
            // 那个 fd 号可能已经被内核复用给了新连接 —— 再清理一次就是误杀。
            // 所以只认"表里还在、而且确实标了 pending_close"的，其余一律丢弃。
            bool still_closing = false;
            {
                std::shared_lock<std::shared_mutex> map_lock(conn_map_mtx);
                auto it = fd_to_connections.find(close_fd);
                still_closing = (it != fd_to_connections.end() && it->second &&
                                 it->second->pending_close.load(std::memory_order_relaxed));
            }
            if (still_closing) cleanup_connection(close_fd);
        }

        // ==================== 主循环第 2 步：等事件 ====================
        // 最多等 1000 毫秒。这个超时值顺便兼当"心跳节拍器"：
        // 就算完全没有任何事件，主循环每秒也会醒一次去检查心跳。
        // 正常情况下 eventfd / 自管道会立刻把它叫醒，1 秒只是兜底的节奏。
        int nfds = epoll_wait(epoll_fd, events, MAX_EVENTS, 1000);
        if (nfds < 0) {
            // EINTR：被信号打断。注意 epoll_wait 是少数几个"设了 SA_RESTART
            // 也不会自动重启"的调用，所以收到 SIGINT/SIGTERM 时它会直接返回 EINTR。
            // 这不是错误 —— 自管道里已经有那个 'x' 了，continue 之后下一轮
            // epoll_wait 会立刻因为管道可读而返回，然后走退出流程。
            if (errno == EINTR) continue;
            perror("epoll_wait");
            break;   // 真的出错了：跳出循环，走下面的有序收尾
        }

        // ==================== 主循环第 3 步：心跳超时扫描 ====================
        // 先在共享锁里收集"超时的 fd 名单"，放锁之后再逐个清理。
        // 为什么不能边遍历边清理：遍历时手里是 conn_map 的**共享锁**，
        // 而 cleanup_connection 要拿**独占锁**，同一线程共享锁未释放又去要独占锁，
        // 就是自己等自己 —— 直接死锁（shared_mutex 不支持把读锁升级成写锁）。
        time_t now = time(NULL);
        std::vector<int> timeout_fds;
        {
            std::shared_lock<std::shared_mutex> map_lock(conn_map_mtx);
            for (auto &pair : fd_to_connections) {
                if (!pair.second) continue;
                Connection &conn = *pair.second;
                // 已认证：超过 AUTH_IDLE_TIMEOUT_SEC（90 秒）没有任何入站数据就判死。
                // 客户端（ClientCore::startHeartbeat）每 30 秒发一次 ping 保活，
                // 业务操作也会顺带续命，[90 = 3 倍客户端间隔] 给了足够余量：
                // 网络抖动或定时器偏晚、丢一两次 ping 都不会误杀活人。
                // （time() 只精确到秒、这里又是严格的 >，实际阈值落在 90~91 秒之间，
                //   对着 90 秒的余量来说这点误差无关紧要。）
                if (conn.uid != -1 && (now - conn.last_ping) > AUTH_IDLE_TIMEOUT_SEC) {
                    timeout_fds.push_back(pair.first);
                } else if (conn.uid == -1 && (now - conn.connected_at) > UNAUTH_TIMEOUT_SEC) {
                    // 未认证：从接入那一刻起算 10 秒，而且**不随收包续命**。
                    // 覆盖两类连接：连上了却不登录的（扫描器、写错的客户端），
                    // 以及 TLS 握手走到一半就卡住的。它们 uid 还是 -1，
                    // 没有心跳可用；不给个硬期限，就能一直占着 100 个名额中的一个。
                    timeout_fds.push_back(pair.first);
                }
            }
        }
        for (int fd : timeout_fds) {
            printf("连接超时（心跳/未认证），断开 fd=%d\n", fd);
            // 先入队一句告别消息，再清理。能发出去的最后机会就在
            // cleanup_connection 开头那次 flush_outbox 里。
            sys_event_fd(fd, "HEARTBEAT_TIMEOUT", "连接超时，请重新连接");
            cleanup_connection(fd);
        }

        // ==================== 主循环第 4 步：逐个处理就绪事件 ====================
        // events[i].data.fd 就是我们注册时塞进去的那个 fd，靠它判断"是谁出事了"。
        for (int i = 0; i < nfds; ++i) {
            int fd = events[i].data.fd;

            // ---------- 情况 A：自管道可读 = 收到了退出信号 ----------
            if (fd == sig_pipe[0]) {
                // 先把管道里的字节读干净。水平触发下，读不干净它就一直"可读"，
                // 不过马上就要退出了，其实无所谓 —— 读一下是为了让日志干净、
                // 也顺便确认信号确实到了。
                char drain[64];
                while (read(sig_pipe[0], drain, sizeof(drain)) > 0) {}
                std::cout << "\n[系统] 收到退出信号，保存状态..." << std::endl;
                shutdown_requested = true;
                // break 跳出的是"事件遍历"，不是 while 主循环：
                // 本轮剩下的就绪事件直接丢弃（反正要退出了），
                // 循环条件 shutdown_requested 为真，下一轮就不再进主循环，
                // 走到下面的有序收尾。注意本函数只做了"标记"，
                // 所有真正的收尾动作都在循环外面按正常顺序做 —— 这正是
                // 用自管道换来的好处：危险的工作不在信号上下文里做。
                break;
            }

            // ---------- 情况 B：eventfd 可读 = worker 往某个 outbox 塞了消息 ----------
            if (fd == send_wakeup_fd) {
                // 把计数器读出来（顺便清零）。不读干净的话它一直报"可读"。
                // 具体的计数值我们并不关心 —— 它只是"有新东西要发了"的信号，
                // 真正的待发数据在各自的 outbox 里。
                uint64_t cnt = 0;
                while (read(send_wakeup_fd, &cnt, sizeof(cnt)) > 0) {}
                // 然后统一扫一遍：把有积压的连接挨个写一遍。
                //
                // 这里的顺序不能反过来：必须"先读掉计数、再 flush"。
                // 如果先 flush 再清计数，那在 flush 和清计数之间刚好有 worker
                // 又塞了一条消息并写了计数 —— 这条消息要等下一次唤醒，
                // 而计数刚刚被你清零了，等于把一个唤醒给吃掉了，
                // 这条消息就会一直躺在 outbox 里（主循环平时不会主动 flush）。
                flush_pending_writes();
                continue;
            }

            // ---------- 情况 C：监听口可读 = 有新连接 ----------
            if (fd == plain_listen_fd || fd == tls_listen_fd) {
                bool from_tls = (fd == tls_listen_fd);
                // accept 从内核的 accept 队列里取出一个已建立连接的 socket。
                // 新 fd 属于本进程，后面要为它建 Connection、进连接表、注册进 epoll。
                int client_fd = accept(fd, (struct sockaddr*)&client_addr, &client_len);
                if (client_fd < 0) {
                    // 监听 fd 是非阻塞的：EAGAIN / EWOULDBLOCK 表示"报告可读的那个连接
                    // 已经没得取了"，属于正常竞态，静默跳过即可。
                    // EINTR 是被信号打断，同样不算错误。
                    // 其余（EMFILE 进程 fd 用光、ECONNABORTED 连接中途被断开……）才打日志。
                    if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                        perror("accept");
                    }
                    continue;
                }

                // 连接数上限（MAX_CLIENTS = 100）。
                // 这里读 fd_to_connections.size() 不持锁是安全的：向这张表插入的
                // 只有主线程自己（就是这里），worker 只读不改，而此刻主线程没有在改，
                // 所以表的规模是稳定的，不存在"数据竞争"意义上的读。
                if (fd_to_connections.size() >= MAX_CLIENTS) {
                    // 拒接。注意这条连接还没进表、也没进 epoll，更没有 outbox ——
                    // 所以不能像普通连接那样"入队 + 等主线程 flush"，只能当场处理。
                    //   明文连接：此刻 fd 还是阻塞的，直接 ::send 一次性写出去，
                    //             消息很短，正常情况下一次就写完。MSG_NOSIGNAL 防止
                    //             对端刚好已经断了而触发 SIGPIPE（虽然全局也忽略了）。
                    //   TLS 连接：连握手都还没开始，SSL 对象都还没建，没法加密 ——
                    //             只能记条日志然后直接关，客户端会看到"连上就断"。
                    if (!from_tls) {
                        std::string line = sys_event_line(errc::SERVER_FULL, "聊天室已满，请稍后再试。");
                        ssize_t n = ::send(client_fd, line.data(), line.size(), MSG_NOSIGNAL);
                        printf("拒接 fd=%d（已满），SERVER_FULL %s\n", client_fd,
                               n == (ssize_t)line.size() ? "已送达" : "发送失败");
                    } else {
                        printf("拒接 fd=%d（已满），TLS 连接无法下发 SERVER_FULL，直接关闭\n", client_fd);
                    }
                    close(client_fd);
                    continue;
                }

                // 客户端 socket 一进来就设成非阻塞：从这一刻起，所有对这个 fd 的
                // 读写都走"立刻返回 EAGAIN"的路径，和 reactor 的整体模型保持一致。
                set_nonblocking(client_fd);

                // 把它登记进连接表（client_manager.cpp）：
                //   · uid = -1、phase = PHASE_AUTH、记下 last_ping / connected_at
                //   · 如果是 TLS 连接，还会在这里建 SSL* 并把状态标成 HANDSHAKING
                //     （注意：只是建好对象，握手是后面收到事件时一步步推进的）
                // 失败（比如 SSL 创建失败）时表里没有它的记录，所以 fd 要在这里关。
                if (add_client(client_fd, from_tls) < 0) {
                    close(client_fd);
                    continue;
                }

                // 注册进 epoll。这里只挂 EPOLLIN：
                // 新连接先要读（TLS 的握手数据也走"可读"），
                // 需要 EPOLLOUT 时（握手等待可写、outbox 有积压）再由
                // refresh_write_interest 按需加上，避免水平触发空转。
                ev.events = EPOLLIN;
                ev.data.fd = client_fd;
                if (epoll_ctl(epoll_fd, EPOLL_CTL_ADD, client_fd, &ev) < 0) {
                    // 注册失败：连接已经在表里了，所以交给 cleanup_connection
                    // 统一摘表 + close（不要在这里自己 close，否则表里会留一条死记录）。
                    perror("epoll_ctl ADD client");
                    cleanup_connection(client_fd);
                } else {
                    printf("新客户端 fd=%d 接入（%s）\n", client_fd, from_tls ? "TLS" : "明文");
                }
                continue;
            }

            // ---------- 情况 D：客户端 fd 的事件 ----------
            // 先拿连接对象。共享锁 + 拷 shared_ptr：
            // 主线程是唯一会 erase 这张表的执行者，所以严格说这里不会被别人抢删；
            // 但留一份 shared_ptr 让 conn 在整个处理过程中都确定有效
            // （哪怕 read_and_dispatch 内部已经把这条连接清理掉了），
            // 以后若放宽"清理只由主线程做"的约束也不会出错。
            std::shared_ptr<Connection> conn;
            {
                std::shared_lock<std::shared_mutex> map_lock(conn_map_mtx);
                auto it = fd_to_connections.find(fd);
                if (it == fd_to_connections.end()) {
                    // 表里没有 = 这条连接已经被清理了（比如同一批事件里，心跳超时那步
                    // 刚把它清掉）。这里**绝不能**再 DEL/close 一次：
                    // fd 可能已经关了、号码也可能被复用给新连接，二次 close 就是误杀。
                    // 而 epoll 在 fd 关闭时本来就会自动摘掉它的注册，什么都不做最安全。
                    continue;
                }
                conn = it->second;
            }
            if (!conn || conn->pending_close) {
                // 已登记待关闭：不用处理它的事件，下一轮循环开头会统一清理。
                continue;
            }

            // ---- D1：TLS 还在握手 ----
            // 握手期间的 EPOLLIN / EPOLLOUT 都只用来推进 SSL_accept，不碰业务数据。
            // 非阻塞握手是"一步一停"的：每次事件给它一次机会往前走一步，
            // 走不动就返回"还缺什么"（等可读 or 等可写），主循环据此调整关心的事件。
            // 这样一条半死不活的连接只会占着它自己的状态，不会卡住别人。
            if (conn->tls_state == TlsState::HANDSHAKING) {
                std::string tls_err;
                bool want_write = false;
                TlsResult tr = tls_handshake_step(conn->ssl, want_write, tls_err);
                if (tr == TlsResult::ESTABLISHED) {
                    printf("TLS 握手完成 fd=%d：%s\n", fd, tls_desc(conn->ssl).c_str());
                    conn->tls_state = TlsState::READY;
                    conn->tls_want_write = false;
                    // 握手完成，马上试着读一次。两个理由：
                    //  1) 握手可能是在"可写"事件上完成的，而客户端往往在握完手
                    //     立刻就把第一条消息（登录包）发了过来。不开 read_ahead 时
                    //     这份应用数据通常还躺在内核缓冲区里（水平触发会再报 EPOLLIN），
                    //     主动读一次能省掉一整轮 epoll 往返；
                    //  2) 握手过程中 OpenSSL 还可能已经解密了一部分数据放在自己的
                    //     内部缓冲里（SSL_pending > 0）—— 这部分 epoll 是看不见的，
                    //     只有这里主动读才取得出来。
                    // 一句话：这不是必需的兜底，但便宜且没副作用。
                    if (!read_and_dispatch(fd, conn, pool, executor)) continue;
                    refresh_write_interest(*conn);
                    continue;
                } else if (tr == TlsResult::WANT) {
                    // 还需要更多 I/O 才能继续握手：记住是等读还是等写，
                    // refresh_write_interest 会据此决定要不要挂 EPOLLOUT
                    // （等读就只挂 EPOLLIN，等写才加 EPOLLOUT）。
                    conn->tls_want_write = want_write;
                    refresh_write_interest(*conn);
                    continue;
                } else {
                    // 握手失败：证书不对、协议版本不支持、对面根本不是 TLS 客户端
                    // （比如用浏览器/扫描器直接怼 TLS 端口）……都很常见，直接清理。
                    printf("TLS 握手失败 fd=%d：%s\n", fd, tls_err.c_str());
                    cleanup_connection(fd);
                    continue;
                }
            }

            // ---- D2：可写事件 ----
            // 只有在 refresh_write_interest 判定"确实需要写"时才会挂上 EPOLLOUT，
            // 所以能收到它，说明要么 outbox 有积压、要么之前 SSL_read 在等可写。
            if (events[i].events & EPOLLOUT) {
                // 之前读路径被 SSL_read 的 WANT_WRITE 卡住过？现在可写了，
                // 待会儿要重试一次读。
                bool retry_read = (conn->tls_state == TlsState::READY && conn->tls_want_write);
                // 先清标记：这次写/读的结果会重新决定还需不需要它，
                // 不能拿着上一次的结论继续挂 EPOLLOUT（那会空转）。
                conn->tls_want_write = false;
                FlushResult r = flush_outbox(fd);
                if (r == FlushResult::ERROR) {
                    cleanup_connection(fd);
                    continue;
                }
                if (retry_read && !read_and_dispatch(fd, conn, pool, executor)) continue;
                // 写空了就摘掉 EPOLLOUT；还写不完就继续挂着等下一次可写。
                refresh_write_interest(*conn);
                // 注意这里没有 continue：同一个事件可能同时带 EPOLLOUT 和 EPOLLIN
                // （比如对端刚好也发了数据），下面的可读处理还要接着做。
            }
            if (!(events[i].events & EPOLLIN)) continue;

            // ---- D3：可读事件（普通数据；TLS 此时已是 READY 状态）----
            // 读空、切包、派发。返回 false 说明连接在读的过程中被清理了，立刻停手。
            if (!read_and_dispatch(fd, conn, pool, executor)) continue;
            // 读的过程中可能已经改变了"要不要写"的状态：
            //   · JSON 解析失败 → 往 outbox 塞了一条错误事件（现在有积压，该挂 EPOLLOUT）；
            //   · TLS 读可能清了 tls_want_read、或设了 tls_want_write。
            // 所以每次读完都要重新算一遍关心的写事件。
            refresh_write_interest(*conn);
        }
    }

    // ==================== 收尾：有序退出 ====================
    // 顺序是设计过的：
    //  1) executor.shutdown()：不再派发新任务，并等"已经投进线程池的任务"全部跑完。
    //     不先等它，就会出现"主线程在存用户状态、worker 同时在改同一条连接"的局面。
    //  2) save_users()：此时没有 worker 在动连接，写数据库是安全的。
    //  3) 关监听口、epoll、eventfd。客户端连接不逐个关 —— 进程退出时内核会统一回收。
    //     （注意：通过 pool 直接投递的未认证包不在 executor 的统计范围内，
    //      它们会在线程池析构时被跑完；那会儿 send_wakeup_fd 已经关了，
    //      wake_reactor 的 write 会返回 EBADF 被丢弃 —— 无害，进程马上就结束了。）
    //  4) return 之后，局部变量按声明的逆序析构：
    //     executor → pool。pool 的析构会通知 4 个 worker 停止、把队列里剩下的任务
    //     跑完、再 join 每一个线程。等线程真的都退出了，main 才算真正返回。
    executor.shutdown();   // 等在途任务全部完成，再析构（否则 worker 会碰已释放的队列）
    save_users();
    close(plain_listen_fd);
    close(tls_listen_fd);
    close(epoll_fd);
    if (send_wakeup_fd >= 0) close(send_wakeup_fd);
    return 0;
}

// 退出前把"每个在线用户当前在哪"写回数据库。
// 正常退出时，每条连接断开都会各自写一次；但进程是被信号优雅终止的，
// 这些连接并没有走 cleanup_connection，所以统一在这里补一次 ——
// 不然下次登录，所有人都发现自己回到了大厅。
//
// 持共享锁遍历：这时 worker 已经停了（executor.shutdown() 在前面），
// 没有人在改表，共享锁只是防御性写法，顺便保证不改容器。
// 数据库写失败不在这一层重试/报错 —— 退出流程要往前走，DB 层自己会打日志。
void save_users() {
    std::shared_lock<std::shared_mutex> map_lock(conn_map_mtx);
    for (auto &pair : uid_to_connections) {
        int uid = pair.first;
        if (!pair.second) continue;
        DatabaseHandler::getInstance().updateUserRoom(uid, pair.second->current_room_id);
    }
}

// ============================================================================
// push_to_close_queue —— 登记"这条连接该关了"（任何线程都能调）
// ============================================================================
// 为什么要有它：close 只能由主线程做（socket 的读写权在主线程手里），
// 但"该关"这个判断往往发生在 worker 里（重复登录踢旧连接、命令要求退出、
// outbox 积压超过 1MB……）。worker 不能直接 close，也不能直接调
// cleanup_connection —— 那会和主线程对连接表的读写撞在一起。
// 所以 worker 只做两件事：给连接打上 pending_close 标记，再把 fd 塞进关闭队列；
// 主线程每轮循环开头排空队列，真正执行 cleanup_connection。
//
// 加锁顺序：close_mtx → conn_map_mtx(共享) → 该连接的 outbox_mtx。
// 全文件都按这个方向嵌套（主循环消费时只持 close_mtx 出队，然后放锁才调 cleanup；
// cleanup 里也是先 flush_outbox 放锁、再拿 conn_map 独占锁），所以不会有环。
void push_to_close_queue(int fd) {
    std::lock_guard<std::mutex> lock(close_mtx);   // 保护队列，和消费端同一把锁

    {
        std::shared_lock<std::shared_mutex> map_lock(conn_map_mtx);
        auto it = fd_to_connections.find(fd);
        if (it != fd_to_connections.end() && it->second) {
            // 置位必须和 post_to_fd 的复查用**同一把 outbox 锁**，否则会出现这种交错：
            //   post_to_fd: 复查 pending_close == false ─┐
            //                                              这里置 pending_close = true
            //   主线程: 排空队列 → cleanup → flush → close ─┘
            //   post_to_fd: 继续把消息 push 进 outbox
            // 结果这条消息被塞进一个已经没人再 flush 的队列里，永远发不出去。
            // 用一把锁把"复查"和"置位"串起来之后，只可能是两种结局：
            //   消息先入队 → cleanup 开头那次 flush 会把它发出去；
            //   或者置位先发生 → post_to_fd 复查时看到 true，这次消息直接丢弃。
            std::lock_guard<std::mutex> out_lock(it->second->outbox_mtx);
            it->second->pending_close = true;
        }
    }

    // 表里找不到（已经被清理过）也照样入队：消费端会再检查一遍，
    // 找不到就丢掉这条记录。这样调用方不用操心时序。
    //
    // 置位一定要在入队**之前**：消费端拿到 fd 后会检查 pending_close，
    // 只有"已经置位"的才真正清理。顺序反过来的话，主线程可能刚好在这一瞬间
    // 取出 fd、看到还没置位，就把这次关闭请求当成过期记录丢掉了。
    closed_fds.push(fd);

    // 这里不主动 wake_reactor()：关闭队列每轮循环都会排空一次，
    // 而 epoll_wait 最多等 1 秒就会因超时醒来，所以最坏延迟 1 秒左右。
    // （outbox 积压超限那条路径在 post_to_fd 里自己会 wake，那种情况要立刻关。）
}
