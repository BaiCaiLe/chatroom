# 小战士聊天室 💬

> 一个用 C++ 手写的命令行聊天室，也是一个适合新手学习的 epoll 网络编程实战项目。
>
> 目标是把它做成**可产品级**的聊天室——目前是 MVP，未来会逐步加入数据库、线程池、Redis、WebSocket、QT 客户端。

[![Platform](https://img.shields.io/badge/Platform-Linux%20%7C%20macOS%20%7C%20Unix-blue.svg)](https://github.com/BaiCaiLe/chatroom)
[![C++](https://img.shields.io/badge/C%2B%2B-17-blue.svg)](https://github.com/BaiCaiLe/chatroom)
[![License](https://img.shields.io/badge/License-MIT-green.svg)](LICENSE)

---

## 🌟 简介

这个项目是我学习 **Unix 网络编程** 过程中的完整练习。

没有用到任何高级框架，原汁原味地写了：

- `socket()` / `bind()` / `listen()` / `accept()` — 基础 socket 通信
- `epoll_create()` / `epoll_wait()` — I/O 多路复用，单线程管理上千连接
- `fcntl()` 设置非阻塞模式
- `send()` / `recv()` 处理 TCP 流，手动处理粘包
- JSON 协议、状态机、心跳超时、权限分层……

使用AI辅助代码补全，而非AI agent或者 vibecoding

> 小战士的意思就是：不是大佬，但一直在往前走。 🚶‍♂️

---

## ⚡ 快速开始

### 依赖

- g++ 支持 C++17
- Linux / macOS / 其他 Unix 系统
- **nlohmann/json**（header-only，一行命令搞定）

> ⚠️ 本项目不提交 `json.hpp`，clone 后请先安装依赖，再编译：
>
> ```bash
> # Linux (Debian/Ubuntu)
> sudo apt install nlohmann-json3-dev
>
> # macOS
> brew install nlohmann-json
>
> # 或直接下载到项目目录
> curl -sS https://raw.githubusercontent.com/nlohmann/json/develop/single_include/nlohmann/json.hpp -o json.hpp
> curl -sS https://raw.githubusercontent.com/nlohmann/json/develop/single_include/nlohmann/json.hpp -o server/json.hpp
> ```

### 1. 克隆项目

```bash
git clone https://github.com/BaiCaiLe/chatroom.git
cd chatroom
```

### 2. 编译服务端

```bash
cd server
make
```

### 3. 编译客户端

```bash
cd ..
make
```

### 4. 准备数据库并启动服务端（新终端）

数据库口令不写进代码，走环境变量：

| 变量 | 必填 | 默认值 |
|------|------|--------|
| `CHATROOM_DB_PASSWORD` | 是 | 无，缺了服务端拒绝启动 |
| `CHATROOM_DB_HOST` | 否 | `tcp://127.0.0.1:3306` |
| `CHATROOM_DB_USER` | 否 | `chatuser` |
| `CHATROOM_DB_NAME` | 否 | `chatroom` |

首次部署还需要一个只对 `chatroom` 库有权限的数据库账号（密码自己定）：

```sql
CREATE USER 'chatuser'@'localhost' IDENTIFIED BY '换成你的强密码';
GRANT ALL PRIVILEGES ON chatroom.* TO 'chatuser'@'localhost';
```

```bash
# 建库建表（会清空数据）
mysql --default-character-set=utf8mb4 -u chatuser -p < init_db.sql

export CHATROOM_DB_PASSWORD='你的数据库密码'
cd server
./chat_server
```

> 本地开发可以把 `export` 放进 `chatroom/.env.local`，启动前 `set -a; . ./.env.local; set +a`；该文件已在 `.gitignore` 里。线上用 systemd 的 `EnvironmentFile=` 注入，别写回源码。

看到以下输出说明启动成功：

```
聊天室服务器启动：明文 8009（仅本机）/ TLS 9443，等待连接...
```

### 5. 启动客户端（新终端）

```bash
./client
```

按提示输入用户名和密码即可登录。

---

## 📖 使用指南

### 认证规则

- 用户名：3~10 位，仅字母和数字
- 密码：6~10 位，仅字母和数字
- 同一账号后登录会踢掉前一个连接

### 通用命令

| 命令 | 说明 |
|------|------|
| 直接发送消息 | 在当前房间聊天 |
| `/list` | 大厅查看所有房间 / 房间里查看成员 |
| `/join 房间名 [密码]` | 加入某个房间 |
| `/create 房间名` | 创建新房间（自动进入） |
| `/leave` | 离开当前房间，回到大厅 |
| `/prv 用户名 消息` | 私聊某人 |
| `/info` | 查看当前房间信息 |
| `/cgpsw 新密码` | 修改自己的密码 |
| `/exit` | 退出聊天室 |
| `/help` | 显示所有命令 |

### 房主专属命令

| 命令 | 说明 |
|------|------|
| `/psw 新密码` | 修改房间密码 |
| `/lock on` | 锁定房间（他人无法加入） |
| `/lock off` | 解锁房间 |
| `/topic 新主题` | 修改房间主题 |
| `/setadmin 用户名` | 设置管理员 |
| `/unsetadmin 用户名` | 取消管理员 |
| `/kick 用户名` | 踢出用户 |

> 管理员可使用 `/kick`、`/topic`。

---

## 🗂️ 项目结构

```
chatroom/
├── client.cpp              # 客户端主程序（TCP + 多线程收发 + 心跳）
├── Makefile                # 客户端构建脚本
├── json.hpp                # nlohmann/json 单头文件库（两端共用）
├── .gitignore
│
└── server/
    ├── server.cpp          # 服务端主程序（epoll 事件循环）
    ├── server.h            # 函数声明
    ├── common.h            # 数据结构定义
    ├── globals.h/cpp       # 全局变量 + JSON 持久化
    ├── client_manager.h/cpp    # 客户端连接管理
    ├── room_manager.h/cpp      # 房间管理
    ├── command_handler.h/cpp   # 命令分发 + 认证 + 包处理
    ├── users.json          # 用户数据持久化
    ├── rooms.json          # 房间数据持久化
    ├── Makefile
    └── .gitignore
```

---

## 🔧 技术栈

| 技术 | 用途 |
|------|------|
| C++17 | 核心语言 |
| POSIX Socket | TCP 网络通信 |
| **epoll** | Linux 高性能 I/O 多路复用 |
| pthread | 多线程（客户端） |
| [nlohmann/json](https://github.com/nlohmann/json) | JSON 协议序列化/反序列化 |
| JSON 文件持久化 | 用户 + 房间数据持久化 |
| Makefile | 构建 |

> ℹ️ 本项目使用了 [nlohmann/json](https://github.com/nlohmann/json)，遵循 MIT 协议，详见 [NOTICE](NOTICE)。

---

## 📡 通信协议

基于 TCP，JSON 消息以 `\n` 分割：

```json
{"type":"auth","username":"admin","password":"123456"}
{"type":"chat","message":"大家好！"}
{"type":"join","args":{"room":"游戏房","pwd":"abc123"}}
{"type":"ping"}
```

---

## 🗺️ Roadmap

这个项目正在持续演进，目标是从学习项目成长为一个可产品级的聊天室后端：

- [ ] **配置文件支持** — 告别硬编码，支持 YAML/JSON 配置文件
- [ ] **线程池** — 用线程池替代每次 new thread，提升并发性能
- [ ] **MySQL 数据库** — 用户、房间数据迁移到 MySQL，支持分页查询和历史消息
- [ ] **Redis 缓存** — 在线状态、uid↔fd 映射、房间信息缓存
- [ ] **WebSocket 支持** — 浏览器直接访问，不用装客户端
- [ ] **QT 客户端** — 独立 GUI 客户端，支持表情、图片、文件传输
- [ ] **密码加密** — bcrypt 替代明文存储
- [ ] **日志系统** — 结构化日志，方便排查问题
- [ ] **单元测试** — 保证核心逻辑正确性

---

## 🔑 服务端架构亮点

### epoll 事件驱动

单线程 `epoll_wait` 管理所有连接，无需为每个客户端开线程，**一个线程可管理成百上千个连接**。

### 连接状态机

`PHASE_AUTH`（待认证） → `PHASE_ACTIVE`（已登录），未认证时只接受 `auth` 请求。

### 粘包处理

每个 `Connection` 维护 `recv_buffer`，按 `\n` 分割完整 JSON 包。

### 心跳超时

客户端每 20 秒发一次 `ping`，服务端超过 30 秒无响应自动断开。

### 顶号处理

同一账号再次登录时，旧连接自动断开。

### 权限分层

房主 > 管理员 > 普通用户，房主离开时自动移交。

### 数据持久化

`SIGINT`/`SIGTERM` 时自动保存到 JSON 文件，启动时自动恢复。

---

## 📝 License

MIT — 随便用，随便改，但出问题别找我 😄

---

*感谢你看到这里。如果这个小项目对你有一点帮助，那就是它存在的意义。*

*有问题或建议，欢迎提 Issue，也可以在 GitHub 上给我发消息。* 🙏

**邮箱**：le318639@gmail.com
