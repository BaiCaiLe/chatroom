# -*- coding: utf-8 -*-
# P0 冒烟测试（JSON 协议版）：双客户端注册登录 + 并发互发消息，验证不丢帧不坏帧
# 断言方式：每行必须是合法 JSON；按 type/cmd/ok/event 与 data 字段精确匹配
import socket, json, time, threading, sys

HOST, PORT = '127.0.0.1', 8009

class Client:
    def __init__(self):
        self.sock = socket.create_connection((HOST, PORT), timeout=3)
        self.sock.settimeout(0.5)
        self.buf = b''
        self.msgs = []        # 解析后的 JSON 对象列表
        self.bad_frames = 0   # 解析失败的行数（协议下即坏帧）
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

# —— 通用谓词：response / error / event ——
def resp(cmd, ok=True, **data):
    def p(m):
        if m.get('type') != 'response' or m.get('cmd') != cmd or m.get('ok') != ok:
            return False
        d = m.get('data') or {}
        return all(d.get(k) == v for k, v in data.items())
    return p

def err(cmd, code):
    def p(m):
        return (m.get('type') == 'response' and m.get('cmd') == cmd
                and m.get('ok') is False
                and (m.get('error') or {}).get('code') == code)
    return p

def ev(event, **data):
    def p(m):
        if m.get('type') != 'event' or m.get('event') != event:
            return False
        d = m.get('data') or {}
        return all(d.get(k) == v for k, v in data.items())
    return p

def check(name, ok, detail=''):
    print(('PASS' if ok else 'FAIL'), name, detail if not ok else '')
    if not ok:
        sys.exit(1)

a = Client()
a.send({'type': 'auth', 'username': 'smokeaaa', 'password': 'pass123'})
m = a.wait_for(resp('auth', username='smokeaaa'))
check('A 登录/注册回执', m is not None, str(a.msgs))

b = Client()
b.send({'type': 'auth', 'username': 'smokebbb', 'password': 'pass123'})
m = b.wait_for(resp('auth', username='smokebbb'))
check('B 登录/注册回执', m is not None, str(b.msgs))

m = a.wait_for(ev('member_join', name='smokebbb'))
check('A 收到 B 上线广播', m is not None, str(a.msgs))

# 并发互发 20 条
for i in range(20):
    a.send({'type': 'chat', 'message': 'A的消息%d' % i})
    b.send({'type': 'chat', 'message': 'B的消息%d' % i})

time.sleep(2)

a_chat = [m for m in a.msgs
          if m.get('type') == 'event' and m.get('event') == 'chat'
          and (m.get('data') or {}).get('name') == 'smokebbb']
b_chat = [m for m in b.msgs
          if m.get('type') == 'event' and m.get('event') == 'chat'
          and (m.get('data') or {}).get('name') == 'smokeaaa']
check('A 收全 B 的 20 条消息', len(a_chat) == 20, '实收 %d' % len(a_chat))
check('B 收全 A 的 20 条消息', len(b_chat) == 20, '实收 %d' % len(b_chat))

# 文本内容逐条核对（防串包/截断）
a_texts = sorted((m['data']['text'] for m in a_chat))
check('A 收到的消息文本无错乱',
      a_texts == sorted('B的消息%d' % i for i in range(20)), str(a_texts[:3]))

check('无坏帧（所有行均为合法 JSON）', a.bad_frames + b.bad_frames == 0,
      'bad=%d' % (a.bad_frames + b.bad_frames))

a.close(); b.close()
print('ALL PASS')
