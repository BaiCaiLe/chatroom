# -*- coding: utf-8 -*-
# P0 补充测试：房间流转路径（create/join/kick/leave）
# 专门覆盖 join_room / leave_room_passive / leave_room_initiative 三个刚修过锁的函数
import socket, json, time, threading, sys

HOST, PORT = '127.0.0.1', 8009

class Client:
    def __init__(self):
        self.sock = socket.create_connection((HOST, PORT), timeout=3)
        self.sock.settimeout(0.5)
        self.buf = b''
        self.msgs = []
        self.alive = True
        threading.Thread(target=self._read, daemon=True).start()

    def _read(self):
        while self.alive:
            try:
                data = self.sock.recv(4096)
            except socket.timeout:
                continue
            except OSError:
                break
            if not data:
                break
            self.buf += data
            while b'\n' in self.buf:
                line, self.buf = self.buf.split(b'\n', 1)
                self.msgs.append(line.decode('utf-8', errors='replace'))

    def send(self, obj):
        self.sock.sendall((json.dumps(obj, ensure_ascii=False) + '\n').encode())

    def wait_for(self, substr, timeout=6):
        t0 = time.time()
        while time.time() - t0 < timeout:
            for m in self.msgs:
                if substr in m:
                    return m
            time.sleep(0.05)
        return None

    def close(self):
        self.alive = False
        try: self.sock.close()
        except OSError: pass

def check(name, ok, detail=''):
    print(('PASS' if ok else 'FAIL'), name, detail if not ok else '')
    if not ok:
        sys.exit(1)

# 每轮随机房间名，避免重复运行时数据库残留记录干扰
ROOM = 'smrm%d' % int(time.time())

a = Client()
a.send({'type': 'auth', 'username': 'roomaaaa', 'password': 'pass123'})
check('A 登录', a.wait_for('roomaaaa') is not None or a.wait_for('欢迎回到') is not None, str(a.msgs))

b = Client()
b.send({'type': 'auth', 'username': 'roombbbb', 'password': 'pass123'})
check('B 登录', b.wait_for('roombbbb') is not None or b.wait_for('欢迎回到') is not None, str(b.msgs))

# A 创建房间（必须是真创建成功，不能是"房间已存在"残留）
a.send({'type': 'create', 'args': {'room': ROOM}})
m = a.wait_for('已创建房间')
check('A 创建房间', m is not None, str(a.msgs))

# B 加入房间（走 join_room 双房间加锁路径）
b.send({'type': 'join', 'args': {'room': ROOM}})
m = b.wait_for('已加入房间') or b.wait_for('已经在房间里')
check('B 加入房间(join_room)', m is not None, str(b.msgs))

# A 把 B 踢出去（走 leave_room_passive）
a.send({'type': 'kick', 'args': {'user': 'roombbbb'}})
check('A 收到踢人成功', a.wait_for('已将 roombbbb 踢出房间') is not None, str(a.msgs))
check('B 收到被踢通知(leave_room_passive)', b.wait_for('你已被踢出房间') is not None, str(b.msgs))

# A 主动离开（走 leave_room_initiative）
a.send({'type': 'leave', 'args': {}})
# B 已回到大厅，应收到 "roomaaaa 加入了大厅" 的广播
check('B 收到 A 回大厅广播(leave_room_initiative)', b.wait_for('roomaaaa 加入了大厅') is not None, str(b.msgs))

# A 离开后再看房间列表，确认没卡死、服务正常响应
a.send({'type': 'list', 'args': {}})
check('A 请求房间列表仍正常响应', a.wait_for('房间列表') is not None, str(a.msgs))

# ========== 休眠房间复活测试 ==========
# A 新建一个房间后断开：房间无人在线 → 服务端解散（内存删除，数据库保留）
ROOM2 = 'smrm%d' % (int(time.time()) + 1)
a.send({'type': 'create', 'args': {'room': ROOM2}})
check('A 创建休眠测试房间', a.wait_for('已创建房间 ' + ROOM2) is not None, str(a.msgs))
a.close()
time.sleep(2)   # 等主循环发现断开并执行 cleanup 解散房间

# B 加入休眠房间：内存查不到 → 查数据库 → revive_room_from_db 复活
b.send({'type': 'join', 'args': {'room': ROOM2}})
check('B 加入休眠房间成功(从数据库复活)', b.wait_for('已加入房间 ' + ROOM2) is not None, str(b.msgs))

a.close(); b.close()
print('ALL PASS')
