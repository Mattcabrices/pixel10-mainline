# Runs on the phone: starts the AI model (local connections only).
# Asks for fast memory while the model runs and drops the request when it stops for any reason
# except kill -9 on this script. Stops the model if the chip reaches 78 C or the battery 42 C. Never uses the big core.
cd /tmp/ai; D=/sys/class/devfreq; C=/sys/devices/system/cpu/cpufreq; P=
say(){ echo "$(cut -d. -f1 /proc/uptime)s $*" >> guard.log; }
mem(){ echo ${1}000000 > $D/gmc-freq/min_freq; echo ${2}000000 > $D/memss-freq/min_freq; say "memory request $1/$2, now $(cat $D/gmc-freq/cur_freq)/$(cat $D/memss-freq/cur_freq)"; }
stop(){ trap - EXIT INT TERM HUP; [ -n "$P" ] && kill $P 2>/dev/null && wait $P 2>/dev/null; mem 0 0; say "stopped"; exit; }
trap stop EXIT INT TERM HUP
echo $$ > serve.pid; mem 3148 800
# Settle at the lowest speed anyone asks for, so dropping our request really lowers it (needs image 11).
for d in gmc-freq memss-freq fabhbw-freq; do grep -q powersave $D/$d/available_governors && echo powersave > $D/$d/governor; done
for p in 2 5; do echo ${CPU_KHZ:-2284000} > $C/policy$p/scaling_max_freq; done
./llama-server -m m.gguf --host 127.0.0.1 --port 8080 -t 5 -C 0x7c --cpu-strict 1 --poll 0 -c 8192 -np 1 --jinja --no-webui > server.log 2>&1 & P=$!; echo $P > server.pid
# The battery has its own, much lower limit (tenths of a degree): Linux does not slow charging here when it gets warm.
B=/sys/class/power_supply/max77779-battery; n=0
while kill -0 $P 2>/dev/null; do t=$(cat $B/temp 2>/dev/null)
[ "${t:-999}" -lt "${BATT_MAX:-420}" ] || { say "battery too warm or unreadable: ${t:-none}"; exit; }
[ $((n % 60)) -eq 0 ] && say "battery $t tenths C, $(cat $B/current_now) uA, $(cat $B/capacity)%"; n=$((n+1))
for z in /sys/class/thermal/thermal_zone*; do c=$(cat $z/temp 2>/dev/null); [ "${c:-0}" -ge 78000 ] && [ "$c" -lt 150000 ] && { say "too hot: $(cat $z/type) $c"; exit; }; done; sleep 0.3; done
say "model exited by itself"
