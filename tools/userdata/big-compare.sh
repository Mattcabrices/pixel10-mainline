M=/data/models/qwen4-35b-a3b/Qwen4-35B-A3B-UD-IQ2_XXS-00001-of-00002.gguf; P="A steam engine turns heat into motion. Early engines cooled the whole cylinder with cold water after each stroke, then had to heat it again, which wasted most of the coal. James Watt noticed this in 1765 while repairing a model engine. Explain in one paragraph what he changed, why it saved coal, and what it meant for factories."
hot(){ m=0; for z in /sys/class/thermal/thermal_zone*/temp; do v=$(cat $z 2>/dev/null) || continue; [ "${v:-0}" -gt $m ] && [ "$v" -lt 150000 ] && m=$v; done; echo $((m/1000)); }
while read -r r mem t mask khz; do i=0; while [ $(hot) -gt 45 ] && [ $i -lt 45 ]; do sleep 1; i=$((i+1)); done; echo "== $r: memory $mem, $t cores, $khz kHz"
KHZ=$khz timeout 60 sh /data/ai/big.sh $mem $r /data/ai/llama-cli -m $M -t $t -C $mask --cpu-strict 1 -c 2048 -nr --no-warmup --temp 0 -rea off -st -n 40 -p "$P" | grep -vE "^  [0-9]"; grep Generation /tmp/big/$r.out; done <<L
a 4224 5 0x7c 2284000
b 3148 5 0x7c 2284000
c 3148 5 0x7c 2284000
d 4224 5 0x7c 2284000
e 4224 3 0x1c 2284000
f 4224 5 0x7c 1800000
L
cat /sys/devices/system/cpu/cpufreq/policy*/scaling_cur_freq | tr '\n' ' '; for d in gmc memss; do cat /sys/class/devfreq/$d-freq/cur_freq; done
