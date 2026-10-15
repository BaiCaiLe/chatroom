# ONBOARDING —— 把这个项目当成别人的开源项目重新上手

> 写给未来的自己：放了一段时间回来、给同学讲之前、或者动手把它改造成五子棋/卡牌服务器之前，按这份指南走一遍。
> 代码量：服务端 3609 行（真正要精读的约 1800）+ 客户端 2471 行，一周内可以全部读完。

---

## 0. 先读文档（注意新旧，别被 README 骗了）

| 文档 | 最后更新 | 怎么用 |
|---|---|---|
| `PROTOCOL.md` | 最新 | **第一遍就读**。服务端和客户端的共同语言，所有交互一问一答都对得上 |
| `ONBOARDING.md`（客户端仓库） | 最新 | **客户端的对应指南**，从零讲"纯代码建 UI"（本项目主窗口没用 Designer），先看它 |
| `ARCHITECTURE.md`（客户端仓库） | 09-15 | 客户端精读教材，写得很细。**但不含 9-23 的转让/解散和 10-11 的管理员两轮，6.1 的布局图是旧版**，第 6 节 MainWindow 要对照最新代码看 |
| `ADMIN_MODULE.md` | 最新 | 最近一轮管理员模块的变更记录，第 5 节有 7 条可迁移到游戏服务器的设计 |
| `README.md` | 08-22 | ⚠️ 描述的是纯命令行 MVP 时代，Roadmap 里"未来会加数据库、线程池、QT 客户端"**现在全都有了**。当历史看，别当现状 |
| `CONTRIBUTING.md` | 08-22 | 同上，过时 |

---

## 1. 三遍读法

| | 目的 | 耗时 | 产出 |
|---|---|---|---|
| 第一遍 | 跑起来，用一遍 | 半天 | 用户视角的功能地图 |
| 第二遍 | 模块通读 | 1-2 天 | 每个文件一句话说得清职责 |
| 第三遍 | 精读 4 个核心 + 动手 | 按需 | 能改、能讲、能迁移 |

### 第一遍：跑起来（半天）

```bash
# 服务端（WSL）
cd ~/chatroom/server && make -j4 && ./chat_server   # 前台跑，Ctrl+C 退出（退出时自动保存状态）

# 客户端（Windows）：Qt Creator 打开，或命令行
cd /d/QtProject/chatroom-client
PATH="/c/Qt/Tools/mingw1310_64/bin:$PATH" /c/Qt/Tools/mingw1310_64/bin/mingw32-make.exe -f Makefile.Debug -j4
```

开**两个**客户端实例，把功能全点一遍：注册登录 → 建房 → 进房 → 聊天 → 私聊 → 改主题 → 设密码 → 锁房 → 设/撤管理员 → 踢人 → 转让房主 → 解散。每做一步看一眼服务端终端打了什么日志。

验证协议层可以跑 `bash ~/chatroom/run_smoke.sh`（73 项检查）。注意它会**清空测试数据并重启服务器**，手动玩之前别跑。

### 第二遍：模块通读（1-2 天）

核心方法：**先读数据结构，再读代码**。`common.h` + `globals.h` 里的几个结构体和六张哈希表，就是整个服务器的全部状态；理解了"哪张表存什么、哪把锁保护哪张表"，一半的代码就自动读懂了。

**服务端阅读顺序**（标 ★ 的是必读）：

| 顺序 | 文件 | 行数 | 读什么 |
|---|---|---|---|
| 1 ★ | `common.h` | 80 | Client / Room / Connection / RoomSession 四个结构体。`recv_buffer` 和 `send_mtx` 解释了粘包与多线程发送 |
| 2 ★ | `globals.h` + `globals.cpp` | 98 | 六张哈希表（uid↔fd↔name、rooms、roomNameToId）+ 五把锁，注释里写了每把锁保护谁 |
| 3 ★ | `protocol.h` | 102 | 错误码表 + 应答信封，和 PROTOCOL.md 对照读 |
| 4 ★ | `serialized_executor.h` | 89 | 并发模型的灵魂，见精读任务 A |
| 5 ★ | `server.cpp` | 362 | `main()` 就是 reactor 循环：accept / 心跳超时 / 收包切行 / 派发给 executor；`cleanup_connection` 单独精读 |
| 6 ★ | `command_handler.cpp` | 894 | **不要通读**。挑四个代表：`cmd_chat`（无锁无库，最简）→ `cmd_join`（换房）→ `cmd_kick`（校验+锁的典型）→ `cmd_setadmin`（六道关卡，最完整） |
| 7 ★ | `room_manager.cpp` | 622 | 五个业务函数：`join_room` / `leave_room_initiative` / `leave_room_passive` / `transfer_owner` / `dissolve_room`，每个 30-60 行 |
| 8 | `net_send.cpp` | 108 | resp/event 怎么发出去；`get_name_of` 的坑（:103） |
| 9 | `database_manager.cpp` | 879 | 挑三个：`moveUserToRoom`（离开房间的唯一收口）、`loadRoomFixedMembers`（房间复活）、`dissolveRoom`。其余 SQL 同构可跳 |
| 略 | `threadpool.*` / `client_manager.*` | ~150 | 通用件，扫一眼即可 |

**客户端阅读顺序**：先读客户端仓库的 `ONBOARDING.md`（客户端上手指南，含"纯代码建 UI"速成课和三个状态中枢的地图），再拿 `ARCHITECTURE.md` 当教材细读（第 4 章 ClientCore → 第 6 章 MainWindow → 第 7 章数据流）。注意 ARCHITECTURE.md 不含 9-23 转让/解散和 10-11 管理员两轮，6.1 布局图也是旧版，要对照最新代码。旧控制台 `client.cpp` 可跳过。

### 第三遍：见第 3、4 节

---

## 2. 一条消息的一生（读代码前先背下来）

```
Qt 输入框回车
→ mainwindow.cpp sendMessage()            [客户端 UI 线程]
→ clientcore.cpp 序列化成一行 JSON + '\n' 发出
→ TCP
→ server.cpp:310 按 '\n' 切行              [服务端主线程，epoll_wait 返回后]
→ server.cpp:326 executor.submit(uid, …)   同一用户的包排进同一条队列
→ command_handler.cpp cmd_chat             [4 个 worker 线程之一]
→ room_manager.cpp broadcast_to_room       房内逐人发 event（排除发送者）
→ 对端 clientcore.cpp 按 '\n' 切行 → dispatch
→ 对端 mainwindow.cpp appendLine           [对端 UI 线程]
```

这一路跨了两个客户端的 UI 线程 + 服务端主线程 + worker 线程，中途每一跳都可能"数据只到了一半"——粘包、锁、串行化全是为这条链路服务的。

---

## 3. 代码里看不出来的 9 条约定（每条对应一个真实踩过的坑）

1. **同一用户的命令必须串行**（`serialized_executor.h`）。不串行的话，git 历史里 `4ce373b` 那轮修的 7 个并发 bug 全会回来。
2. **锁顺序：`rooms_mtx` → 房间自己的 `mtx`**；持房间锁时**禁止**调 `is_room_admin` / `broadcast_to_room`（它们内部会再拿房间锁，重入死锁）。`room_manager.cpp:241/253/316/328` 有同样的警示注释。
3. **先写库、成功再改内存**。`topic` / `setadmin` / `transfer` 都遵守，避免"库失败但内存已生效"的分叉。
4. **`event_room(..., -1)` = 广播含发起者**；提示只在事件里渲染一次，response 不再提示，否则客户端出两条重复系统消息。
5. **展示用的名单查库、不查内存**。`get_name_of`（`net_send.cpp:103`）只认本次进程登录过的人，其他人返回空串——离线管理员显示成空白就是这么来的。
6. **`moveUserToRoom` 是"离开房间"的唯一收口**：join 换房 / 被踢 / 主动离开 / 解散四条路径全走它（`room_manager.cpp:156/233/305/415`）。10-11 修的 `room_admins` 残留 bug，就是以前只在各路径清内存、漏了在这一个函数里清库。
7. **房间休眠 ≠ 删除**：全员离线时从内存摘除（`server.cpp:87-101`），数据库记录全在；下次有人 join 从库里复活（`loadRoomFixedMembers`）。
8. **登录恢复位置走 `updateUserRoom`，不走 `moveUserToRoom`**——所以断线重连不会误删管理员身份。
9. **协议没有请求 id**，客户端靠"同一用户命令串行执行"保证 response 与请求一一对应。

---

## 4. 精读清单（4 个任务，做完基本毕业）

### A. `serialized_executor.h` 全文（89 行，约 1 小时）
- 同一用户连发两条命令，第二条什么时候开始执行？不同用户的呢？
- `schedule_locked` 为什么必须在持 `mtx_` 时调用？
- `shutdown()` 在等什么？不等会发生什么（TSan 报过的 UAF）？

### B. `server.cpp` 的 `cleanup_connection`（44-139 行，约 1.5 小时，全项目最难的函数）
- 为什么先持共享锁读 uid/room 快照，最后才持独占锁 erase？
- "顶替检查"（superseded）防的是什么场景？（提示：同一账号重复登录踢旧连接）
- 76-102 行 C++17 `extract` 那段在解决什么？直接 `erase` 会怎样？

### C. `room_manager.cpp` 的 `join_room` 全路径（约 1.5 小时）
- 从收到 join 到房内他人收到 `member_join`，按获得顺序列出你路过的每一把锁。
- 房间休眠后的第一次 join，和平时 join 走的路径差在哪？
- `moveUserToRoom` 失败时为什么必须拒绝进房，不能"内存先改、库慢慢补"？

### D. `clientcore.cpp` 的收包到分发（约 100 行）
- 粘包/半包在哪处理？为什么一条不丢？
- response 和 event 为什么分两路分发？
- `roomChanged` 为什么必须恰好触发一次？（提示：`onRoomChanged` 会清空消息区，重复触发会吞掉刚显示的提示）

---

## 5. 动手练习（从易到难）

1. **破坏实验**（半小时）：注释掉 `cmd_kick` 里的一条校验 → `bash run_smoke.sh` → 看哪条检查红。每条校验都对应一个会翻车的场景，红的那条就是答案。做完恢复。
2. **加一条自己的测试**（半小时）：给 `smoke_test_rooms.py` 加个你怀疑没拦住的行为，先猜结果再跑。猜错的地方就是理解盲区。（比如：被踢出未锁定的房间后立刻重新 join，应该成功吗？）
3. **全链路加一个最小命令**（半天，强烈推荐）：加 `/roll` 掷骰子——房内任何人发 → 服务端掷 1-6 → 广播全房 → 客户端显示"xx 掷出了 5"。要动 `PROTOCOL.md`、`command_handler.cpp`、`clientcore.*`、`mainwindow.cpp` 四处。这就是未来五子棋"房内广播一个游戏事件"的最小预演，客户端侧怎么扩展 `ARCHITECTURE.md` 9.1 有完整模板（它举的例子恰好是"禁言"）。
4. **对着 git log 讲一遍历史**（1 小时）：从 `1b595ce` 到现在十几个 commit，每个标题都是一步演进（连接管理 → 线程池 → 并发 7 bug → extract → JSON 协议 → 房主功能 → 管理员）。能对着每个标题说出"这轮在解决什么矛盾"，这个项目就真正是你的了。给同学讲之前尤其值得做。

---

## 6. 自测题（答案全在代码里）

1. 同一账号开两个客户端，服务端会发生什么？（`server.cpp` 的 superseded 逻辑）
2. 房主离线、房间休眠后，另一个成员 join 会发生什么？
3. 被踢和主动离开分别走哪个函数？它们最后都调用了谁？
4. `list` 应答里 `admins` 查库、`online` 查内存，为什么不一致？
5. 房间解散后立刻重建同名房间，之前离线的老成员会出现在新房里吗？
6. 心跳超时后服务端做了哪几件事？客户端靠什么感知？
7. 转让房主后，新房主的管理员身份还在吗？老房主还能解散房间吗？
8. 协议没有请求 id，客户端怎么知道哪条 response 对应哪条请求？

---

最后一句：这个项目的骨架——reactor + 按用户串行的执行器 + 房间会话 + 内存/库双写——就是你以后五子棋、卡牌服务器的骨架。第 4 节的四个精读做完，等于把模板的每个零件都拆装过一遍，到时候"迁移"就不是重写，是换业务层。
