#!/bin/bash
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# 连跑三轮 TSan 压测，汇总结果
for i in 1 2 3; do
    bash "${ROOT}/run_tsan_stress.sh" > /tmp/tsan_run_$i.log 2>&1
    echo "--- 第 $i 轮 ---"
    grep -E 'ALL PASS|FAIL|压测完成' /tmp/tsan_run_$i.log
    grep -A6 'TSan 报告统计' /tmp/tsan_run_$i.log | head -7
done
