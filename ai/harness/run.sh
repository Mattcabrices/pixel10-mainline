#!/bin/sh
# Runs on the phone: runs the command given on stdin inside the box. usage: run.sh SECONDS
W=/data/qwen-work; C=$(head -c 20000); chown -hR 1500:1500 $W; /data/ai/runbox /data/devroom $W "${1:-60}" /bin/sh -c '/bin/sh -c "$1"; r=$?; [ $r = 0 ] || echo "[exit code $r]"' _ "$C" 2>&1 < /dev/null | head -c 100000 > /run/qwen-run.out
head -c 5000 /run/qwen-run.out; n=$(wc -c < /run/qwen-run.out); [ "$n" -gt 5000 ] && { echo; echo "[... $n characters in total, the end is:]"; tail -c 2500 /run/qwen-run.out; }; exit 0
