# 管理员模块 —— 本轮改动说明

> 日期：2026-10-11
> 范围：服务端（WSL `~/chatroom/server`）+ Qt 客户端（`D:\QtProject\chatroom-client`）+ 协议文档 + 冒烟测试
> 结论：管理员从"半残的隐藏功能"变成**服务端强校验、客户端可见可控**的完整角色体系；73 项冒烟检查全通过

---

## 1. 最终的权限模型

| 操作 | 房主 | 管理员 | 普通成员 |
|---|---|---|---|
| `topic` 改主题 | ✅ | ✅ | ❌ |
| `kick` 踢人 | ✅ 任何人 | ✅ 仅普通成员 | ❌ |
| `info` 看真实房间密码 | ✅ | ✅ | ❌（只给 `has_password`） |
| `psw` 改房间密码 / `lock` 锁房 | ✅ | ❌ | ❌ |
| `setadmin` / `unsetadmin` | ✅ | ❌ | ❌ |
| `transfer` 转让房主 / `dissolve` 解散房间 | ✅ | ❌ | ❌ |

三条不变量：

1. **管理员身份是"房间内"的概念**，离开房间（主动离开 / 被踢 / 房间解散）即失效，重新进房不恢复。
2. **房主与管理员互斥**：转让房主时会清掉新房主的管理员身份（`room_manager.cpp:361-362`，上一轮已有），所以 `list` 的 `admins` 里不会出现房主。
3. **权限只在服务端生效**，客户端禁用按钮只是体验优化，不是安全边界。

---

## 2. 排查出的 5 个问题与修法

### 问题 1：`setadmin` 几乎没有校验

**现象**：原实现只判断 `is_room_owner(room_id, idx) && args.contains("user")`，其余全不管。可以：

- 在大厅里执行（`room_id == defaultRoomId`），往大厅的 `admins_uid` 里塞人
- 把**自己**（房主）设成管理员
- 把**别的房间的人**、甚至**从没进过这个房间的人**设成本房管理员 —— 库里直接留下脏 `room_admins` 行
- 失败和成功返回同一句"状态错误，无法设置管理员"，客户端无法区分

**根因**：这个命令是早期照着 `cmd_topic` 抄的骨架，一直没补业务校验。

**修法**：`command_handler.cpp:390-441`（`cmd_setadmin`）、`command_handler.cpp:446-493`（`cmd_unsetadmin`）整体重写，按固定顺序六道关卡：

| 顺序 | 校验 | 失败错误码 |
|---|---|---|
| 1 | `room_id == defaultRoomId` → 大厅没有管理员 | `NOT_IN_ROOM` |
| 2 | 没带 `user` 或空串 | `PARAM_ERROR` |
| 3 | 不是房主 | `PERMISSION_DENIED` |
| 4 | `get_uid_by_username` 查不到 | `NO_SUCH_USER` |
| 5 | 目标是自己 | `CANNOT_TARGET_SELF` |
| 6 | `!is_room_member(room_id, target_uid)` → 不在本房间 | `NO_SUCH_USER` |

第 6 条特意用 `is_room_member` 而不是 `get_current_room_id`：前者会回落到数据库 `loadRoomFixedMembers`，所以**离线的固定成员也算成员**，房主可以给暂时掉线的人授权 / 撤权；后者对离线用户返回 -1，会把这种正常操作误判成"不在本房间"。

### 问题 2：设 / 撤管理员不广播，全房无人知情

**现象**：只有操作者收到一条 `response`，被设的人和其他成员完全不知道权限变了。客户端的角色按钮因此不会刷新（详见问题 4）。

**修法**：`command_handler.cpp:438-439` / `490-491` 新增 `event_room(room_id, "admin_changed", {user, is_admin, by}, -1)`。

`exclude_uid` 传 `-1` = **含发起者自己**，和 `owner_changed` / `room_dissolved` 保持一致。这样提示只需在事件里渲染一次；对应地，`mainwindow.cpp` 的 `onCommandResponse` 里删掉了 `setadmin` / `unsetadmin` 的成功提示分支（注释见 `mainwindow.cpp:620-621`），否则界面上会出现两条重复的系统消息。

### 问题 3：`room_admins` 残留行 → 管理员身份"复活"

**现象**：离开房间时内存里 `admins_uid.erase()` 了（`room_manager.cpp:255` 被踢、`:329` 主动离开），但**数据库的 `room_admins` 行没删**。后果分两种：

- 房间一直活着：表现正常，看不出来
- 房间休眠后复活：`loadRoomFixedMembers` 会从 `room_admins` 把管理员名单读回来（`database_manager.cpp:208`），**早已离开房间的人被恢复成管理员**

也就是说"同一个人离开后再进来还是不是管理员"，取决于房间中间有没有休眠过 —— 一个典型的状态不一致 bug。

**修法**：`database_manager.cpp:524-533`，在 `moveUserToRoom` 的事务里加第 2.1 步 `DELETE FROM room_admins WHERE room_id = ? AND user_id = ?`。

放在 `moveUserToRoom` 而不是各个调用点，是因为 join（`room_manager.cpp:156`）、`leave_room_passive`（被踢，`:233`）、`leave_room_initiative`（主动离开，`:305`）、`dissolve_room`（`:415`）**四条路径全都经过它**，一处修改覆盖全部离开场景。且它本来就在事务里，和 `DELETE room_members` 同生共死，不会出现"成员删了管理员没删"的半截状态。

> 登录走的是 `updateUserRoom` 而不是 `moveUserToRoom`，所以重连回原房间**不会**误删管理员身份。

### 问题 4：客户端完全不知道谁是管理员

**现象**：`list` 应答里没有管理员数据，成员列表不显示身份，`updateMemberButtons` 对所有按钮一视同仁地启用 —— 普通成员点"转让房主""解散房间"也能点，只能等服务端报错。

**修法**（服务端下发 + 客户端消费）：

- 服务端：`room_manager.cpp:528-531` 查库取管理员名单，`537-546` 在 `list` 应答里加 `admins` 字段
- 新增 DB 辅助函数：`database_manager.h:75-76` 声明、`database_manager.cpp:815-840` 实现 `getRoomAdminNames`，SQL 为 `SELECT u.name FROM room_admins ra JOIN users u ON ra.user_id = u.uid WHERE ra.room_id = ?`
- 客户端：`mainwindow.cpp:708-745` `updateMemberList` 填 `m_adminNames`（`716-719`）并给成员标签加 `(管理员)`（`730-732`）；`mainwindow.cpp:753-781` `updateMemberButtons` 按角色全量门禁

**为什么管理员名单要查库、不能用 `get_name_of(uid)`**：`get_name_of`（`net_send.cpp:103`）读的是内存 `uid_to_name` 表，**本次进程没登录过的用户查不到，返回空串**。内存 `admins_uid` 只有 uid，离线管理员会显示成空白项。`all` 成员列表早就因为同样的原因走了 `getRoomAllMemberNames` 查库，这里保持一致。

**身份清理的三个时机**（漏一个就会出现"换房后按钮权限串台"）：

| 位置 | 时机 |
|---|---|
| `mainwindow.cpp:514` | `onRoomChanged` 进入房间 |
| `mainwindow.cpp:543` | `setRoomChrome` 回大厅 |
| `mainwindow.cpp:716` | 每次收到 `list` 应答时重建 |

**权限变更后的刷新链路**：`admin_changed` event → `clientcore.cpp:434-437` 发 `adminChangedEvent` 信号（声明在 `clientcore.h:83`）→ `mainwindow.cpp:429-440` 打印提示 + `m_core->requestList()` → 新的 `list` 应答带回 `admins` → 成员标签和所有角色按钮刷新。选择"重新拉一次 list"而不是本地增删名单，是因为服务端才是权限的唯一事实来源，本地推算迟早会和它分叉。

### 问题 5：旧控制台客户端的帮助文案与服务端相反

**现象**：早期的命令行客户端 `client.cpp` 的 `show_cmd()` 里写 `/psw ... （房主或管理员可用）`、`/topic ... （仅房主可用）`，而服务端实际是 `psw` 仅房主（`command_handler.cpp:271`）、`topic` 房主或管理员（`command_handler.cpp:336`）—— **两条都说反了**。

**处理**：当时改的是那个命令行客户端的文案。该客户端已在后续整理中整体移除，现在只有 Qt 客户端，这里留作记录。原代码可在仓库历史里找回。

---

## 3. 完整改动清单

### 服务端（`~/chatroom/server`）

| 文件:行号 | 改动 |
|---|---|
| `database_manager.h:75-76` | 新增 `getRoomAdminNames(int, vector<string>&)` 声明 |
| `database_manager.cpp:815-840` | 新增 `getRoomAdminNames` 实现：`room_admins JOIN users` 取用户名（含离线） |
| `database_manager.cpp:524-533` | `moveUserToRoom` 事务内新增第 2.1 步：`DELETE FROM room_admins`，清掉离开者的管理员残留行 |
| `room_manager.cpp:528-531` | `get_room_member_list` 调 `getRoomAdminNames` 查库取管理员名单 |
| `room_manager.cpp:537-546` | `list` 应答新增 `admins` 字段 |
| `command_handler.cpp:359-385` | `cmd_info` 按权限分级返回：房主/管理员得 `password`，普通成员得 `has_password`（分支在 `375-383`） |
| `command_handler.cpp:390-441` | `cmd_setadmin` 重写：六道校验 + 先写库后改内存 + `admin_changed` 全房广播 |
| `command_handler.cpp:446-493` | `cmd_unsetadmin` 重写：与上面对称 |
| `Makefile:3` | `CXXFLAGS` 加 `-O2`（上一轮 B 项，本轮一并回归验证） |

**`cmd_info` 的权限判断必须放在房间锁释放之后**（`command_handler.cpp:376` 的注释）：`is_room_owner` / `is_room_admin` 内部自己会加房间锁（`room_manager.cpp:580-585`），持锁再调就是重入死锁。这是本项目反复踩过的坑，`room_manager.cpp:241`、`253`、`316`、`328` 都有同样的警示注释。

**写库顺序**：`cmd_setadmin` / `cmd_unsetadmin` 都是**先 `addAdmin` / `removeAdmin` 写库，成功了才改内存 `admins_uid`**（`command_handler.cpp:425-434`、`479-487`），失败直接回 `DB_ERROR`。和 `cmd_topic`、`transfer_owner` 保持同一约定，避免"库里没写进去但内存已生效"的分叉状态。

### 客户端（`D:\QtProject\chatroom-client`）

| 文件:行号 | 改动 |
|---|---|
| `clientcore.h:83` | 新增信号 `adminChangedEvent(user, isAdmin, by)` |
| `clientcore.cpp:434-437` | `handleEvent` 新增 `admin_changed` 分支 |
| `mainwindow.h:14` | 新增 `#include <QStringList>` |
| `mainwindow.h:74-75` | `updateMemberList` 签名加第 4 个参数 `const QJsonArray &admins` |
| `mainwindow.h:142` | 新增成员 `QStringList m_adminNames` |
| `mainwindow.cpp:429-440` | `setupConnections` 接 `adminChangedEvent`：打印提示 + 对自己额外提示 + `requestList()` |
| `mainwindow.cpp:514` | `onRoomChanged` 进房时 `m_adminNames.clear()` |
| `mainwindow.cpp:543` | `setRoomChrome` 回大厅时 `m_adminNames.clear()` |
| `mainwindow.cpp:576-577` | `list` 应答把 `data["admins"]` 传进 `updateMemberList` |
| `mainwindow.cpp:588-604` | 房间信息弹窗按 `password` / `has_password` 分支显示 |
| `mainwindow.cpp:620-621` | 注释更新；`onCommandResponse` 删除 `setadmin` / `unsetadmin` 成功提示分支（改由事件渲染） |
| `mainwindow.cpp:708-745` | `updateMemberList` 实现：重建 `m_adminNames`（`716-719`）、成员标签加 `(管理员)`（`730-732`） |
| `mainwindow.cpp:753-781` | `updateMemberButtons` 重写：踢人/设撤管理员/转让/解散/主题/密码/锁定 全量角色门禁 |
| `client.cpp:311,313` | 遗留控制台客户端帮助文案纠正（`psw` 仅房主、`topic` 房主或管理员） |

`updateMemberButtons` 的门禁规则（`mainwindow.cpp:769-780`）：

```
私聊         选中他人即可
踢人         房主 → 任何人；管理员 → 仅"既不是房主也不是管理员"的目标
设管理员     房主 且 目标还不是管理员
撤管理员     房主 且 目标已经是管理员
转让房主     房主 且 选中他人
解散房间     房主
改主题       房主 或 管理员
改密码/锁定  房主
```

### 文档

| 文件:行号 | 改动 |
|---|---|
| `PROTOCOL.md:191-204`（§3.8） | `list` 成员应答示例加 `admins`，补 4 条字段说明 |
| `PROTOCOL.md:228-229`（§3.10 表格） | `setadmin` / `unsetadmin` 错误码补全为 6 种 |
| `PROTOCOL.md:233-246`（§3.10） | 新增"设管理员/取消管理员"说明段 + **权限对照表** |
| `PROTOCOL.md:288`（§4） | event 总表新增 `admin_changed` 行（`user, is_admin, by`） |
| `PROTOCOL.md:320,322,323`（§5） | `NOT_IN_ROOM` / `CANNOT_TARGET_SELF` / `NO_SUCH_USER` 含义修订 |
| `PROTOCOL.md:391-407`（§6.5） | 新增"设 / 撤管理员"交互时序图 |

两份 `PROTOCOL.md` 内容一致，仅换行符不同（服务端 LF / 客户端 CRLF）：
`~/chatroom/PROTOCOL.md`、`D:\QtProject\chatroom-client\PROTOCOL.md`

### 测试

| 文件:行号 | 改动 |
|---|---|
| `smoke_test_rooms.py:236-338` | 新增"管理员体系"测试块，22 项检查 |

---

## 4. 测试结果

```
bash run_smoke.sh   →  ALL PASS（73 项检查：基础 7 + 房间流转 66）
```

管理员块 22 项覆盖：

- **正常流**：设管理员回执 + A/B 双方都收到 `admin_changed(is_admin=true)`；`list.admins` 含 B
- **拒绝路径**：用户不存在 / 目标是自己 / 目标不在本房间 / 缺参数 / 管理员自己设管理员
- **权限边界**：管理员能改主题；不能踢房主；不能改房间密码
- **撤销**：回执 + `admin_changed(is_admin=false)` + `list.admins` 不再含 B + 撤销后改主题被拒
- **问题 3 的回归**（关键）：再设 B 为管理员 → B 主动离开 → `list.admins` 不含 B → B 重新进房 → **仍不是管理员**，改主题仍被拒

`info` 密码分级 3 项（上一轮 A 项，本轮一并回归）：房主可见明文、管理员可见明文、普通成员只有 `has_password`。

**待你手动验证的 UI 部分**（冒烟测试只覆盖协议层）：

1. 成员列表的 `(管理员)` 标签是否正确显示、离线管理员是否显示成用户名而不是空白
2. 普通成员 / 管理员 / 房主三种身份下，各按钮的灰化状态是否符合上表
3. 被设为管理员的瞬间，按钮是否**立刻**解禁（不用手动点刷新）
4. 房间信息弹窗：房主/管理员看到明文密码，普通成员看到"已设置（内容仅房主/管理员可见）"

> 编译客户端需要先把 Qt 的 MinGW 加进 PATH，否则会捡到 `D:\mingw64\bin\g++`（GCC 8.1.0），编不过 Qt 6.11.2 的头文件：
> `PATH="/c/Qt/Tools/mingw1310_64/bin:$PATH" /c/Qt/Tools/mingw1310_64/bin/mingw32-make.exe -f Makefile.Debug -j4`

---

## 5. 迁移到未来游戏服务器时可直接复用的部分

聊天室是模板，下面这几条是与业务无关的骨架，做五子棋 / 桌游卡牌时可以照搬：

1. **"房间 + 角色"两层结构**：`RoomSession` 里 `owner_uid` + `admins_uid` 的组合，换成棋盘游戏就是"房主 + 裁判/副房主"，换成卡牌就是"房主 + 观察者管理"。角色集合放在会话对象里、按房间锁保护，这套结构不用动。
2. **权限校验的固定六段式**：位置 → 参数 → 权限 → 目标存在 → 目标非自己 → 目标在同房间。任何"对房间内某人做操作"的命令都能套这个顺序，错误码也就跟着定了。
3. **`event_room(..., -1)` 含发起者的广播约定**：状态变更一律广播给全房（包括操作者自己），提示只在事件里渲染一次，`response` 只表示"命令被受理"。这条约定消除了本轮和上一轮反复出现的"两条重复系统消息"问题。
4. **变更后重新拉全量列表，而不是本地增量推算**：`admin_changed` → `requestList()`。服务端是唯一事实来源，客户端不算权限。房间状态越多（游戏里会多出手牌、回合、座位），这条越重要。
5. **先写库、成功再改内存**：崩溃或写库失败时不会出现内存与库分叉。
6. **跨进程生命周期的一致性**：内存态与数据库态必须同时更新（问题 3 的本质）。游戏服务器里对应的坑是"对局结束后残留的座位/状态行"，同样要在**唯一的收口函数**里清理（这里是 `moveUserToRoom`），而不是在每个调用点各清一次。
7. **展示用的名字一律查库，不用内存名字表**：`get_name_of` 只对本次进程登录过的用户有效。凡是"含离线的名单"（成员、管理员、历史记录、战绩），都得走 JOIN。

---

## 6. 本轮记录但未修的问题

按你的要求只记录、不顺手修，等排期：

| 项 | 位置 | 说明 |
|---|---|---|
| `updateUserRoom` 日志误报 | `database_manager.cpp:164` | MySQL 把值改成同一个值时 `affected_rows = 0`，于是打出 `[Database] 未找到 uid=N 的用户`。调用方 `server.cpp:106` 忽略返回值，功能无影响，纯噪音（冒烟测试尾部那条就是它） |
| `args[...].get<std::string>()` 类型不符会抛异常 | 所有 `cmd_*` | 客户端传 `{"user":123}` 这类错类型参数时的行为未验证；`handle_packet` 是否有兜底 try/catch 也还没确认 |
| 数据库凭据硬编码两处 | `server.cpp:146`、`database_manager.cpp:870` | 待挪到配置/环境变量（`run_smoke.sh:3` 里也有一份） |
| TCP 明文传输 | 全局 | 待上 TLS |
| 压测基线 / 多 reactor | 架构 | 你已明确推迟 |

---

## 7. 补做：登录密码哈希（argon2i）

§6 里"登录密码明文存库"那项的落地。线上传输不变（仍明文，TLS 另议），只改落库形态。

**改动清单**：

| 位置 | 改动 |
|---|---|
| `server/password_hasher.h/.cpp`（新增） | 三个函数：`hash`（libsodium `crypto_pwhash_str`，argon2i interactive 参数）、`verify`（`crypto_pwhash_str_verify`）、`isHashed`（`$argon2` 前缀判断）。libsodium 只允许在这个模块出现 |
| `server/Makefile:3-7,9,17,37` | 加 `password_hasher.cpp`、`SODIUM_DIR`（头文件路径）、`LDLIBS`（`-L ... -lsodium`）；普通版和 tsan 版链接行都加，否则 `make tsan` 链接失败 |
| `server/command_handler.cpp:681-688`（注册） | 原：明文 password 直接 `registerUser` INSERT。现：先 `hash()`，失败按注册失败处理，入库即哈希 |
| `server/command_handler.cpp:744-755`（登录） | 原：`client.password == password` 明文比对。现：`isHashed` 三分支——哈希走 `verify`；老明文比对通过后顺手 rehash 写回（升级失败不挡登录）；都不中回 WRONG_PASSWORD |
| `server/command_handler.cpp:618-622`（cgpsw） | 原：明文 UPDATE。现：先 `hash()` 再 UPDATE |
| `run_smoke.sh:31-37` | 收尾加落库断言：查 `smokeaaa` 的 password 必须是 `$argon2` 开头 |
| `database_manager.cpp:35-58` `getUserPassword` | 死代码（无调用者），记录不动 |

**依赖**：`sudo` 无密码权限装不了 `libsodium-dev`，改为 `apt-get download libsodium-dev` + `dpkg -x` 免 sudo 解压到 `~/deps/libsodium/`（头文件 + 静态库）。解包目录里的 `.so` 是断链软链接（目标 `.so.23.3.0` 在运行时包里，没一起解包），最初 `-lsodium` 靠链接器静默回退吃到了 `libsodium.a`；发现后 Makefile 的 `LDLIBS` 已改成显式写死 `.a` 路径，静态链接从碰运气变成故意的（readelf 无 NEEDED 条目、nm 在二进制内查出 6 处 pwhash 符号可证）。运行期不需要任何 libsodium；副作用是换机器若不重编译，连依赖都不用装。

**老数据迁移**：无缝升级。登录时见 `$argon2` 前缀走 verify；没见前缀当明文比对，比对通过即 rehash 写回。现有账号零打扰，连"强制下线改密码"都不用。

**密码生命周期（改后）**：明文出生在客户端键盘 → TCP 传输（明文，TLS 另议）→ `command_handler.cpp:662` 解析 → :666 格式校验（6-10 位字母数字，明文）→ :744 附近 verify 消费掉 → 库里、`ClientInfo.password` 里只有哈希。明文唯一被消费的地方就是 auth handler 那一小段。

**踩坑记录**：

1. libsodium 1.0.18 的 `crypto_pwhash_str` 默认出 `$argon2i$`，前缀判断用 `$argon2` 同时兼容 argon2id。
2. `users.password` 列是 `varchar(255)`，够放（argon2i 串约 100 字符），不用 ALTER。
3. `command_handler.cpp:675` 会把 `client.password` 打进 stdout——改完之后打的是哈希不是明文，泄露危害降一档，但日志打凭据这个习惯本身仍要改（挪进 §6？不，这里记一笔即可）。

**验证**：`run_smoke.sh` 全绿（73 项原有 + 落库哈希断言）。迁移路径两条都跑到：老明文行首次登录自动升级（cleanup 不删 users 只重置房间，smokeaaa 就是老数据），已哈希行登录走 verify。

---

## 8. 补做：建房时 users.current_room_id 即时落库（崩溃一致性）

§6 里"建房不更新 `users.current_room_id`"那项的落地。和内存侧已修的问题（建房人没从大厅在线集合摘除，2026-10-19）同一个根源：create 路径搬人只搬了一半——`createRoom` 事务写了 rooms/room_members/room_admins 三张表，users 那张漏了。

**为什么平时看不出来**：客户端正常断线时，`server.cpp` 断线清理会补写 `updateUserRoom(uid, room_id)`，把 create 漏的这笔悄悄补上。只有进程崩溃（kill -9 / 断电）且人还在线时补写没机会跑，重登会把建房者恢复进大厅而不是自己的房间。joiner 不受影响（join 走 `moveUserToRoom` 即时落库），所以症状是"创建者重登落大厅、加入者重登回原房"的不一致。

**改动清单**：

| 位置 | 改动 |
|---|---|
| `server/command_handler.cpp:206-210`（cmd_create） | 发 create 响应之前补 `DatabaseHandler::getInstance().updateUserRoom(idx, new_id)`。放响应之前：客户端收到 create 成功时，库已同步完 |
| `smoke_test_crash.py`（新增） | setup：登录建房，打印 READY 后挂住连接等 shell 来 kill -9。不能提前 close——一断线，断线清理就把位置补写进库，旧代码也能通过测试；verify：重启后重登，断言恢复进 crashroom 而非大厅 |
| `run_smoke.sh` | 阶段 5：后台跑 setup → 轮询 READY → `kill -9 $SRV` → 重启（不清理数据库）→ verify → RC6。顺带加固：清理失败重试后中止、服务器启停从固定 sleep 改成等端口就绪（踩坑见下） |
| `cleanup_test_data.sql` | 三个 DELETE 加 `OR name='crashroom'`，UPDATE 重置 crashuser 的 current_room_id，保证每轮从大厅起步（否则上一轮残留的位置会让旧代码也"通过"） |

**验证**：`run_smoke.sh` 全绿。负路径验证过一次：把修复行注释掉重跑，verify FAIL（实际 room={'id': 0, 'is_lobby': True, 'name': '大厅'}），恢复后 PASS——测试确实卡在这个 bug 上，不是碰巧绿的。

**踩坑记录**：

1. 负路径验证第一轮拿到的是**假通过**：mysqld 恰好在那一刻重启（journal 里 19:23:49 stop / 19:24:01 start，和测试启动同一秒），`run_smoke.sh` 第一行清理命令连不上数据库，而 `2>/dev/null` 把错误吞了、也没查退出码——整轮测试对着上一轮的残留数据跑，崩溃 verify 对着旧 crashroom 通过了，差点得出"测试没卡住 bug"的错误结论。教训：测试脚本里吞掉关键操作的状态码，残留数据就会替你编结论。修法：清理失败先重试 15 秒（等 mysqld 就绪），仍失败就中止整轮。
2. 固定 `sleep 0.5` 重启服务器有 bind 竞争：旧进程收到 SIGTERM 后要保存状态再退出，超过 0.5 秒还没放掉 8009 端口时，新进程 bind 失败直接死，后续测试全部"连接被拒"。修法：`wait_port_free`（探 /dev/tcp 等端口真正释放）+ `start_server`（探到真的开始监听才继续，进程起了就死或 15 秒没监听就中止并打 server.log 尾部）。
