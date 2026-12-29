# Runs on the phone. Usage: bench.sh LABEL MASK THREADS [PROMPT] [GEN]
cd /tmp/ai; t(){ cat /sys/class/thermal/thermal_zone*/temp 2>/dev/null | awk '$1>1000&&$1<150000&&$1>m{m=$1}END{printf "%d",m/1000}'; }
b=$(t); ./llama-bench -m m.gguf -t $3 -C $2 --cpu-strict 1 -p ${4:-128} -n ${5:-32} -r 1 --delay 0 -o csv > o.csv 2> o.err & P=$!; mx=$b
while kill -0 $P 2>/dev/null; do c=$(t); [ $c -gt $mx ] && mx=$c; [ $c -ge 78 ] && { kill $P; echo "STOPPED at ${c}C"; }; sleep 0.2; done; wait $P; r=$?
echo "$1 threads=$3 mask=$2 exit=$r temp ${b}C->max ${mx}C"; awk -F'","' 'NR==1{gsub(/"/,"");n=split($0,h,",");for(i=1;i<=n;i++)k[h[i]]=i;next}{gsub(/^"|"$/,"");print "   prompt",$k["n_prompt"],"gen",$k["n_gen"],"=>",$k["avg_ts"],"tokens/s"}' o.csv; [ $r = 0 ] || tail -5 o.err
