# -*- coding: utf-8 -*-
# P0 补充测试：list 应答的 owner 字段查库（复活房间路径）
# 这个 bug 单进程内测不出来——房主只要不登录本次进程，内存名字表 get_name_of 就查不到他。
# 触发条件：房主创建房间后离开（房间休眠进数据库），服务器重启，别人加入把房间复活。
# 所以分两个阶段，由 run_smoke.sh 在中间重启服务器（不清理数据库）：
#   setup  : 房主 owchecka 登录 → 创建固定名房间 ownercheck → 离开（房间休眠）
#   verify : 换 owcheckb 登录 → 加入 ownercheck（复活）→ list → 断言 owner == 'owchecka'
import socket, json, time, threading, sys

HOST, PORT = '127.0.0.1', 8009
ROOM = 'ownercheck'

class Client:
    def __init__(self):
        self.sock = socket.create_connection((HOST, PORT), timeout=3)
        self.sock.settimeout(0.5)
        self.buf = b''
        self.msgs = []
        self.bad_frames = 0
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
                if not line.strip():
                    continue
                try:
                    self.msgs.append(json.loads(line.decode('utf-8')))
                except Exception:
                    self.bad_frames += 1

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
    print(('PASS' if ok else 'FAIL'), name, detail if not ok else '')
    if not ok:
        sys.exit(1)

def login(client, username):
    client.send({'type': 'auth', 'username': username, 'password': 'pass123'})
    check('%s 登录' % username,
          client.wait_for(resp('auth', username=username)) is not None,
          str(client.msgs))

def setup():
    a = Client()
    login(a, 'owchecka')
    a.send({'type': 'create', 'args': {'room': ROOM}})
    check('房主创建房间', a.wait_for(resp('create', room=ROOM)) is not None, str(a.msgs))
    a.send({'type': 'leave', 'args': {}})
    # 等 leave 处理完（房间休眠写库是异步的，给服务器一点时间再退出）
    a.wait_for(resp('leave'), timeout=3)
    time.sleep(0.5)
    a.close()
    print('SETUP_DONE 房间 %s 已休眠进数据库' % ROOM)

def verify():
    b = Client()
    login(b, 'owcheckb')
    b.send({'type': 'join', 'args': {'room': ROOM}})
    check('加入休眠房间（触发复活）', b.wait_for(resp('join', room=ROOM)) is not None, str(b.msgs))
    b.send({'type': 'list', 'args': {}})
    m = b.wait_for(resp('list', scope='members'))
    check('list 应答到达', m is not None, str(b.msgs))
    owner = (m.get('data') or {}).get('owner')
    check("复活房间的 owner 是 'owchecka'（房主本次进程未登录，必须查库）",
          owner == 'owchecka', '实际 owner=%r' % owner)
    b.close()

if __name__ == '__main__':
    mode = sys.argv[1] if len(sys.argv) > 1 else ''
    if mode == 'setup':
        setup()
    elif mode == 'verify':
        verify()
    else:
        print('用法: python3 smoke_test_owner.py setup|verify')
        sys.exit(1)
