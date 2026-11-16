# 小战士聊天室 💬

> 一个用 C++17 手写的聊天室服务端：epoll 事件循环 + 线程池 + MySQL + 原生 TLS。
>
> 从"练手的命令行聊天室"一路改成能挂公网的小系统，代码里注释比业务多，适合拿来看。

[![C++](https://img.shields.io/badge/C%2B%2B-17-blue.svg)](https://gitee.com/li-shi-le/chatroom)
[![Platform](https://img.shields.io/badge/Platform-Linux-blue.svg)](https://gitee.com/li-shi-le/chatroom)
[![License](https://img.shields.io/badge/License-MIT-green.svg)](LICENSE)

**服务端**（本仓库）：https://gitee.com/li-shi-le/chatroom
**客户端**（独立仓库，Qt 6）：https://gitee.com/li-shi-le/chatroom-client

---

## 🌟 这是什么

这个项目是我学 **Unix 网络编程** 的练习，没上任何 Web 框架：

- `socket()` / `bind()` / `listen()` / `accept()`，`fcntl()` 设非阻塞
- `epoll_create()` / `epoll_wait()` 做 I/O 多路复用，主线程一个人管所有连接
- `recv()` 手动切粘包（按 `\n` 分帧），自己设计 JSON 协议
- 线程池 + 按用户串行化的调度器，把"读"留在主线程、"处理"扔给 worker
- OpenSSL 做 TLS、libsodium 做 argon2id 密码哈希、MySQL 存用户和房间

使用 AI 辅助代码补全和讲解，不是 AI agent 一把梭。

> 小战士的意思就是：不是大佬，但一直在往前走。 🚶‍♂️

---

## ✨ 功能

**账号**

- 注册/登录，用户名 3~10 位、密码 6~10 位，仅字母数字
- 密码落库是 argon2id 哈希（libsodium），不是明文
- 同一账号重复登录会顶掉前一个连接

**房间**

- 大厅 + 自建房间，房间可以带密码、上锁、设主题
- 房主 / 管理员 / 普通用户三层权限，房主离开自动移交，最后一人走掉房间解散
- 退出登录时不销毁房间，数据留在库里，服务端重启后自动全部复活

**消息**

- 房间内广播、点对点私聊
- 发送失败不阻塞：每个连接一个 outbox + eventfd 唤醒，主线程按需注册 EPOLLOUT

**工程向**

- TLS 1.2+ 原生接入（9443），明文口（8009）只绑本机给测试脚本用
- 连接数上限 100，满了回 `SERVER_FULL`，不硬扛
- 心跳：客户端每 30 秒 ping，服务端 90 秒没收到入站数据就回收；未认证连接 10 秒清理
- 收包缓冲 64KB 上限、outbox 1MB 高水位，防单个客户端把内存吃光
- `SIGINT` / `SIGTERM` 走 self-pipe 优雅退出；数据库写入跟着每个操作即时落盘，不靠退出时保存

---

## 🏗️ 架构

```
                 ┌──────────────────────────────────────────┐
  客户端 ──TLS──▶│ 主线程：epoll_wait                        │
  (9443)         │  ① accept / 收包切行                      │
                 │  ② 心跳超时扫描（每秒一轮）                │
                 │  ③ 把完整请求丢给 SerializedExecutor       │
                 └───────────────┬──────────────────────────┘
                                 │ 按 uid 排队（同一用户串行）
                 ┌───────────────▼──────────────────────────┐
                 │ ThreadPool（4 个 worker）                  │
                 │   命令处理 / 查库 / 改内存房间表            │
                 └───────────────┬──────────────────────────┘
                                 │ 只往 outbox 里塞字节 + 写 eventfd
                 ┌───────────────▼──────────────────────────┐
                 │ 主线程下一次循环：eventfd 可读             │
                 │   → SSL_write 真正发出去                   │
                 └──────────────────────────────────────────┘
```

三条硬规矩：

1. **`SSL*` 永远不离开主线程。** worker 不碰 socket，连 `SSL_write` 都不行（OpenSSL 的 `SSL` 不是线程安全的）。
2. **worker 只写内存队列。** 想发数据就往该连接的 outbox 塞一段字节、再写 eventfd 叫醒主线程，"什么时候真的 `send()`"由 epoll 决定。
3. **服务端是唯一事实来源。** 客户端不做乐观更新，改房间状态一律等 `response` 回来再刷新 UI。

数据落库也是"写穿"而不是"退出时批量存"：进房、退房、建房间、改主题/密码/锁、设管理员都当场写库。所以 `kill -9` 掉服务端不会丢这些状态，最多丢"谁在线"（在线状态本来就不该持久化）。

---

## ⚡ 快速开始

### 依赖

```bash
sudo apt install g++ make libmysqlcppconn-dev libssl-dev libsodium-dev \
                 mariadb-server python3
```

`libsodium` 默认按 `~/deps/libsodium/usr` 找（免 sudo 解包场景）。装在系统目录就直接覆盖路径：

```bash
make SODIUM_DIR=/usr
```

### 1. 建库建账号

```sql
CREATE DATABASE chatroom CHARACTER SET utf8mb4;
CREATE USER 'chatuser'@'localhost' IDENTIFIED BY '换成你的强密码';
GRANT ALL PRIVILEGES ON chatroom.* TO 'chatuser'@'localhost';
```

```bash
# ⚠️ init_db.sql 会先 DROP 再建表，线上别在已有数据的库上跑
mysql --default-character-set=utf8mb4 -u chatuser -p < init_db.sql
```

### 2. 编译

```bash
cd server
make -j4
```

### 3. 准备证书

服务端默认读 `~/chatroom/deploy/certs/chatroom.crt` 和 `chatroom.key`，也可以用 `CHATROOM_CERT` / `CHATROOM_KEY` 指到别处。证书和私钥都在 `.gitignore` 里，**不入库**。没有证书起不来，本地可以先自签一张：

```bash
mkdir -p deploy/certs
openssl req -x509 -newkey rsa:2048 -nodes -days 365 \
  -keyout deploy/certs/chatroom.key -out deploy/certs/chatroom.crt \
  -subj "/CN=localhost"
chmod 600 deploy/certs/chatroom.key
```

### 4. 配置数据库口令

口令不进代码，只走环境变量：

| 变量 | 必填 | 默认值 |
|------|------|--------|
| `CHATROOM_DB_PASSWORD` | **是** | 无，缺了服务端拒绝启动 |
| `CHATROOM_DB_HOST` | 否 | `tcp://127.0.0.1:3306` |
| `CHATROOM_DB_USER` | 否 | `chatuser` |
| `CHATROOM_DB_NAME` | 否 | `chatroom` |
| `CHATROOM_CERT` / `CHATROOM_KEY` | 否 | `~/chatroom/deploy/certs/chatroom.{crt,key}` |

本地开发写进 `chatroom/.env.local`（已 gitignore，权限建议 600）：

```bash
# /home/le/chatroom/.env.local
export CHATROOM_DB_PASSWORD='你的数据库密码'
```

### 5. 启动

```bash
set -a; . ./.env.local; set +a
cd server && ./chat_server
```

看到这行就说明起来了：

```
聊天室服务器启动：明文 8009（仅本机）/ TLS 9443，等待连接...
```

### 6. 连客户端

去客户端仓库编译 Qt 6 工程，服务器地址填 `主机:端口`，端口是 **9443**（TLS 口）。地址框要带端口，只填 IP 解析不出来。

---

## 🚀 部署（systemd）

仓库带了现成的 unit：`deploy/chatroom.service`。

```bash
sudo cp deploy/chatroom.service /etc/systemd/system/
# 先按自己的用户名/路径改一遍里面的 User/Group/WorkingDirectory/ExecStart
sudo systemctl daemon-reload
sudo systemctl enable --now chatroom
```

几个要点：

- `Restart=always`：进程崩溃、被 OOM 杀掉都会自动拉起，重启后房间从库里重新加载
- `ExecStart` 用 `bash -c 'set -a; . .env.local; set +a; exec ./chat_server'`：systemd 的 `EnvironmentFile=` 不认 `export` 前缀，借 shell 展开一次
- `TimeoutStopSec=90`：给优雅退出（收尾连接、等 worker 收摊）留足时间，超时才 `SIGKILL`
- 日志：`journalctl -u chatroom -f`，没有单独的日志文件

---

## 🧪 测试

都放在仓库根目录，主入口是一个 shell 脚本串起 6 组用例：

```bash
bash run_smoke.sh     # 会清空测试数据后重启服务端，别对着线上库跑
```

| 文件 | 干什么 |
|------|--------|
| `run_smoke.sh` | 串联下面所有冒烟脚本 + 密码落库哈希断言，全过才算 `ALL PASS` |
| `smoke_test.py` | 注册/登录/踢旧连接/大厅聊天 |
| `smoke_test_rooms.py` | 建房/进房/密码房/踢人/离开/解散权限 |
| `smoke_test_owner.py` | 重启后从库里复活房间，房主名对不对 |
| `smoke_test_crash.py` | 建房后直接 `kill -9`，重启重登还能不能回到房间 |
| `tls_chat_test.py` | 走 9443 跑一遍 TLS 全流程 |
| `slow_client_test.py` / `stress_test.py` | 慢客户端、并发压测 |
| `cleanup_test_data.sql` | 清掉冒烟用的测试账号和房间 |

线程安全用 ThreadSanitizer 验：

```bash
cd server && make tsan          # 产出 chat_server_tsan
cd .. && bash run_tsan_3x.sh    # 跑三轮
```

---

## 📡 通信协议

TCP 上的 JSON 行协议（NDJSON），一条消息一行，以 `\n` 分隔。

请求：

```jsonc
{"type":"auth","username":"alice","password":"123456"}
{"type":"chat","message":"大家好"}
{"type":"join","args":{"room":"room1","pwd":"abc"}}
{"type":"ping"}
```

`auth` 和 `chat` 的参数平铺在顶层，其余命令都在 `args` 下。

应答带 `cmd` 和 `ok`，失败时是 `error` 对象：

```jsonc
{"type":"response","cmd":"join","ok":true,"data":{}}
{"type":"response","cmd":"join","ok":false,"error":{"code":"WRONG_PASSWORD","message":"密码错误"}}
```

服务端主动推送一律是 `event`：

```jsonc
{"type":"event","event":"chat","data":{"from":"bob","message":"hi"}}
```

完整字段、错误码和全部命令见 [PROTOCOL.md](PROTOCOL.md)。

---

## 🗂️ 目录结构

```
chatroom/
├── server/                   # 服务端源码（只有一个可执行程序）
│   ├── server.cpp            # main + epoll 主循环
│   ├── command_handler.cpp   # 命令分发 + 认证
│   ├── room_manager.cpp      # 房间业务（进/退/转让/解散/复活）
│   ├── database_manager.cpp  # MySQL 访问，每线程一个连接
│   ├── threadpool.*          # 通用线程池
│   ├── serialized_executor.h # 按 uid 串行调度
│   ├── net_send.*            # worker 怎么把数据交给主线程去发
│   ├── tls.*                 # OpenSSL 封装
│   ├── password_hasher.*     # argon2id
│   └── protocol.h            # 协议常量
├── deploy/
│   ├── chatroom.service      # systemd unit
│   └── certs/                # 证书放这里（gitignore）
├── docs/
│   ├── ONBOARDING.md         # 上手指南：读代码的顺序
│   └── ADMIN_MODULE.md       # 管理员模块的完整设计记录
├── init_db.sql               # 建表脚本（会 DROP 重建）
├── cleanup_test_data.sql     # 清测试数据
├── run_smoke.sh              # 冒烟主入口
├── run_tsan_*.sh             # TSan 跑批
├── *_test.py                 # 各类测试脚本
├── PROTOCOL.md               # 协议文档
├── LICENSE / NOTICE
└── README.md
```

---

## ⚠️ 已知限制

- **房间密码还是明文落库**（用户密码已是 argon2id），下一步换哈希
- **在线状态不持久化**：重启后所有人要重登，房间本身会从库里复活
- 客户端没有自动重连，断线得手动重登
- 没有历史消息，也不支持分页拉取聊天记录
- TLS 握手阶段满连接时，客户端可能只看到连接被关，拿不到 `SERVER_FULL` 的具体原因
- 单机单进程，没做水平扩展（Redis 之类还没上）

---

## 📝 License

MIT — 随便用，随便改，但出问题别找我 😄
第三方库：[nlohmann/json](https://github.com/nlohmann/json)（MIT），详见 [NOTICE](NOTICE)。

---

*感谢你看到这里。如果这个小项目对你有一点帮助，那就是它的存在意义。*

**邮箱**：le318639@gmail.com
