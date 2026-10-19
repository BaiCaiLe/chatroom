# -*- coding: utf-8 -*-
# P0 补充测试（JSON 协议版）：房间流转路径（create/join/kick/leave）+ 休眠房间复活
# 专门覆盖 join_room / leave_room_passive / leave_room_initiative / revive_room_from_db
import socket, json, time, threading, sys

HOST, PORT = '127.0.0.1', 8009

class Client:
    def __init__(self):
        self.sock = socket.create_connection((HOST, PORT), timeout=3)
        self.sock.settimeout(0.5)
        self.buf = b''
        self.msgs = []        # 解析后的 JSON 对象列表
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

# 每轮随机房间名，避免重复运行时数据库残留记录干扰
ROOM = 'smrm%d' % int(time.time())
ROOM2 = 'smrm%d' % (int(time.time()) + 1)

a = Client()
a.send({'type': 'auth', 'username': 'roomaaaa', 'password': 'pass123'})
check('A 登录', a.wait_for(resp('auth', username='roomaaaa')) is not None, str(a.msgs))

b = Client()
b.send({'type': 'auth', 'username': 'roombbbb', 'password': 'pass123'})
check('B 登录', b.wait_for(resp('auth', username='roombbbb')) is not None, str(b.msgs))

c = Client()
c.send({'type': 'auth', 'username': 'roomcccc', 'password': 'pass123'})
check('C 登录（首次登录自动注册）', c.wait_for(resp('auth', username='roomcccc')) is not None, str(c.msgs))

# A 创建房间（必须是真创建成功，不能是 ROOM_EXISTS 残留）
a.send({'type': 'create', 'args': {'room': ROOM}})
m = a.wait_for(resp('create', room=ROOM))
check('A 创建房间', m is not None, str(a.msgs))

# B 加入房间（走 join_room 双房间加锁路径）
b.send({'type': 'join', 'args': {'room': ROOM}})
m = b.wait_for(resp('join', room=ROOM))
check('B 加入房间(join_room)', m is not None, str(b.msgs))

# 回归：大厅广播不得漏给房内的人（建房人曾只加新房不删大厅集合，
# 导致创建者人在房内却一直收到大厅聊天/上线广播）
c.send({'type': 'chat', 'message': 'lobby-only-msg'})
time.sleep(0.4)
check('房内 A 收不到大厅消息', a.wait_for(ev('chat', name='roomcccc'), timeout=0.3) is None, str(a.msgs))
check('房内 B(加入者) 收不到大厅消息', b.wait_for(ev('chat', name='roomcccc'), timeout=0.3) is None, str(b.msgs))

# A 把 B 踢出去（走 leave_room_passive）
a.send({'type': 'kick', 'args': {'user': 'roombbbb'}})
check('A 收到踢人成功回执', a.wait_for(resp('kick', user='roombbbb')) is not None, str(a.msgs))
check('B 收到被踢事件(leave_room_passive)', b.wait_for(ev('kicked', by='roomaaaa')) is not None, str(b.msgs))

# A 此刻独自在房间：房主一律禁止离开。
# 回归点：旧代码条件是 member_count>1，单人房主能溜出去，
# 留下 owner 在大厅的孤儿房，且 owner 再 join 自己房间会被拒（回不去）
a.msgs.clear()
a.send({'type': 'leave', 'args': {}})
check('单人房主 leave 被拒绝', a.wait_for(err('leave', 'PERMISSION_DENIED')) is not None, str(a.msgs))

# 被拒后 A 仍在房间内：房间内 list 返回成员列表（scope=members）且房主是 A
a.msgs.clear()
a.send({'type': 'list', 'args': {}})
check('房主被拒后仍在原房间(list=members, owner=roomaaaa)',
      a.wait_for(resp('list', scope='members', owner='roomaaaa')) is not None, str(a.msgs))

# B 重新进房，验证非房主主动离开（leave_room_initiative 正常路径）仍可用
b.send({'type': 'join', 'args': {'room': ROOM}})
check('B 重新加入房间', b.wait_for(resp('join', room=ROOM)) is not None, str(b.msgs))
b.msgs.clear()
b.send({'type': 'leave', 'args': {}})
check('非房主 B 主动离开成功(leave_room_initiative)',
      b.wait_for(resp('leave')) is not None, str(b.msgs))
check('A 收到 B 离开广播(理由 left)',
      a.wait_for(ev('member_leave', name='roombbbb', reason='left')) is not None, str(a.msgs))

# C 创建第二个房间：房主 A 不能通过 join 换房离开自己的房间
c.send({'type': 'create', 'args': {'room': ROOM2}})
check('C 创建第二个房间', c.wait_for(resp('create', room=ROOM2)) is not None, str(c.msgs))
a.msgs.clear()
a.send({'type': 'join', 'args': {'room': ROOM2}})
check('房主 A 通过 join 换房被拒绝', a.wait_for(err('join', 'PERMISSION_DENIED')) is not None, str(a.msgs))

# 换房被拒后 A 仍在原房间
a.msgs.clear()
a.send({'type': 'list', 'args': {}})
check('换房被拒后 A 仍在原房间(list=members, owner=roomaaaa)',
      a.wait_for(resp('list', scope='members', owner='roomaaaa')) is not None, str(a.msgs))

# ========== 休眠房间复活测试 ==========
# C 断开：第二个房间无人在线 → 服务端解散（内存删除，数据库保留）
c.close()
time.sleep(2)   # 等主循环发现断开并执行 cleanup 解散房间

# B 加入休眠房间：内存查不到 → 查数据库 → revive_room_from_db 复活
b.send({'type': 'join', 'args': {'room': ROOM2}})
check('B 加入休眠房间成功(从数据库复活)',
      b.wait_for(resp('join', room=ROOM2)) is not None, str(b.msgs))

# ========== 转让房主 / 解散房间 ==========
# 此刻：A 是 ROOM 的房主且独自在房内；B 在 ROOM2（C 已离线）

# 转让给不存在的用户 / 已离线用户，都必须是 NO_SUCH_USER
a.msgs.clear()
a.send({'type': 'transfer', 'args': {'user': 'nosuchuserzz'}})
check('转让给不存在的用户被拒(NO_SUCH_USER)',
      a.wait_for(err('transfer', 'NO_SUCH_USER')) is not None, str(a.msgs))

a.msgs.clear()
a.send({'type': 'transfer', 'args': {'user': 'roomcccc'}})
check('转让给已离线用户被拒(NO_SUCH_USER)',
      a.wait_for(err('transfer', 'NO_SUCH_USER')) is not None, str(a.msgs))

# 转让给自己 / 非房主发起转让，都被拒
a.msgs.clear()
a.send({'type': 'transfer', 'args': {'user': 'roomaaaa'}})
check('转让给自己被拒(CANNOT_TARGET_SELF)',
      a.wait_for(err('transfer', 'CANNOT_TARGET_SELF')) is not None, str(a.msgs))

# 房主独自一人在房里也能解散（与 leave 不同：单人房主 leave 被拒，dissolve 允许）
a.msgs.clear()
a.send({'type': 'dissolve', 'args': {}})
check('房主独自在房内解散成功', a.wait_for(resp('dissolve', is_lobby=True)) is not None, str(a.msgs))
check('A 自己也收到 room_dissolved',
      a.wait_for(ev('room_dissolved', name=ROOM, by='roomaaaa')) is not None, str(a.msgs))

# 房间已从数据库删除 → 同名房间可以立即重新创建（不用换名字）
a.msgs.clear()
a.send({'type': 'create', 'args': {'room': ROOM}})
check('解散后同名房间可立即重新创建', a.wait_for(resp('create', room=ROOM)) is not None, str(a.msgs))

# B 离开 ROOM2（C 离线，房间回到休眠）再加入 ROOM
b.msgs.clear()
b.send({'type': 'leave', 'args': {}})
check('B 离开休眠中的 ROOM2 回大厅', b.wait_for(resp('leave')) is not None, str(b.msgs))
b.send({'type': 'join', 'args': {'room': ROOM}})
check('B 加入新 ROOM', b.wait_for(resp('join', room=ROOM)) is not None, str(b.msgs))

# ========== info 密码按权限分级 ==========
# 房主设密码：此后房主/管理员可见明文，普通成员只见 has_password
a.msgs.clear()
a.send({'type': 'psw', 'args': {'password': 'pw1234'}})
check('A(房主) 设置房间密码', a.wait_for(resp('psw')) is not None, str(a.msgs))

a.msgs.clear()
a.send({'type': 'info', 'args': {}})
check('房主 info 可见真实密码', a.wait_for(resp('info', name=ROOM, password='pw1234')) is not None, str(a.msgs))

b.msgs.clear()
b.send({'type': 'info', 'args': {}})
m = b.wait_for(resp('info', name=ROOM, has_password=True))
check('普通成员 info 只有 has_password(无 password 字段)',
      m is not None and 'password' not in (m.get('data') or {}), str(b.msgs))

# 大厅列表要能看出"这房间有密码"（GUI 据此决定双击时弹不弹密码框），
# 顺带走一遍 join 密码三连：无密码/错密码被拒，对密码放行
b.msgs.clear()
b.send({'type': 'leave', 'args': {}})
check('B 暂离房间(为大厅断言)', b.wait_for(resp('leave')) is not None, str(b.msgs))
b.msgs.clear()
b.send({'type': 'list', 'args': {}})
m = b.wait_for(resp('list', scope='rooms'))
entry = next((r for r in ((m or {}).get('data') or {}).get('rooms', []) if r.get('name') == ROOM), None)
check('大厅房间列表带 has_password=true', entry is not None and entry.get('has_password') is True, str(m))
b.msgs.clear()
b.send({'type': 'join', 'args': {'room': ROOM}})
check('无密码 join 密码房被拒(WRONG_PASSWORD)',
      b.wait_for(err('join', 'WRONG_PASSWORD')) is not None, str(b.msgs))
b.msgs.clear()
b.send({'type': 'join', 'args': {'room': ROOM, 'pwd': 'wrongpw'}})
check('错密码 join 被拒(WRONG_PASSWORD)',
      b.wait_for(err('join', 'WRONG_PASSWORD')) is not None, str(b.msgs))
b.msgs.clear()
b.send({'type': 'join', 'args': {'room': ROOM, 'pwd': 'pw1234'}})
check('对密码 join 成功', b.wait_for(resp('join', room=ROOM)) is not None, str(b.msgs))

# A 把 B 设为管理员：管理员也可见明文
a.msgs.clear()
a.send({'type': 'setadmin', 'args': {'user': 'roombbbb'}})
check('A 设 B 为管理员', a.wait_for(resp('setadmin', user='roombbbb')) is not None, str(a.msgs))
b.msgs.clear()
b.send({'type': 'info', 'args': {}})
check('管理员 info 可见真实密码',
      b.wait_for(resp('info', name=ROOM, password='pw1234')) is not None, str(b.msgs))

# 收尾：撤管理员 + 清密码，不影响后面的转让/解散用例
a.msgs.clear()
a.send({'type': 'unsetadmin', 'args': {'user': 'roombbbb'}})
check('A 取消 B 管理员', a.wait_for(resp('unsetadmin', user='roombbbb')) is not None, str(a.msgs))
a.msgs.clear()
a.send({'type': 'psw', 'args': {'password': ''}})
check('A 清空房间密码', a.wait_for(resp('psw')) is not None, str(a.msgs))

# ========== 管理员体系 ==========
# 此刻：A 是 ROOM 房主，B 是普通成员，房间无密码

# 设管理员：回执 + 全房广播 admin_changed（含发起者自己，提示统一由事件渲染）
a.msgs.clear(); b.msgs.clear()
a.send({'type': 'setadmin', 'args': {'user': 'roombbbb'}})
check('A 设 B 为管理员', a.wait_for(resp('setadmin', user='roombbbb')) is not None, str(a.msgs))
check('A 收到 admin_changed(is_admin=true)',
      a.wait_for(ev('admin_changed', user='roombbbb', is_admin=True)) is not None, str(a.msgs))
check('B 收到 admin_changed(is_admin=true)',
      b.wait_for(ev('admin_changed', user='roombbbb', is_admin=True)) is not None, str(b.msgs))

# list 应答带 admins 名单（客户端靠它标注"(管理员)"并控制按钮可用性）
b.msgs.clear()
b.send({'type': 'list', 'args': {}})
m = b.wait_for(resp('list', scope='members', owner='roomaaaa'))
admins = ((m or {}).get('data') or {}).get('admins') or []
check('list 应答的 admins 含 B', m is not None and 'roombbbb' in admins, str(b.msgs))

# 非法设置：不存在的用户 / 设自己 / 不在本房间的人 / 缺参数
a.msgs.clear()
a.send({'type': 'setadmin', 'args': {'user': 'nosuchuserzz'}})
check('设不存在的用户为管理员被拒(NO_SUCH_USER)',
      a.wait_for(err('setadmin', 'NO_SUCH_USER')) is not None, str(a.msgs))
a.msgs.clear()
a.send({'type': 'setadmin', 'args': {'user': 'roomaaaa'}})
check('房主设自己为管理员被拒(CANNOT_TARGET_SELF)',
      a.wait_for(err('setadmin', 'CANNOT_TARGET_SELF')) is not None, str(a.msgs))
a.msgs.clear()
a.send({'type': 'setadmin', 'args': {'user': 'roomcccc'}})
check('设不在本房间的人为管理员被拒(NO_SUCH_USER)',
      a.wait_for(err('setadmin', 'NO_SUCH_USER')) is not None, str(a.msgs))
a.msgs.clear()
a.send({'type': 'setadmin', 'args': {}})
check('setadmin 缺参数被拒(PARAM_ERROR)',
      a.wait_for(err('setadmin', 'PARAM_ERROR')) is not None, str(a.msgs))

# 管理员没有"设管理员"的权力（只有房主有）
b.msgs.clear()
b.send({'type': 'setadmin', 'args': {'user': 'roomaaaa'}})
check('管理员 B 设管理员被拒(PERMISSION_DENIED)',
      b.wait_for(err('setadmin', 'PERMISSION_DENIED')) is not None, str(b.msgs))

# 管理员的权力边界：能改主题；不能踢房主、不能改房间密码
b.msgs.clear()
b.send({'type': 'topic', 'args': {'topic': 'admin-topic'}})
check('管理员 B 设置主题成功', b.wait_for(resp('topic', topic='admin-topic')) is not None, str(b.msgs))
b.msgs.clear()
b.send({'type': 'kick', 'args': {'user': 'roomaaaa'}})
check('管理员 B 踢房主被拒(PERMISSION_DENIED)',
      b.wait_for(err('kick', 'PERMISSION_DENIED')) is not None, str(b.msgs))
b.msgs.clear()
b.send({'type': 'psw', 'args': {'password': 'pw9999'}})
check('管理员 B 改房间密码被拒(PERMISSION_DENIED)',
      b.wait_for(err('psw', 'PERMISSION_DENIED')) is not None, str(b.msgs))

# 撤管理员：回执 + 广播 is_admin=false + list 名单同步更新
a.msgs.clear(); b.msgs.clear()
a.send({'type': 'unsetadmin', 'args': {'user': 'roombbbb'}})
check('A 撤销 B 的管理员', a.wait_for(resp('unsetadmin', user='roombbbb')) is not None, str(a.msgs))
check('B 收到 admin_changed(is_admin=false)',
      b.wait_for(ev('admin_changed', user='roombbbb', is_admin=False)) is not None, str(b.msgs))
b.msgs.clear()
b.send({'type': 'list', 'args': {}})
m = b.wait_for(resp('list', scope='members'))
admins = ((m or {}).get('data') or {}).get('admins') or []
check('撤销后 list 的 admins 不再含 B', m is not None and 'roombbbb' not in admins, str(b.msgs))

# 撤销后权限立即回收：B 再改主题应被拒
b.msgs.clear()
b.send({'type': 'topic', 'args': {'topic': 'B-not-admin-anymore'}})
check('撤销管理员后 B 改主题被拒(PERMISSION_DENIED)',
      b.wait_for(err('topic', 'PERMISSION_DENIED')) is not None, str(b.msgs))

# 管理员身份不跨"离开房间"残留：
# 回归点——旧代码只删内存 admins_uid，数据库 room_admins 行留着，
# 房间休眠后复活会把早已离开的人恢复成管理员
a.msgs.clear()
a.send({'type': 'setadmin', 'args': {'user': 'roombbbb'}})
check('A 再次设 B 为管理员', a.wait_for(resp('setadmin', user='roombbbb')) is not None, str(a.msgs))
b.msgs.clear()
b.send({'type': 'leave', 'args': {}})
check('管理员 B 主动离开房间', b.wait_for(resp('leave')) is not None, str(b.msgs))
a.msgs.clear()
a.send({'type': 'list', 'args': {}})
m = a.wait_for(resp('list', scope='members'))
admins = ((m or {}).get('data') or {}).get('admins') or []
check('B 离开后 admins 名单不再含 B', m is not None and 'roombbbb' not in admins, str(a.msgs))

# B 重新进房：不该自动恢复管理员身份
b.msgs.clear()
b.send({'type': 'join', 'args': {'room': ROOM}})
check('B 重新加入 ROOM', b.wait_for(resp('join', room=ROOM)) is not None, str(b.msgs))
b.msgs.clear()
b.send({'type': 'list', 'args': {}})
m = b.wait_for(resp('list', scope='members'))
admins = ((m or {}).get('data') or {}).get('admins') or []
check('B 重新进房后不是管理员（身份不复活）',
      m is not None and 'roombbbb' not in admins, str(b.msgs))
b.msgs.clear()
b.send({'type': 'topic', 'args': {'topic': 'B-try-again'}})
check('重新进房的 B 改主题仍被拒(PERMISSION_DENIED)',
      b.wait_for(err('topic', 'PERMISSION_DENIED')) is not None, str(b.msgs))

b.msgs.clear()
b.send({'type': 'transfer', 'args': {'user': 'roomaaaa'}})
check('非房主 B 转让被拒(PERMISSION_DENIED)',
      b.wait_for(err('transfer', 'PERMISSION_DENIED')) is not None, str(b.msgs))
b.msgs.clear()
b.send({'type': 'dissolve', 'args': {}})
check('非房主 B 解散被拒(PERMISSION_DENIED)',
      b.wait_for(err('dissolve', 'PERMISSION_DENIED')) is not None, str(b.msgs))

# A 转让给 B：房内所有人都收到 owner_changed
a.msgs.clear(); b.msgs.clear()
a.send({'type': 'transfer', 'args': {'user': 'roombbbb'}})
check('A 转让房主成功', a.wait_for(resp('transfer', user='roombbbb')) is not None, str(a.msgs))
check('A 收到 owner_changed',
      a.wait_for(ev('owner_changed', old_owner='roomaaaa', new_owner='roombbbb')) is not None, str(a.msgs))
check('B 收到 owner_changed',
      b.wait_for(ev('owner_changed', old_owner='roomaaaa', new_owner='roombbbb')) is not None, str(b.msgs))

# 转让后 A 降为普通成员：A 再解散应被拒
a.msgs.clear()
a.send({'type': 'dissolve', 'args': {}})
check('转让后原房主 A 解散被拒(已是普通成员)',
      a.wait_for(err('dissolve', 'PERMISSION_DENIED')) is not None, str(a.msgs))

# 新房主 B 解散：房内所有人（含发起者）都收到 room_dissolved
a.msgs.clear(); b.msgs.clear()
b.send({'type': 'dissolve', 'args': {}})
check('B 解散房间成功', b.wait_for(resp('dissolve', is_lobby=True)) is not None, str(b.msgs))
check('A 收到 room_dissolved', a.wait_for(ev('room_dissolved', name=ROOM, by='roombbbb')) is not None, str(a.msgs))
check('B 收到 room_dissolved', b.wait_for(ev('room_dissolved', name=ROOM, by='roombbbb')) is not None, str(b.msgs))

# 解散后双方都已回到大厅
a.msgs.clear(); b.msgs.clear()
a.send({'type': 'list', 'args': {}})
check('解散后 A 回大厅(list=rooms)', a.wait_for(resp('list', scope='rooms')) is not None, str(a.msgs))
b.send({'type': 'list', 'args': {}})
check('解散后 B 回大厅(list=rooms)', b.wait_for(resp('list', scope='rooms')) is not None, str(b.msgs))

# 已解散的房间不在大厅房间列表里
a.msgs.clear()
a.send({'type': 'list', 'args': {}})
m = a.wait_for(resp('list', scope='rooms'))
names = [r.get('name') for r in ((m or {}).get('data') or {}).get('rooms', [])]
check('已解散的 ROOM 不在房间列表中', m is not None and ROOM not in names, str(a.msgs))

check('无坏帧（所有行均为合法 JSON）', a.bad_frames + b.bad_frames == 0,
      'bad=%d' % (a.bad_frames + b.bad_frames))

a.close(); b.close(); c.close()
print('ALL PASS')
