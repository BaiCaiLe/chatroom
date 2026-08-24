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
kill $SRV 2>/dev/null
sleep 0.5
echo '--- server.log 尾部 ---'
tail -4 /tmp/server.log
[ $RC1 -eq 0 ] && [ $RC2 -eq 0 ]
