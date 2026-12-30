#!/bin/sh
# Runs on the phone, about 36 minutes: throttling against a fixed speed, which writes fastest once the phone is hot? Never above 1862 MHz.
# Each setting: cool down, start the model, 700 tokens to warm up, then 900 tokens that count. Pauses are included in the time.
O=/data/ai/throttle.txt; Q=/data/ai/qwen-code.sh; L=/tmp/big/serve.log
T(){ for z in /sys/class/thermal/thermal_zone*; do [ "$(cat $z/type)" = "$1" ] && echo $(($(cat $z/temp)/1000)); done; }
sh $Q status | grep -qx running && { echo "the model is in use"; exit 1; }
ask(){ printf '{"prompt":"%s","n_predict":%d,"temperature":0,"ignore_eos":true,"cache_prompt":false}' "$P" $1 > /tmp/rq.json; wget -T 1500 -qO /tmp/rs.json --header 'Content-Type: application/json' --post-file /tmp/rq.json http://127.0.0.1:8080/completion || return 1; }
val(){ grep -oE "\"$1\": ?[0-9.]+" /tmp/rs.json | tail -1 | sed 's/.*: *//' | cut -c1-5; }
P=""; i=0; while [ $i -lt 12 ]; do P="$P Linux on a phone needs drivers for storage, screen, network and heat. Each driver talks to one part of the chip."; i=$((i+1)); done; P="$P Write a long guide about how each of these drivers works."
one(){ n=$1; i=0; while { [ "$(T soc-thermal)" -gt 36 ] || [ "$(T battery-thermal)" -gt 32 ]; } && [ $i -lt 40 ]; do sleep 6; i=$((i+1)); done; s="$(T soc-thermal)/$(T battery-thermal)"
 KHZ=$2 TW=$3 CW=$4 sh $Q start > /dev/null || { echo "$n: did not start" >> $O; return; }
 ask 700 || { echo "$n: warm-up failed" >> $O; sh $Q stop >/dev/null; return; }; w=$(val predicted_per_second); c=$(grep -c "paused to cool" $L); t0=$(cut -d. -f1 /proc/uptime)
 ask 900 && echo "$n: start $s C | read $(val prompt_per_second) | write warm-up $w | WRITE STEADY $(val predicted_per_second) | pauses $(($(grep -c "paused to cool" $L)-c)) in $(($(cut -d. -f1 /proc/uptime)-t0)) s | end chip $(T soc-thermal) battery $(T battery-thermal) C" >> $O || echo "$n: failed" >> $O
 grep -E "average" $L | tail -1 >> $O
 sh $Q stop > /dev/null; }
echo "begin $(date)" >> $O
export THROTTLE=1; one "T throttle" 1862000 5 0x7c; unset THROTTLE; one "C fixed 1670" 1670000 5 0x7c; export THROTTLE=1; one "T again" 1862000 5 0x7c
echo "end $(date), kernel problems $(dmesg | grep -cE 'Call trace|BUG:|Oops|Out of memory'), battery $(cat /sys/class/power_supply/max77779-battery/capacity)%" >> $O
