# 聊天室通信协议文档（Qt 客户端对接用）

> 版本：JSON 协议 v1（2026-09）
> 服务端实现：`server/protocol.h`（协议唯一事实来源）
> 传输层：TCP over TLS（原生 TLS1.2+），默认端口 `9443`；`8009` 是只绑本机的明文口，仅给冒烟测试和 stunnel 回连用

---

## 1. 分帧规则（怎么收包）

- 编码：**UTF-8**
- 分帧：**NDJSON** —— 每条消息是一行紧凑 JSON，以 `\n` 结尾
- 消息文本内的换行会被转义为 `\\n`，**一行内绝不会出现裸换行**，按 `\n` 切行永远安全
- TCP 是字节流，一次 `readyRead` 可能收到半条或多条消息，**必须用缓冲区按行切分**

Qt 收包参考写法：

```cpp
// 成员：QTcpSocket *sock; QByteArray buf;
connect(sock, &QTcpSocket::readyRead, this, [this]() {
    buf += sock->readAll();
    int idx;
    while ((idx = buf.indexOf('\n')) >= 0) {
        QByteArray line = buf.left(idx);
        buf.remove(0, idx + 1);
        if (line.trimmed().isEmpty()) continue;

        QJsonParseError err{};
        QJsonDocument doc = QJsonDocument::fromJson(line, &err);
        if (err.error != QJsonParseError::NoError) {
            qWarning() << "坏帧:" << err.errorString() << line;
            continue;   // 协议保证不出现；出现即视为异常
        }
        dispatch(doc.object());   // 见第 2 节：按 type 路由
    }
});
```

发送同理：`QJsonDocument(obj).toJson(QJsonDocument::Compact) + "\n"`。
（`Compact` 模式不带换行，天然满足单行约定。）

---

## 2. 消息信封（只有两种 type）

### 2.1 `response` —— 对请求的应答（一问一答）

```json
{"type":"response","cmd":"join","ok":true,"data":{"room":"rm1","room_id":3}}
{"type":"response","cmd":"join","ok":false,"error":{"code":"ROOM_LOCKED","message":"房间已锁定，暂时无法加入"}}
```

| 字段 | 说明 |
|---|---|
| `cmd` | 对应请求的命令名（与请求的 `type` 一致） |
| `ok` | 成败标志，**客户端分支逻辑只看它** |
| `data` | 成功时的结构化结果（字段见第 3 节各命令） |
| `error.code` | 失败时的机器可读错误码（见第 5 节），**用它做逻辑** |
| `error.message` | 人读文案，可直接展示，**不要拿它做逻辑判断** |

### 2.2 `event` —— 服务端主动推送（没有对应请求）

```json
{"type":"event","event":"chat","data":{"uid":5,"name":"tom","room_id":3,"text":"hello"}}
```

路由分发建议（Qt）：

```cpp
void dispatch(const QJsonObject &m) {
    QString type = m["type"].toString();
    if (type == "response") {
        handleResponse(m["cmd"].toString(), m["ok"].toBool(), m);
    } else if (type == "event") {
        handleEvent(m["event"].toString(), m["data"].toObject());
    }
}
```

---

## 3. 命令一览（请求 → 应答）

所有已认证命令的请求格式：`{"type":"<cmd>","args":{...}}`（`auth` 与 `chat` 例外，见下）。

### 3.1 `auth` 登录/注册（连接后的第一条消息）

请求（注意：字段在顶层，不在 args 里）：
```json
{"type":"auth","username":"tom","password":"pass123"}
```

成功应答（**新用户注册和老用户登录走同一条命令**，用 `registered` 区分）：
```json
{"type":"response","cmd":"auth","ok":true,"data":{
    "uid":5,"username":"tom","registered":false,
    "room":{"id":3,"name":"rm1","is_lobby":false}}}
```
- `registered:true` 表示本次是新注册（自动进大厅）；`false` 表示登录
- `room` 是登录后所在房间（老用户回到上次退出时的房间；若该房间已被删除则降级回大厅）
- `room.is_lobby:true` 表示就在大厅（id 等于大厅 id）；`false` 表示在真实房间里。客户端应据此决定首个界面是"大厅页"还是"房间页"
- 登录成功后，**同房间其他人**会收到 `member_join` event

失败应答（服务端随后会主动断开连接）：

| code | 场景 |
|---|---|
| `FORMAT_INVALID` | 用户名/密码格式不合法 |
| `WRONG_PASSWORD` | 密码错误 |
| `REGISTER_FAILED` | 注册失败 |

未认证就发其他命令：`{"type":"response","cmd":"<你发的type>","ok":false,"error":{"code":"NOT_LOGGED_IN",...}}`，随后断开。

### 3.2 `chat` 发聊天消息

请求（字段在顶层）：
```json
{"type":"chat","message":"hello"}
```

**无应答**（没有 ack）。服务端向房间内**除你以外**的成员广播：
```json
{"type":"event","event":"chat","data":{"uid":5,"name":"tom","room_id":3,"text":"hello"}}
```
> 客户端约定：自己发的消息**本地直接回显**，不要等服务端。

### 3.3 `join` 加入房间

请求：`{"type":"join","args":{"room":"rm1","pwd":"可选密码"}}`

成功：`data = {"room":"rm1","room_id":3,"is_lobby":false}`（`is_lobby` 含义同 `auth`，加入大厅时为 `true`）；同时：
- 新房间其他人收到 `member_join` event
- 支持加入**休眠房间**（数据库存在但内存已解散），服务端自动复活，客户端无感知

可能的错误码：`PARAM_ERROR`（缺 room）、`ALREADY_IN_ROOM`、`WRONG_PASSWORD`、`ROOM_LOCKED`、`ROOM_NOT_FOUND`、`ROOM_FULL`、`PERMISSION_DENIED`（房主不能通过 join 离开自己的房间）、`DB_ERROR`

### 3.4 `create` 创建房间（必须在大厅）

请求：`{"type":"create","args":{"room":"rm2"}}`

成功：`data = {"room":"rm2","room_id":4,"is_lobby":false}`，创建者自动进入该房间并成为房主；大厅其他人收到：
```json
{"type":"event","event":"room_created","data":{"creator":"tom","room":"rm2"}}
```

错误码：`NOT_IN_LOBBY`、`PARAM_ERROR`、`ROOM_EXISTS`

### 3.5 `leave` 主动离开当前房间（回大厅）

请求：`{"type":"leave","args":{}}`

成功：`data = {"room_id":<大厅id>,"is_lobby":true}`；同时大厅收到 `member_join`、原房间收到 `member_leave(reason:"left")`

错误码：`NOT_IN_ROOM`（已在大厅）、`PERMISSION_DENIED`（房主一律不能主动离开，需先用 `transfer` 转让房主或 `dissolve` 解散房间）、`DB_ERROR`

### 3.6 `kick` 踢人（房主/管理员）

请求：`{"type":"kick","args":{"user":"jerry"}}`

成功：`data = {"user":"jerry"}`；**被踢者**收到：
```json
{"type":"event","event":"kicked","data":{"by":"tom"}}
```
被踢者回到大厅（大厅收到其 `member_join`，原房间收到 `member_leave(reason:"kicked")`）。

错误码：`PARAM_ERROR`、`CANNOT_TARGET_SELF`、`NO_SUCH_USER`（不存在或不在本房间）、`PERMISSION_DENIED`

### 3.7 `prv` 私聊

请求：`{"type":"prv","args":{"to":"jerry","text":"hi"}}`

成功（发送方）：`data = {"to":"jerry","text":"hi"}`；**接收方**收到：
```json
{"type":"event","event":"private_msg","data":{"from":"tom","text":"hi"}}
```

错误码：`PARAM_ERROR`、`CANNOT_TARGET_SELF`、`NO_SUCH_USER`（对方不存在或**不在线**）

### 3.8 `list` 列表（一个命令两种结果，看 `data.scope`）

请求：`{"type":"list","args":{}}`

**在大厅** → 返回房间列表：
```json
{"type":"response","cmd":"list","ok":true,"data":{
    "scope":"rooms",
    "rooms":[{"name":"rm1","locked":false,"online":3},
             {"name":"rm2","locked":true,"online":1}]}}
```

**在房间内** → 返回成员列表：
```json
{"type":"response","cmd":"list","ok":true,"data":{
    "scope":"members","room":"rm1",
    "online":["tom","jerry"],
    "all":["tom","jerry","spike"],
    "owner":"tom",
    "admins":["jerry"]}}
```
- `online` 在线成员、`all` 全体成员（含离线，来自数据库）、`owner` 房主名、`admins` 管理员名（含离线）
- `admins` 与 `owner` 互斥：房主不会出现在 `admins` 里（转让房主时会清掉他的管理员身份）
- 客户端用 `owner` + `admins` 决定角色按钮是否可用（踢人 / 设撤管理员 / 转让 / 解散 / 改主题 / 改密码 / 锁定）；
  收到 `admin_changed` event 后应重新发一次 `list` 刷新
- `admins` 来自数据库而非内存名字表，所以本次进程没登录过的离线管理员也能显示成正确用户名

### 3.9 `info` 当前房间信息

请求：`{"type":"info","args":{}}`

成功（**房主/管理员**视角，可见真实密码）：
```json
{"data":{"name":"rm1","topic":"聊天","locked":true,"password":"123"}}
```

成功（**普通成员**视角，只有"有没有"，没有内容）：
```json
{"data":{"name":"rm1","topic":"聊天","locked":true,"has_password":true}}
```
> 客户端按 `data` 里有没有 `password` 字段分支：有则显示内容（空串表示未设置），没有则看 `has_password`。

### 3.10 房主/管理命令

| 命令 | 请求 args | 成功 data | 错误码 |
|---|---|---|---|
| `psw` 设置房间密码 | `{"password":"123"}` | `{}` | `PERMISSION_DENIED`（非房主） |
| `lock` 锁/解锁房间 | `{"lock":"on"}` 或 `"off"` | `{"locked":true}` | `PARAM_ERROR`、`PERMISSION_DENIED`（非房主） |
| `topic` 设置主题 | `{"topic":"..."}` | `{"topic":"..."}` | `DB_ERROR`、`PERMISSION_DENIED`（非房主/管理员） |
| `setadmin` 设管理员 | `{"user":"jerry"}` | `{"user":"jerry"}` | `NOT_IN_ROOM`（在大厅）、`PARAM_ERROR`（没带 user）、`PERMISSION_DENIED`（非房主）、`NO_SUCH_USER`（用户不存在 / 不在本房间）、`CANNOT_TARGET_SELF`（目标是房主自己）、`DB_ERROR` |
| `unsetadmin` 取消管理员 | `{"user":"jerry"}` | `{"user":"jerry"}` | 同上 |
| `transfer` 转让房主 | `{"user":"jerry"}` | `{"user":"jerry"}` | `NOT_IN_ROOM`（在大厅）、`CANNOT_TARGET_SELF`、`NO_SUCH_USER`（对方不存在 / 不在本房间 / 已离线）、`PERMISSION_DENIED`（非房主）、`DB_ERROR` |
| `dissolve` 解散房间 | `{}` | `{"is_lobby":true}` | `NOT_IN_ROOM`（在大厅）、`PERMISSION_DENIED`（非房主）、`DB_ERROR` |

**设管理员 / 取消管理员**：只有房主能操作，目标必须是**本房间成员**（离线的固定成员也算，方便房主给暂时掉线的人授权）。
成功后房间内**所有人（含发起者）**都收到 `admin_changed` event，提示统一用这个 event 渲染（response 不再单独提示）。
成员离开房间（主动离开 / 被踢 / 房间解散）时，其管理员身份一并失效，重新进房**不会**恢复。

**权限对照**（服务端强制校验，客户端只是同步禁用按钮）：

| 操作 | 房主 | 管理员 | 普通成员 |
|---|---|---|---|
| `topic` 改主题 | ✅ | ✅ | ❌ |
| `kick` 踢人 | ✅ 任何人 | ✅ 仅普通成员（不能踢房主/其他管理员） | ❌ |
| `psw` 改房间密码、`lock` 锁房 | ✅ | ❌ | ❌ |
| `setadmin` / `unsetadmin` / `transfer` / `dissolve` | ✅ | ❌ | ❌ |
| `info` 看真实房间密码 | ✅ | ✅ | ❌ 只返回 `has_password` |

**转让房主**：老房主降为普通成员，新房主接管（新房主的管理员身份被清掉，房主身份本身已覆盖管理员权限）。
成功后房间内**所有人（含发起者）**都收到 `owner_changed` event，提示统一用这个 event 渲染（response 不再单独提示）。

**解散房间**：房内**在线**成员全部被移回大厅，房间从内存与数据库一并删除（房间名可再次被 `create` 使用）。
成功后：房内成员收到 `room_dissolved` event 并**自动切回大厅**，大厅里的其他人也会收到一条同样的通知（用于刷新房间列表）。
> 客户端注意：`dissolve` 的 response 只表示命令被受理，**不要**据此切页——页面切换由 `room_dissolved` event 驱动，
> 否则重复切页会把刚显示的"房间已解散"提示清掉（`leave`/`join` 同理，靠 `roomChanged` 驱动）。

### 3.11 `cgpsw` 修改自己的登录密码

请求：`{"type":"cgpsw","args":{"new_password":"newpass1"}}`

成功：`data = {}`；错误码：`PARAM_ERROR`、`FORMAT_INVALID`、`DB_ERROR`

### 3.12 `exit` 退出

请求：`{"type":"exit","args":{}}` → 应答 `data = {}` 后服务端**主动断开连接**。

### 3.13 `ping` 心跳

请求：`{"type":"ping"}` → **无应答**。作用只是刷新服务端的活跃时间戳，防止被心跳超时清理。
建议客户端每 30~60 秒发一次（服务端超时阈值见服务端配置）。

### 3.14 未知命令

```json
{"type":"response","cmd":"<你发的type>","ok":false,
 "error":{"code":"UNKNOWN_COMMAND","message":"未知命令: xxx"}}
```

---

## 4. event 事件总表（服务端推送）

| event | data 字段 | 何时收到 |
|---|---|---|
| `chat` | `uid, name, room_id, text` | 同房间他人发言（自己的发言被排除） |
| `member_join` | `name` | 有人进入你所在房间（含被踢回大厅的人） |
| `member_leave` | `name, reason`（`"left"`/`"kicked"`） | 有人离开你所在房间 |
| `kicked` | `by`（操作者名） | 你被踢出房间（之后你会收到大厅视角的后续消息） |
| `owner_changed` | `old_owner, new_owner` | 你所在房间的房主发生转让（房间内所有人都收到，含发起者） |
| `admin_changed` | `user, is_admin, by`（被改的人、true=授予/false=撤销、操作者房主名） | 你所在房间有人被授予/撤销管理员（房间内所有人都收到，含发起者）。收到后应重新 `list` 刷新成员标签和角色按钮 |
| `room_dissolved` | `name, by`（房名、房主名） | 房间被解散。房内成员：先被移回大厅再收到；大厅其他人：收到一条通知 |
| `private_msg` | `from, text` | 有人私聊你 |
| `room_created` | `creator, room` | 大厅里有人创建了新房间 |
| `system` | `code, message` | 连接级系统事件，见下 |

`system` 事件的 code：

| code | 含义 | 客户端应对 |
|---|---|---|
| `HEARTBEAT_TIMEOUT` | 心跳超时 | 连接随后被断开，提示用户并重连 |
| `SERVER_FULL` | 聊天室已满（连接即收到） | 提示稍后再试 |
| `FORMAT_INVALID` | 发送的 JSON 无法解析 | 客户端 bug，记录日志 |

---

## 5. 错误码总表

| code | 含义 |
|---|---|
| `PARAM_ERROR` | 缺少参数/参数非法 |
| `FORMAT_INVALID` | 用户名/密码格式不合法 |
| `NOT_LOGGED_IN` | 未认证就发命令（随后断开） |
| `UNKNOWN_COMMAND` | 未知命令 |
| `WRONG_PASSWORD` | 登录或进房密码错误 |
| `REGISTER_FAILED` | 注册失败 |
| `ROOM_NOT_FOUND` | 房间不存在 |
| `ROOM_EXISTS` | 创建时房间已存在 |
| `ROOM_LOCKED` | 房间已锁定 |
| `ROOM_FULL` | 房间已满 |
| `ALREADY_IN_ROOM` | 已在目标房间 |
| `NOT_IN_LOBBY` | 需先回大厅才能创建房间 |
| `NOT_IN_ROOM` | 已在大厅，无法 leave / transfer / dissolve / setadmin |
| `PERMISSION_DENIED` | 权限不足（非房主/管理员等） |
| `CANNOT_TARGET_SELF` | 目标是自己：不能踢/私聊自己，房主也不能把自己设成管理员 |
| `NO_SUCH_USER` | 目标用户不存在、不在线，或不在本房间 |
| `DB_ERROR` | 服务端数据库操作失败 |
| `SERVER_FULL` | 聊天室已满 |

---

## 6. 典型交互时序

### 6.1 登录进房

```
客户端                                服务端
  │ {"type":"auth","username":"tom",...} │
  │─────────────────────────────────────▶│
  │   response auth ok {uid,room:{...}}  │  （同房间他人收 member_join）
  │◀─────────────────────────────────────│
  │ {"type":"list","args":{}}            │
  │─────────────────────────────────────▶│
  │   response list {scope:"rooms",...}  │
  │◀─────────────────────────────────────│
  │ {"type":"join","args":{"room":"rm1"}}│
  │─────────────────────────────────────▶│
  │   response join ok {room,room_id}    │  （rm1 内他人收 member_join）
  │◀─────────────────────────────────────│
  │ {"type":"chat","message":"hi"}       │
  │─────────────────────────────────────▶│  （无应答；rm1 他人收 event chat）
```

### 6.2 被踢下线

```
（房主对你执行 kick）
  │  event kicked {by:"tom"}             │
  │◀─────────────────────────────────────│
  │  event member_join {name:"你"}（大厅）│  ← 你已自动回到大厅
  │◀─────────────────────────────────────│
```

### 6.3 断线与重连

- 连接断开（对端关闭 / `HEARTBEAT_TIMEOUT`）后，重新建立 TCP 连接并**重新走 auth 流程**
- 重复登录同一账号：服务端会踢掉旧连接（旧连接直接断开，无额外通知）
- 重连后自动回到上次所在房间（房间若已休眠会自动复活；若已被删除则回大厅）

### 6.4 转让房主 / 解散房间

```
（房主 tom 执行 transfer {user:"jerry"}）
  │  response transfer ok {user:"jerry"} │
  │◀─────────────────────────────────────│
  │  event owner_changed                 │  ← 房间内所有人（含 tom）都收到
  │  {old_owner:"tom",new_owner:"jerry"} │
  │◀─────────────────────────────────────│

（房主 jerry 执行 dissolve）
  │  event room_dissolved {name:"rm1",by:"jerry"} （房内成员）│  ← 客户端据此切回大厅页
  │◀─────────────────────────────────────│
  │  response dissolve ok {is_lobby:true} │
  │◀─────────────────────────────────────│
  │  event member_join {name:"你"}（大厅）│  ← 房内成员逐个出现在大厅
  │◀─────────────────────────────────────│
  │  event room_dissolved （大厅所有人）  │
  │◀─────────────────────────────────────│
```

- 解散后房间名立即可以重新 `create`（内存与数据库都已删除）
- 房内**离线**成员不会被推送事件，下次登录时因房间不存在而降级回大厅（见 3.1 `auth`）

### 6.5 设 / 撤管理员

```
（房主 tom 执行 setadmin {user:"jerry"}）
  │  response setadmin ok {user:"jerry"}   │
  │◀─────────────────────────────────────│
  │  event admin_changed                   │  ← 房间内所有人（含 tom）都收到
  │  {user:"jerry",is_admin:true,by:"tom"} │
  │◀─────────────────────────────────────│
  │  request list                          │  ← 客户端收到 event 后主动刷新
  │◀─────────────────────────────────────│
  │  response list {admins:["jerry"],...}  │  ← 成员标签、角色按钮据此更新
  │◀─────────────────────────────────────│
```

- 撤销同理，只是 `is_admin:false`
- `response` 与 `event` 都会到，**提示只用 event 渲染一次**，否则界面上会出现两条重复的系统消息

---

## 7. Qt 客户端实现建议

1. **单一分发器**：`dispatch()` 按 `type` 分成 response/event 两路；response 再按 `cmd` 分，event 按 `event` 名分。用 `QHash<QString, handler>` 注册，避免大 switch
2. **请求-应答配对**：当前协议无请求 id，同一连接上服务端**按收到顺序处理**（同一用户的命令由串行调度器保证顺序执行），response 的 `cmd` 字段即可配对
3. **UI 更新**：所有 socket 处理在主线程（Qt 事件循环），`dispatch` 里可直接操作 UI；若放子线程，用 signal/slot 跨线程投递
4. **错误展示**：`error.message` 直接弹给用户即可；需要特殊处理（如 `WRONG_PASSWORD` 清空密码框）时判断 `error.code`
5. **心跳**：`QTimer` 每 30 秒 `{"type":"ping"}`；收到 `system/HEARTBEAT_TIMEOUT` 或 socket 断开时触发重连逻辑

---

*文档与服务端 `protocol.h` 同步维护；协议变更时两处一起改。*
