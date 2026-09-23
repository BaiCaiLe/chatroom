# -*- coding: utf-8 -*-
# 并发压测（JSON 协议版）：配合 chat_server_tsan 使用
# 场景：同房间高频广播扇出 + 私聊 + 频繁进出房间 + 随机断线重连（触发重复登录踢人路径）
# 判定：客户端侧每行必须是合法 JSON（解析失败即坏帧）；真正的竞态判定以 TSan 报告为准
import socket, json, time, threading, random, sys

HOST, PORT = '127.0.0.1', 8009
N = 20            # 并发客户端数
DURATION = 20     # 压测持续秒数
RUN = random.randint(1000, 9999)   # 随机后缀：每轮用户名唯一，避免老房间位置干扰
ROOM = 'stroom%d' % RUN
NAMES = ['stu%d%02d%02d' % (i, RUN % 100, RUN // 100) for i in range(N)]

class Client:
    def __init__(self, name):
        self.name = name
        self.msgs = []          # 解析后的 JSON 对象（带上限，防内存涨）
        self.total = 0
        self.bad_frames = 0
        self.stop = False
        self.io_lock = threading.Lock()
        self.connect()

    def connect(self):
        self.sock = socket.create_connection((HOST, PORT), timeout=5)
        self.sock.settimeout(1)
        self.buf = b''
        threading.Thread(target=self._read, daemon=True).start()

    def _read(self):
        while not self.stop:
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
                    obj = json.loads(line.decode('utf-8'))
                    with self.io_lock:
                        self.msgs.append(obj)
                        if len(self.msgs) > 300:
                            self.msgs = self.msgs[-200:]
                    self.total += 1
                except (UnicodeDecodeError, ValueError):
                    self.bad_frames += 1

    def send(self, obj):
        try:
            self.sock.sendall((json.dumps(obj, ensure_ascii=False) + '\n').encode())
            return True
        except OSError:
            return False

    def wait_for(self, pred, timeout=8):
        t0 = time.time()
        while time.time() - t0 < timeout:
            with self.io_lock:
                for m in self.msgs:
                    try:
                        if pred(m):
                            return m
                    except Exception:
                        pass
            time.sleep(0.05)
        return None

    def close(self):
        self.stop = True
        try: self.sock.close()
        except OSError: pass

    def reconnect_login(self):
        # 断线重连：复用用户名走登录路径（可能触发重复登录踢旧连接）
        self.close()
        self.stop = False
        self.buf = b''
        self.msgs = []
        try:
            self.connect()
        except OSError:
            return False
        self.send({'type': 'auth', 'username': self.name, 'password': 'pass123'})
        return True

def check(name, ok, detail=''):
    print(('PASS' if ok else 'FAIL'), name, detail if not ok else '')
    if not ok:
        sys.exit(1)

# —— 通用谓词：response / event ——
def resp(cmd, ok=True, **data):
    def p(m):
        if m.get('type') != 'response' or m.get('cmd') != cmd or m.get('ok') != ok:
            return False
        d = m.get('data') or {}
        return all(d.get(k) == v for k, v in data.items())
    return p

clients = []
for name in NAMES:
    c = Client(name)
    c.send({'type': 'auth', 'username': name, 'password': 'pass123'})
    clients.append(c)

# 等所有人注册完成
for c in clients:
    ok = c.wait_for(resp('auth', username=c.name))
    check('注册/登录 %s' % c.name, ok is not None, str(c.msgs[-5:]))

# 0 号建房，全员加入 → 之后所有聊天都是 20 路广播扇出
clients[0].send({'type': 'create', 'args': {'room': ROOM}})
check('创建压测房间', clients[0].wait_for(resp('create', room=ROOM)) is not None, str(clients[0].msgs[-5:]))
for c in clients[1:]:
    c.send({'type': 'join', 'args': {'room': ROOM}})
for c in clients[1:]:
    check('%s 加入房间' % c.name, c.wait_for(resp('join', room=ROOM)) is not None, str(c.msgs[-5:]))

END = time.time() + DURATION
errors = []

def worker(i):
    c = clients[i]
    while time.time() < END and not c.stop:
        r = random.random()
        if r < 0.55:
            c.send({'type': 'chat', 'message': 'm%d-%d' % (i, random.randint(0, 9999))})
        elif r < 0.70:
            c.send({'type': 'prv', 'args': {'to': NAMES[random.randrange(N)], 'text': 'hi'}})
        elif r < 0.82:
            c.send({'type': 'leave', 'args': {}})
            time.sleep(0.02)
            c.send({'type': 'join', 'args': {'room': ROOM}})
        elif r < 0.90:
            c.send({'type': 'list', 'args': {}})
        else:
            c.send({'type': 'ping'})
        time.sleep(random.uniform(0.005, 0.03))

def chaos():
    # 定期断线重连一个客户端：触发 cleanup_connection + 重复登录踢人
    while time.time() < END:
        i = random.randrange(N)
        clients[i].reconnect_login()
        time.sleep(2.5)

threads = [threading.Thread(target=worker, args=(i,), daemon=True) for i in range(N)]
threads.append(threading.Thread(target=chaos, daemon=True))
for t in threads:
    t.start()

time.sleep(DURATION + 1)

total_msgs = sum(c.total for c in clients)
total_bad = sum(c.bad_frames for c in clients)
print('压测完成：累计收到 %d 条消息' % total_msgs)
check('无坏帧（所有行均为合法 JSON）', total_bad == 0, '坏帧 %d' % total_bad)
check('消息吞吐正常（>1000 条）', total_msgs > 1000, '仅 %d 条' % total_msgs)

for c in clients:
    c.close()
print('ALL PASS')
