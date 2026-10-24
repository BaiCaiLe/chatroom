# -*- coding: utf-8 -*-
# outbox 慢客户端验收（阶段 1）：
#   场景：S 登录进房后"只连不读"，A 在同一房间持续广播（总量远超内核缓冲区）
#   断言 1：A 的命令往返不被拖累（每批 < 2s；旧的阻塞式发送会 5s/条地卡住广播）
#   断言 2：S 的待发积压超过 1MB 水位，被服务端断开、从房间在线名单里消失
#   断言 3：全程服务端没有崩，A 仍能正常收发
# 用法：python3 slow_client_test.py [server_log]
import json, socket, sys, threading, time

HOST, PORT = '127.0.0.1', 8009
SRV_LOG = sys.argv[1] if len(sys.argv) > 1 else '/tmp/slow_server.log'

BATCH_MSGS, BATCHES, MSG_BODY = 200, 60, 1000     # 200×60 条 × 1KB ≈ 12MB 广播量
BATCH_DEADLINE = 2.0                               # 旧实现单条广播就会卡 5s
BODY = 'x' * MSG_BODY


def check(name, ok, detail=''):
    print(('PASS' if ok else 'FAIL'), name, detail if not ok else '')
    if not ok:
        sys.exit(1)


class AClient:
    """正常客户端：后台线程持续收包，主线程发命令"""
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
                data = self.sock.recv(65536)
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
                    pass

    def send(self, obj):
        self.sock.sendall((json.dumps(obj, ensure_ascii=False) + '\n').encode())

    def wait_new(self, pred, start, timeout=6):
        t0 = time.time()
        while time.time() - t0 < timeout:
            for m in self.msgs[start:]:
                try:
                    if pred(m):
                        return m
                except Exception:
                    pass
            time.sleep(0.01)
        return None

    def close(self):
        self.alive = False
        try:
            self.sock.close()
        except OSError:
            pass


class SlowClient:
    """只连不读：只在登录/进房阶段同步读应答，之后再也不 recv"""
    def __init__(self):
        self.sock = socket.socket()
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)  # 窗口压小
        self.sock.settimeout(5)
        self.sock.connect((HOST, PORT))
        self.buf = b''

    def send(self, obj):
        self.sock.sendall((json.dumps(obj, ensure_ascii=False) + '\n').encode())

    def recv_until(self, cmd):
        while True:
            while b'\n' not in self.buf:
                data = self.sock.recv(65536)
                if not data:
                    raise RuntimeError('server closed during setup')
                self.buf += data
            line, self.buf = self.buf.split(b'\n', 1)
            try:
                m = json.loads(line.decode('utf-8'))
            except Exception:
                continue
            if m.get('type') == 'response' and m.get('cmd') == cmd:
                return m

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass


def resp(cmd, **data):
    def p(m):
        if m.get('type') != 'response' or m.get('cmd') != cmd or m.get('ok') is not True:
            return False
        d = m.get('data') or {}
        return all(d.get(k) == v for k, v in data.items())
    return p


def log_has(needle, timeout):
    t0 = time.time()
    while time.time() - t0 < timeout:
        try:
            with open(SRV_LOG, 'r', encoding='utf-8', errors='replace') as f:
                if needle in f.read():
                    return True
        except OSError:
            pass
        time.sleep(0.2)
    return False


room = 'scrm%d' % int(time.time())
a = AClient()
a.send({'type': 'auth', 'username': 'slowaaa', 'password': 'pass123'})
check('A 登录', a.wait_new(resp('auth'), 0) is not None)

a.send({'type': 'create', 'args': {'room': room}})
mark = len(a.msgs)
check('A 建房 %s' % room, a.wait_new(resp('create', room=room), mark) is not None)

s = SlowClient()
s.send({'type': 'auth', 'username': 'slowbbb', 'password': 'pass123'})
check('S 登录', s.recv_until('auth').get('ok') is True)
s.send({'type': 'join', 'args': {'room': room}})
check('S 进房', s.recv_until('join').get('ok') is True)

# S 从此不再 recv；起个线程只发 ping，别让 30s 心跳超时先把它踢了
stop_ping = threading.Event()


def pinger():
    while not stop_ping.is_set():
        try:
            s.send({'type': 'ping'})
        except OSError:
            return
        stop_ping.wait(5)


threading.Thread(target=pinger, daemon=True).start()

worst = 0.0
bad_batch = None
t_all = time.time()
for b in range(BATCHES):
    t0 = time.time()
    for i in range(BATCH_MSGS):
        a.send({'type': 'chat', 'message': BODY})
    mark = len(a.msgs)
    a.send({'type': 'list', 'args': {}})
    m = a.wait_new(resp('list'), mark, timeout=BATCH_DEADLINE)
    cost = time.time() - t0
    if m is None:
        bad_batch = b
        break
    worst = max(worst, cost)
    time.sleep(0.01)
elapsed = time.time() - t_all

check('A 边广播边交互，最慢一批 %.3fs < %.1fs' % (worst, BATCH_DEADLINE),
      bad_batch is None and worst < BATCH_DEADLINE,
      '' if bad_batch is None else '第 %d 批 list 应答超时（总耗时 %.1fs）' % (bad_batch, elapsed))
print('  提示：共广播 %d 条 × %d 字节，用时 %.1fs，最慢一批 %.3fs'
      % (BATCH_MSGS * BATCHES, MSG_BODY, elapsed, worst))

check('服务端记录到 outbox 超水位', log_has('待发积压超过', 15))

mark = len(a.msgs)
a.send({'type': 'list', 'args': {}})
mm = a.wait_new(resp('list'), mark, timeout=6)
online = ((mm or {}).get('data') or {}).get('online') or []
check('慢客户端被断开后从房间在线名单里移除',
      mm is not None and 'slowbbb' not in online, 'online=%s' % online)

# 慢客户端被踢后，A 依然能正常收发
mark = len(a.msgs)
a.send({'type': 'list', 'args': {}})
check('A 在慢客户端被踢后仍能收到应答', a.wait_new(resp('list'), mark, timeout=6) is not None)

a.send({'type': 'dissolve', 'args': {}})
mark = len(a.msgs)
check('A 解散测试房间', a.wait_new(resp('dissolve'), mark, timeout=6) is not None)

stop_ping.set()
a.close()
s.close()
print('SLOW CLIENT TEST OK')
