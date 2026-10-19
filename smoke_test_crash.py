# -*- coding: utf-8 -*-
# 崩溃恢复测试：建房后进程被 kill -9（人还在线、断线清理没机会跑），
# 库里的 users.current_room_id 只能靠 create 命令自己即时落库。
# 旧代码 create 不写库 → 崩溃后重登落大厅；修复后重登应恢复进原房间。
# 两个模式由 run_smoke.sh 编排：
#   setup : 登录 → 建房 crashroom → 打印 READY 后挂住连接（等 shell kill -9）
#   verify: 重启后重新登录，断言恢复进 crashroom 而不是大厅
import socket, json, time, threading, sys

HOST, PORT = '127.0.0.1', 8009
ROOM = 'crashroom'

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
                self.alive = False
                break
            if not data:
                self.alive = False
                break
            self.buf += data
            while b'\n' in self.buf:
                line, self.buf = self.buf.split(b'\n', 1)
                if not line.strip():
                    continue
                try:
                    self.msgs.append(json.loads(line.decode('utf-8')))
                except Exception:
                    pass

    def send(self, obj):
        self.sock.sendall((json.dumps(obj, ensure_ascii=False) + '\n').encode())

    def wait_for(self, pred, timeout=6):
        t0 = time.time()
        while time.time() - t0 < timeout:
            for m in self.msgs:
                try:
                    if pred(m):
                        return m
                except Exception:
                    pass
            time.sleep(0.05)
        return None

    def close(self):
        self.alive = False
        try: self.sock.close()
        except OSError: pass

def resp(cmd, ok=True, **data):
    def p(m):
        if m.get('type') != 'response' or m.get('cmd') != cmd or m.get('ok') != ok:
            return False
        d = m.get('data') or {}
        return all(d.get(k) == v for k, v in data.items())
    return p

def check(name, ok, detail=''):
    print(('PASS' if ok else 'FAIL'), name, detail if not ok else '', flush=True)
    if not ok:
        sys.exit(1)

def setup():
    c = Client()
    c.send({'type': 'auth', 'username': 'crashuser', 'password': 'pass123'})
    check('crashuser 登录', c.wait_for(resp('auth')) is not None, str(c.msgs))
    c.send({'type': 'create', 'args': {'room': ROOM}})
    check('crashuser 建房', c.wait_for(resp('create', room=ROOM)) is not None, str(c.msgs))
    # READY 之后 shell 才 kill -9；create 的响应发出前库就已写完
    print('READY', flush=True)
    # 挂住连接等服务器被 kill -9；连接断开（服务器没了）就提前退，最多等 10 秒。
    # 不能提前 close：一断线，服务器的断线清理就会把位置补写进库，旧代码也能通过测试
    deadline = time.time() + 10
    while time.time() < deadline and c.alive:
        time.sleep(0.2)
    c.close()

def verify():
    c = Client()
    c.send({'type': 'auth', 'username': 'crashuser', 'password': 'pass123'})
    m = c.wait_for(resp('auth'))
    check('crashuser 崩溃后重登', m is not None, str(c.msgs))
    room = ((m or {}).get('data') or {}).get('room') or {}
    check('重登恢复进原房间而非大厅（create 即时落库）',
          room.get('is_lobby') is False and room.get('name') == ROOM,
          '实际 room=%r' % room)
    c.close()

if __name__ == '__main__':
    mode = sys.argv[1] if len(sys.argv) > 1 else ''
    if mode == 'setup':
        setup()
    elif mode == 'verify':
        verify()
    else:
        print('用法: python3 smoke_test_crash.py setup|verify')
        sys.exit(1)
