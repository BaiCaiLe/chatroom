# -*- coding: utf-8 -*-
# P0 冒烟测试：双客户端注册登录 + 并发互发消息，验证不丢帧不坏帧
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

a = Client()
a.send({'type': 'auth', 'username': 'smokeaaa', 'password': 'pass123'})
m = a.wait_for('smokeaaa') or a.wait_for('欢迎回到')
check('A 登录/注册回执', m is not None, str(a.msgs))

b = Client()
b.send({'type': 'auth', 'username': 'smokebbb', 'password': 'pass123'})
m = b.wait_for('smokebbb') or b.wait_for('欢迎回到')
check('B 登录/注册回执', m is not None, str(b.msgs))

m = a.wait_for('smokebbb')
check('A 收到 B 上线广播', m is not None, str(a.msgs))

# 并发互发 20 条
for i in range(20):
    a.send({'type': 'chat', 'message': 'A的消息%d' % i})
    b.send({'type': 'chat', 'message': 'B的消息%d' % i})

time.sleep(2)

a_chat = [m for m in a.msgs if m.startswith('[smokebbb]')]
b_chat = [m for m in b.msgs if m.startswith('[smokeaaa]')]
check('A 收全 B 的 20 条消息', len(a_chat) == 20, '实收 %d' % len(a_chat))
check('B 收全 A 的 20 条消息', len(b_chat) == 20, '实收 %d' % len(b_chat))

bad = [m for m in a.msgs + b.msgs if '\ufffd' in m or ('[' in m and ']' not in m)]
check('无乱码/坏帧', len(bad) == 0, str(bad[:3]))

a.close(); b.close()
print('ALL PASS')
