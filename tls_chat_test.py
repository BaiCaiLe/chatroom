# -*- coding: utf-8 -*-
# 原生 TLS 链路测试（9443）：TLS 登录/建房/双向聊天、明文与 TLS 混房广播、
# 大数据量完整性（部分写/EPOLLOUT 续写）、close_notify 与 RST 断开、握手超时
import socket, ssl, json, time, threading, sys, struct, select

HOST = '127.0.0.1'
TLS_PORT, PLAIN_PORT = 9443, 8009
SRV_LOG = sys.argv[1] if len(sys.argv) > 1 else '/tmp/tls_server.log'


def check(name, ok, detail=''):
    print(('PASS' if ok else 'FAIL'), name, detail if not ok else '')
    if not ok:
        sys.exit(1)


def resp(cmd, ok=True, **data):
    def p(m):
        if m.get('type') != 'response' or m.get('cmd') != cmd or m.get('ok') is not ok:
            return False
        d = m.get('data') or {}
        return all(d.get(k) == v for k, v in data.items())
    return p


def make_ctx():
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    ctx.check_hostname = False
    ctx.verify_mode = ssl.CERT_NONE
    return ctx


class Client:
    def __init__(self, port=TLS_PORT, tls=True, rcvbuf=None):
        raw = socket.create_connection((HOST, port), timeout=5)
        if rcvbuf:
            raw.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, rcvbuf)
        self.tls = tls
        # SSL 对象不是多线程安全的：读线程和主线程同时收发会把记录层状态搅坏
        # （实测表现是随机 RECORD_LAYER_FAILURE，或服务端收到坏记录、首包丢失）。
        # 所以 socket 操作统一串行化，读线程只在确实可读时才拿锁。
        self.io_lock = threading.Lock()
        self.sock = make_ctx().wrap_socket(raw) if tls else raw
        self.version = self.sock.version() if tls else 'plain'
        self.sock.settimeout(0.5)
        self.buf = b''
        self.msgs = []
        self.bad_frames = 0
        self.alive = True
        self.reader = threading.Thread(target=self._read, daemon=True)
        self.reader.start()

    def _read(self):
        while self.alive:
            with self.io_lock:
                ready = self.tls and self.sock.pending() > 0
            if not ready:
                try:
                    r, _, _ = select.select([self.sock], [], [], 0.05)
                except (OSError, ValueError):
                    break
                if not r:
                    continue
            try:
                with self.io_lock:
                    data = self.sock.recv(8192)
            except socket.timeout:
                continue
            except (OSError, ssl.SSLError, ValueError):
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
        payload = (json.dumps(obj, ensure_ascii=False) + '\n').encode()
        with self.io_lock:
            self.sock.sendall(payload)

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

    def wait_count(self, pred, n, timeout=30):
        t0 = time.time()
        while time.time() - t0 < timeout:
            got = [m for m in self.msgs if pred(m)]
            if len(got) >= n:
                return got
            time.sleep(0.05)
        return [m for m in self.msgs if pred(m)]

    def stop_reader(self):
        # 必须等读线程真正退出再关 socket：否则它在 select 上醒来时会对着
        # 一个已经被复用给新连接的 fd 继续读，把别人的握手数据吞掉
        self.alive = False
        self.reader.join(timeout=2)

    def close_graceful(self):
        self.stop_reader()
        with self.io_lock:
            try:
                self.sock.unwrap()   # 发 close_notify 并等对端回包
            except Exception:
                pass
            try:
                self.sock.close()
            except Exception:
                pass

    def close_rst(self):
        self.stop_reader()
        with self.io_lock:
            try:
                self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack('ii', 1, 0))
            except Exception:
                pass
            try:
                self.sock.close()
            except Exception:
                pass


def chat_of(name):
    def p(m):
        return (m.get('type') == 'event' and m.get('event') == 'chat'
                and (m.get('data') or {}).get('name') == name)
    return p


def bulk_of(name):
    def p(m):
        return (chat_of(name)(m)
                and str((m.get('data') or {}).get('text', '')).startswith('BULK-'))
    return p


def online_of(msg):
    return ((msg or {}).get('data') or {}).get('online') or []


tag = str(int(time.time()) % 100000)
ua, ub, up, uc = 'tlsa' + tag, 'tlsb' + tag, 'tlsp' + tag, 'tlsc' + tag
room = 'tlsroom' + tag

# ---- 1. TLS 握手 + 登录/建房/进房 ----
a = Client()
check('A TLS 握手成功（%s）' % a.version, a.version in ('TLSv1.3', 'TLSv1.2'))
a.send({'type': 'auth', 'username': ua, 'password': 'pass123'})
check('A TLS 登录', a.wait_for(resp('auth', username=ua)) is not None, str(a.msgs[-6:]))

b = Client(rcvbuf=4096)   # 故意小接收缓冲，逼出 SSL_write 部分写 / EPOLLOUT 续写
b.send({'type': 'auth', 'username': ub, 'password': 'pass123'})
check('B TLS 登录（小接收缓冲）', b.wait_for(resp('auth', username=ub)) is not None, str(b.msgs[-6:]))
check('A 收到 B 上线广播', a.wait_for(lambda m: m.get('type') == 'event'
                                      and m.get('event') == 'member_join'
                                      and (m.get('data') or {}).get('name') == ub) is not None)

a.send({'type': 'create', 'args': {'room': room}})
check('A 建房', a.wait_for(resp('create')) is not None, str(a.msgs[-6:]))
b.send({'type': 'join', 'args': {'room': room}})
check('B 进房', b.wait_for(resp('join')) is not None, str(b.msgs[-6:]))

p = Client(port=PLAIN_PORT, tls=False)
p.send({'type': 'auth', 'username': up, 'password': 'pass123'})
check('P 明文登录（混房用）', p.wait_for(resp('auth', username=up)) is not None, str(p.msgs[-6:]))
p.send({'type': 'join', 'args': {'room': room}})
check('P 明文进房', p.wait_for(resp('join')) is not None, str(p.msgs[-6:]))

# ---- 2. TLS↔TLS 与 TLS↔明文 双向广播 ----
for i in range(10):
    a.send({'type': 'chat', 'message': 'A-TLS-%d' % i})
    b.send({'type': 'chat', 'message': 'B-TLS-%d' % i})
    p.send({'type': 'chat', 'message': 'P-PLAIN-%d' % i})

a_from_b = a.wait_count(chat_of(ub), 10)
a_from_p = a.wait_count(chat_of(up), 10)
b_from_a = b.wait_count(chat_of(ua), 10)
p_from_a = p.wait_count(chat_of(ua), 10)
check('A(TLS) 收全 B(TLS) 的 10 条', len(a_from_b) == 10, '实收 %d' % len(a_from_b))
check('A(TLS) 收全 P(明文) 的 10 条', len(a_from_p) == 10, '实收 %d' % len(a_from_p))
check('B(TLS) 收全 A 的 10 条', len(b_from_a) == 10, '实收 %d' % len(b_from_a))
check('P(明文) 收全 A 的 10 条', len(p_from_a) == 10, '实收 %d' % len(p_from_a))
check('TLS→明文方向文本无错乱',
      sorted(m['data']['text'] for m in p_from_a) == sorted('A-TLS-%d' % i for i in range(10)))
check('明文→TLS 方向文本无错乱',
      sorted(m['data']['text'] for m in a_from_p) == sorted('P-PLAIN-%d' % i for i in range(10)))
check('无坏帧', a.bad_frames + b.bad_frames + p.bad_frames == 0,
      'bad=%d' % (a.bad_frames + b.bad_frames + p.bad_frames))

# ---- 3. 大数据量：800×1000B 走 TLS，验证部分写与续写 ----
BULK = 800
for i in range(BULK):
    a.send({'type': 'chat', 'message': 'BULK-%04d-' % i + 'x' * 900})
bulk = b.wait_count(bulk_of(ua), BULK, timeout=40)
texts = sorted(m['data']['text'] for m in bulk)
expect = sorted('BULK-%04d-' % i + 'x' * 900 for i in range(BULK))
check('B 收全 %d 条 ×~900B 的 TLS 广播' % BULK, len(bulk) == BULK, '实收 %d' % len(bulk))
check('大数据量文本逐条一致（无截断/错乱）', texts == expect)
b.send({'type': 'list', 'args': {}})
check('B 仍在线（未因积压被踢）', b.wait_for(resp('list')) is not None)

# ---- 4. close_notify：正常关闭后从在线名单消失 ----
b.close_graceful()
mark = len(a.msgs)
deadline = time.time() + 6
online = None
while time.time() < deadline:
    a.send({'type': 'list', 'args': {}})
    m = a.wait_for(resp('list'), timeout=2)
    online = online_of(m)
    if online and ub not in online:
        break
    time.sleep(0.2)
check('close_notify 后 B 从在线名单移除', online is not None and ub not in online, 'online=%s' % online)
check('A 在 B 正常断开后仍能收发', a.wait_for(resp('list')) is not None)

# ---- 5. RST 异常断开：服务端不崩，在线名单照样清理 ----
c = Client()
c.send({'type': 'auth', 'username': uc, 'password': 'pass123'})
check('C TLS 登录', c.wait_for(resp('auth', username=uc)) is not None, str(c.msgs[-6:]))
c.send({'type': 'join', 'args': {'room': room}})
check('C 进房', c.wait_for(resp('join')) is not None)
c.close_rst()
time.sleep(0.5)
mark = len(a.msgs)
deadline = time.time() + 6
online = None
while time.time() < deadline:
    a.send({'type': 'list', 'args': {}})
    m = a.wait_for(resp('list'), timeout=2)
    online = online_of(m)
    if online and uc not in online:
        break
    time.sleep(0.2)
check('RST 断开后 C 从在线名单移除', online is not None and uc not in online, 'online=%s' % online)

# ---- 6. 握手超时：连上不发 ClientHello，10 秒左右被断开 ----
raw = socket.create_connection((HOST, TLS_PORT), timeout=3)
raw.settimeout(15)
t0 = time.time()
try:
    data = raw.recv(16)
except socket.timeout:
    data = b'TIMEOUT'
elapsed = time.time() - t0
check('不完成 TLS 握手的连接被超时断开（%.1fs）' % elapsed,
      data == b'' and 8 <= elapsed <= 14, 'data=%r elapsed=%.1f' % (data, elapsed))
raw.close()

# ---- 7. 收尾 ----
a.send({'type': 'dissolve', 'args': {}})
check('A 解散测试房间', a.wait_for(resp('dissolve')) is not None)
a.close_graceful()
p.close_rst()

# 服务端日志佐证
try:
    log = open(SRV_LOG, 'r', encoding='utf-8', errors='replace').read()
except OSError:
    log = ''
check('服务端日志有 TLS 握手完成（TLSv1.3）', 'TLS 握手完成' in log and 'TLSv1.3' in log)
check('服务端没有 TLS 写失败', 'TLS 写失败' not in log)

print('TLS CHAT TEST OK')
