#!/bin/bash
# 清理上一轮测试残留数据，保证可重复运行
mysql -uchatuser -p123456 chatroom < /home/le/chatroom/cleanup_test_data.sql 2>/dev/null
# 重启服务器：清掉内存里残留的房间状态（数据库清了但内存 map 还在）
pkill -f chat_server 2>/dev/null
sleep 0.5
cd /home/le/chatroom/server
./chat_server > /tmp/server.log 2>&1 &
SRV=$!
sleep 1.5
echo '=== 基础测试（登录/聊天）==='
python3 /home/le/chatroom/smoke_test.py
RC1=$?
echo '=== 房间流转测试（create/join/kick/leave）==='
python3 /home/le/chatroom/smoke_test_rooms.py
RC2=$?
echo '=== 房主名查库测试（setup：建房休眠）==='
python3 /home/le/chatroom/smoke_test_owner.py setup
RC3=$?
# 重启服务器但不清理数据库：房间只在库里，内存已清空，用来模拟"重启后复活房间"
kill $SRV 2>/dev/null
sleep 0.5
./chat_server > /tmp/server.log 2>&1 &
SRV=$!
sleep 1.5
echo '=== 房主名查库测试（verify：复活后 owner 字段）==='
python3 /home/le/chatroom/smoke_test_owner.py verify
RC4=$?
kill $SRV 2>/dev/null
sleep 0.5
# 密码哈希断言：测试账号落库必须是哈希形态（$argon2 前缀），不能是明文
HASHCHK=$(mysql -uchatuser -p123456 chatroom -N -e "SELECT password FROM users WHERE name='smokeaaa';" 2>/dev/null)
RC5=0
case "$HASHCHK" in
    '$argon2'*) echo 'PASS 密码落库为哈希' ;;
    *) echo "FAIL 密码落库不是哈希: [$HASHCHK]"; RC5=1 ;;
esac
echo '--- server.log 尾部 ---'
tail -4 /tmp/server.log
[ $RC1 -eq 0 ] && [ $RC2 -eq 0 ] && [ $RC3 -eq 0 ] && [ $RC4 -eq 0 ] && [ $RC5 -eq 0 ]
