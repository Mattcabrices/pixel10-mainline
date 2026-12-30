#!/bin/sh
# Runs on the phone. Starts or stops the 35B as a coding server, locked in its own room. usage: qwen-code.sh start|stop|status
# It holds about 70 C by slowing the cores (THROTTLE= turns that off, then it pauses at 73 C instead).
# TW and CW: how many cores write, and which (reading always uses all five middle cores).
# Default: it can use every file except raw partitions. MODE=locked: only /work.
R=/run/qwen; MODE=${MODE:-open}; PIDF=/run/qwen.pid; LOG=/tmp/big/serve.log
up(){ [ -s $PIDF ] && kill -0 "$(cat $PIDF)" 2>/dev/null; }
case "$1" in
start) up && { echo "already running"; exit 0; }; mkdir -p /tmp/big; [ -d $R ] || sh /data/ai/mkroom.sh $R || exit 1
 if [ $MODE = open ]; then A="open - -"; B=/data/ai; MD=/data/models; J=/run/qwen-mcp.json; else A="$R /data/qwen-work /data/models"; B=/bin; MD=/models; J=/etc/mcp.json; cp /data/ai/llama-server $R/bin/; fi
 echo '{"mcpServers":{"web":{"command":"'$B'/readpage","args":[],"timeout_ms":60000}}}' > $([ $MODE = open ] && echo $J || echo $R$J)
 THROTTLE=${THROTTLE-1} COOL=1 EVERY=200 KHZ=${KHZ:-1862000} setsid sh /data/ai/big.sh 3148 serve /data/ai/jail $A $B/llama-server \
  -m $MD/qwen4-35b-a3b/Qwen4-35B-A3B-UD-IQ2_XXS-00001-of-00002.gguf --host 127.0.0.1 --port 8080 -t ${TW:-5} -C ${CW:-0x7c} -tb 5 -Cb 0x7c --cpu-strict 1 --cpu-strict-batch 1 --poll 0 -c ${CTX:-16384} -np 1 -nr --no-warmup --jinja -rea ${THINK:-off} \
  --tools read_file,file_glob_search,grep_search,write_file,edit_file --mcp-servers-config $J > $LOG 2>&1 < /dev/null & echo $! > $PIDF
 i=0; while [ $i -lt 90 ]; do wget -qO- http://127.0.0.1:8080/health 2>/dev/null | grep -q ok && { echo "ready after ${i}s"; exit 0; }; up || { echo "it stopped:"; tail -5 $LOG; tail -5 /tmp/big/serve.err; exit 1; }; sleep 1; i=$((i+1)); done; echo "not ready yet"; exit 1;;
stop) up && { kill "$(cat $PIDF)"; sleep 3; tail -2 $LOG; } || echo "not running"; rm -f $PIDF;;
status) up && echo running || echo "not running"; tail -3 $LOG 2>/dev/null;;
*) echo "start, stop or status";; esac
