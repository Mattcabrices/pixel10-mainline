# Runs on the phone: times the model while sampling memory speed and heat. Usage: membench.sh LABEL [PROMPT] [GEN]
# Five mid cores held at 2284 MHz; stops the test at 78 C.
cd /tmp/ai; D=/sys/class/devfreq; C=/sys/devices/system/cpu/cpufreq
t(){ cat /sys/class/thermal/thermal_zone*/temp 2>/dev/null | awk '$1>1000&&$1<150000&&$1>m{m=$1}END{printf "%d",m/1000}'; }
n=0; while [ $(t) -gt 42 ] && [ $n -lt 25 ]; do sleep 1; n=$((n+1)); done; b=$(t); mx=$b; : > s.txt
./llama-bench -m m.gguf -t 5 -C 0x7c --cpu-strict 1 -p ${2:-128} -n ${3:-32} -r 1 --delay 0 -o csv > o.csv 2> o.err & P=$!
while kill -0 $P 2>/dev/null; do c=$(t); [ $c -gt $mx ] && mx=$c; [ $c -ge 78 ] && { kill $P; echo "STOPPED at ${c}C"; }; echo "$(cat $D/gmc-freq/cur_freq) $(cat $D/memss-freq/cur_freq) $(cat $D/fabhbw-freq/cur_freq)" >> s.txt; sleep 0.2; done; wait $P; r=$?
echo "## $1 exit=$r ${b}C->${mx}C"; awk -F'","' 'NR==1{gsub(/"/,"");n=split($0,h,",");for(i=1;i<=n;i++)k[h[i]]=i;next}{gsub(/^"|"$/,"");print "   prompt",$k["n_prompt"],"gen",$k["n_gen"],"=>",$k["avg_ts"],"tokens/s"}' o.csv
for f in 1 2 3; do awk -v f=$f 'BEGIN{split("memory system fabric",N," ")}{c[int($f/1000000)]++;n++}END{printf "   %s MHz:",N[f];for(x in c)printf " %d=%d%%",x,100*c[x]/n;print ""}' s.txt; done; [ $r = 0 ] || tail -3 o.err
