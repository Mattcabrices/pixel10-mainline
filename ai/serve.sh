# Runs on the phone: starts the AI model (local connections only).
# Asks for fast memory while the model runs and drops the request when it stops for any reason
# except kill -9 on this script. Never uses the big core.
# Heat: lowers the CPU speed one step a second from 70 C, raises it again below 65 C, and stops the model
# at 78 C, at 42 C battery, or when no chip temperature can be read. Settings: SLOW_C FAST_C STOP_C BATT_MAX.
cd ${AI_DIR:-/tmp/ai}; S=${SYS:-/sys}; D=$S/class/devfreq; C=$S/devices/system/cpu/cpufreq; P=
SLOW=${SLOW_C:-70}; FAST=${FAST_C:-65}; STOP=${STOP_C:-78}; TOP=${CPU_KHZ:-2284000}; LOW=900000; STEP=200000; CAP=$TOP
say(){ echo "$(cut -d. -f1 /proc/uptime)s $*" >> guard.log; }
mem(){ echo ${1}000000 > $D/gmc-freq/min_freq; echo ${2}000000 > $D/memss-freq/min_freq; say "memory request $1/$2, now $(cat $D/gmc-freq/cur_freq)/$(cat $D/memss-freq/cur_freq)"; }
stop(){ trap - EXIT INT TERM HUP; [ -n "$P" ] && kill $P 2>/dev/null && wait $P 2>/dev/null; cap $TOP; mem 0 0; say "stopped"; exit; }
cap(){ CAP=$1; for p in 2 5; do echo $1 > $C/policy$p/scaling_max_freq; done; }
trap stop EXIT INT TERM HUP
echo $$ > serve.pid; mem 3148 800
# Settle at the lowest speed anyone asks for, so dropping our request really lowers it (needs image 11).
for d in gmc-freq memss-freq fabhbw-freq; do grep -q powersave $D/$d/available_governors && echo powersave > $D/$d/governor; done
cap $TOP
./llama-server -m m.gguf --host 127.0.0.1 --port 8080 -t 5 -C 0x7c --cpu-strict 1 --poll 0 -c 8192 -np 1 --jinja --no-webui > server.log 2>&1 & P=$!; echo $P > server.pid
# The battery has its own, much lower limit (tenths of a degree): Linux does not slow charging here when it gets warm.
B=$S/class/power_supply/max77779-battery; n=0
while kill -0 $P 2>/dev/null; do t=$(cat $B/temp 2>/dev/null)
[ "${t:-999}" -lt "${BATT_MAX:-420}" ] || { say "battery too warm or unreadable: ${t:-none}"; exit; }
[ $((n % 60)) -eq 0 ] && say "battery $t tenths C, $(cat $B/current_now) uA, $(cat $B/capacity)%"; n=$((n+1))
h=0; hz=none
for z in $S/class/thermal/thermal_zone*; do c=$(cat $z/temp 2>/dev/null); [ "${c:-0}" -gt 1000 ] && [ "$c" -lt 150000 ] && [ "$c" -gt $h ] && { h=$c; hz=$(cat $z/type); }; done
[ $h -gt 0 ] || { say "no chip temperature can be read"; exit; }
[ $h -ge ${STOP}000 ] && { say "too hot: $hz $h"; exit; }
if [ $((n % 3)) -eq 0 ]; then
if [ $h -ge ${SLOW}000 ] && [ $CAP -gt $LOW ]; then c=$((CAP - STEP)); [ $c -lt $LOW ] && c=$LOW; cap $c; say "slowing to $((c / 1000)) MHz: $hz $h"
elif [ $h -lt ${FAST}000 ] && [ $CAP -lt $TOP ]; then c=$((CAP + STEP)); [ $c -gt $TOP ] && c=$TOP; cap $c; say "speeding up to $((c / 1000)) MHz: $hz $h"; fi; fi
sleep 0.3; done
say "model exited by itself"
