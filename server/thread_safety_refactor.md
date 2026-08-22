# 线程安全重构 — 任务 2 & 3 完成记录

## 时间
2026-08-22

## 目标
为 C++ 聊天室服务端添加细粒度读写锁，保护多线程并发操作房间状态时的数据安全。

---

## 改动文件

| 文件 | 改动 |
|---|---|
| `common.h` | `RoomSession` 添加 `mutable std::shared_mutex mtx` |
| `globals.h` | 声明 `rooms_mtx`、`roomNameToId_mtx` |
| `globals.cpp` | 定义 `rooms_mtx`、`roomNameToId_mtx` |
| `room_manager.cpp` | 全部函数加锁，重写（131行→350行） |
| `command_handler.cpp` | 全部涉及房间读写的操作加锁，重写（300行→650行） |
| `server.cpp` | `cleanup_connection` 和认证路径加锁，修复 bug |

---

## 锁设计

### 两层锁
```
第一层：rooms_mtx / roomNameToId_mtx（shared_mutex）
  → 保护容器本身的增删（创建房间、删除空房间）

第二层：每个 RoomSession.mtx（shared_mutex）
  → 保护房间内部状态（成员、管理员、锁定、密码、主题）
```

### 防死锁规则
- 容器锁先于房间锁获取
- 多房间操作按 room_id 数值顺序加锁（min/max）
- 写操作用 `unique_lock`，读操作用 `shared_lock`

### shared_mutex 特性
- 同一时刻允许多个读者并发进入
- 写者独占，阻塞所有读者和其他写者
- 读者之间不互斥，大幅提升读多写少场景的性能

---

## Bug 修复

### Bug 1：leave_room_passive 广播参数错误（运行时崩溃）
```cpp
// 错误（bool 被隐式转为指针值，指向未知地址）
broadcast_to_room(is_leave_success, leave_msg, -1);

// 正确
broadcast_to_room(old_room_id, leave_msg, -1);
```

### Bug 2：leave_room_initiative 同样问题
```cpp
// 错误
broadcast_to_room(is_leave_success, leave_msg, -1);

// 正确
broadcast_to_room(room_id, leave_msg, -1);
```

### Bug 3：RoomSession 含 shared_mutex 不可赋值
- `std::shared_mutex` 禁止拷贝/赋值
- `rooms[id] = session` 编译失败
- 改为逐字段写入，或直接在已有 slot 上赋值

---

## 并发模型（更新后）

```
主线程：epoll 事件循环
  ├── 未认证用户 → ThreadPool（4线程并行）
  └── 已认证用户 → SerializedExecutor
                     同用户命令串行
                     不同用户命令并行 ← 锁保护
                        ↓
                  线程A（用户甲）     线程B（用户乙）
                     锁住房间A            锁住房间B
                     操作成员              操作成员
                     锁住房间C            锁住房间C
                     广播消息              修改密码
```

---

## 编译验证
- WSL Ubuntu g++ -std=c++17 编译通过，无警告无错误
