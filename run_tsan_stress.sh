#!/bin/bash
# TSan 压测编排：启 TSan 版服务器 → 跑压测 → 收集 TSan 报告

# 数据库口令走环境变量，本地从 .env.local 读（已 gitignore）
if [ -f /home/le/chatroom/.env.local ]; then
    set -a; . /home/le/chatroom/.env.local; set +a
fi

pkill -f chat_server 2>/dev/null
sleep 0.5
cd /home/le/chatroom/server

export TSAN_OPTIONS="halt_on_error=0:second_deadlock_stack=1:history_size=7:log_path=/tmp/tsan_report"
rm -f /tmp/tsan_report.*
./chat_server_tsan > /tmp/server_tsan.log 2>&1 &
SRV=$!
sleep 2

python3 /home/le/chatroom/stress_test.py
RC=$?

kill $SRV 2>/dev/null
sleep 2

echo "=== TSan 报告统计 ==="
if ls /tmp/tsan_report.* 1>/dev/null 2>&1; then
    grep -h "WARNING: ThreadSanitizer" /tmp/tsan_report.* | sort | uniq -c
else
    echo "无 TSan 报告文件（零报警）"
fi
echo "--- 服务器日志尾部 ---"
tail -3 /tmp/server_tsan.log
exit $RC
