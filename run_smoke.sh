#!/bin/bash
PORT=8009

# 数据库口令不在仓库里：环境变量优先，本地开发从 .env.local 读（已 gitignore）
ENV_FILE=/home/le/chatroom/.env.local
if [ -f "$ENV_FILE" ]; then
    set -a; . "$ENV_FILE"; set +a
fi
: "${CHATROOM_DB_PASSWORD:?未设置 CHATROOM_DB_PASSWORD（可写进 /home/le/chatroom/.env.local）}"
DB_USER=${CHATROOM_DB_USER:-chatuser}

# 等 8009 端口释放（旧服务器进程真的退出了）。
# 固定 sleep 的坑：旧进程退出时要保存状态，慢的话 0.5 秒还没放掉端口，
# 新进程 bind 失败直接死，后面的测试全部"连接被拒"——负路径验证那轮就翻在这
wait_port_free() {
    for i in $(seq 1 40); do
        (echo > /dev/tcp/127.0.0.1/$PORT) 2>/dev/null || return 0
        sleep 0.25
    done
    echo 'WARN: 10 秒了端口 8009 还被占着，继续但可能出错'
}

# 起新服务器并等到它真的开始监听；起不来（如端口被占）就报错中止，别让后面的测试空跑
start_server() {
    ./chat_server > /tmp/server.log 2>&1 &
    SRV=$!
    for i in $(seq 1 60); do
        if (echo > /dev/tcp/127.0.0.1/$PORT) 2>/dev/null; then
            return 0
        fi
        if ! kill -0 $SRV 2>/dev/null; then
            echo 'FAIL: chat_server 启动即退出：'
            tail -5 /tmp/server.log
            return 1
        fi
        sleep 0.25
    done
    echo 'FAIL: chat_server 15 秒内没开始监听：'
    tail -5 /tmp/server.log
    return 1
}

# 清理上一轮测试残留数据，保证可重复运行。
# 会重试：wsl 冷启动时 mysqld 可能还没就绪。清理失败必须中止——
# 残留数据会让后面的断言"假通过"（负路径验证那轮的真实事故：
# mysqld 恰好在重启窗口，清理静默失败，崩溃测试对着上一轮的旧数据通过了）
CLEAN_OK=0
for i in $(seq 1 30); do
    if mysql -u"$DB_USER" -p"$CHATROOM_DB_PASSWORD" chatroom < /home/le/chatroom/cleanup_test_data.sql 2>/dev/null; then
        CLEAN_OK=1
        break
    fi
    sleep 0.5
done
[ $CLEAN_OK -eq 1 ] || { echo 'FAIL: 清理数据库失败（MySQL 没起来？），中止'; exit 1; }

# 重启服务器：清掉内存里残留的房间状态（数据库清了但内存 map 还在）
pkill -f chat_server 2>/dev/null
wait_port_free
cd /home/le/chatroom/server
start_server || exit 1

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
wait_port_free
start_server || exit 1
echo '=== 房主名查库测试（verify：复活后 owner 字段）==='
python3 /home/le/chatroom/smoke_test_owner.py verify
RC4=$?

# 崩溃恢复测试：人还在线时 kill -9，断线清理（updateUserRoom 补写）没机会跑，
# 重登位置只能靠 create 命令自己即时落库（旧代码漏了这步）
kill $SRV 2>/dev/null
wait_port_free
echo '=== 崩溃恢复测试（setup：建房后挂住连接）==='
start_server || exit 1
python3 /home/le/chatroom/smoke_test_crash.py setup > /tmp/crash_setup.log 2>&1 &
SETUP=$!
# 轮询 READY：出现即表示 create 已成功（修复后此时库也已写完）
for i in $(seq 1 40); do
    grep -q READY /tmp/crash_setup.log 2>/dev/null && break
    sleep 0.25
done
# kill -9 模拟崩溃：连接还在，服务端没有任何收尾机会
kill -9 $SRV 2>/dev/null
wait $SETUP 2>/dev/null
RC6=$?
grep -E '^(PASS|FAIL|READY)' /tmp/crash_setup.log
if [ $RC6 -ne 0 ]; then
    echo 'FAIL crash setup 阶段失败：'
    cat /tmp/crash_setup.log
fi
wait_port_free
# 重启但不清理数据库：重登位置只能来自 create 当时落的库
start_server || exit 1
echo '=== 崩溃恢复测试（verify：kill -9 重启后重登）==='
python3 /home/le/chatroom/smoke_test_crash.py verify
RC6V=$?
[ $RC6V -ne 0 ] && RC6=1
kill $SRV 2>/dev/null
wait_port_free

# 密码哈希断言：测试账号落库必须是哈希形态（$argon2 前缀），不能是明文
HASHCHK=$(mysql -u"$DB_USER" -p"$CHATROOM_DB_PASSWORD" chatroom -N -e "SELECT password FROM users WHERE name='smokeaaa';" 2>/dev/null)
RC5=0
case "$HASHCHK" in
    '$argon2'*) echo 'PASS 密码落库为哈希' ;;
    *) echo "FAIL 密码落库不是哈希: [$HASHCHK]"; RC5=1 ;;
esac
echo '--- server.log 尾部 ---'
tail -4 /tmp/server.log
[ $RC1 -eq 0 ] && [ $RC2 -eq 0 ] && [ $RC3 -eq 0 ] && [ $RC4 -eq 0 ] && [ $RC5 -eq 0 ] && [ $RC6 -eq 0 ]
