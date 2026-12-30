# Runs on the phone (image 10 or later). Memory speed: read it, watch it under load, or try one step higher.
#   mem-speed.sh read              changes nothing
#   mem-speed.sh load              changes nothing; samples speeds while the AI model runs
#   mem-speed.sh step NAME HZ      raises the minimum for one domain (gmc, memss, fabhbw), runs the model, puts it back
# "set_freq" is not used: in this driver it changes nothing. Only min_freq/max_freq send a request to the chip.
S=${S:-/sys}; AI=${AI:-/tmp/ai}; HOT=${HOT:-75}; START=${START:-45}; MASK=${MASK:-0x7c}; T=${T:-5}
dir(){ for d in "$S"/class/devfreq/*"$1"*; do [ -r "$d/cur_freq" ] && { echo "$d"; return; }; done; return 1; }
# Hottest real sensor in whole C. Ignores errors and the 150+ C placeholder. Prints 999 if nothing is readable, so tests refuse to run.
temp(){ m=0; for z in "$S"/class/thermal/thermal_zone*/temp; do v=$(cat "$z" 2>/dev/null) || continue; case $v in ''|*[!0-9]*) continue;; esac
  [ "$v" -gt 1000 ] && [ "$v" -lt 150000 ] && [ "$v" -gt $m ] && m=$v; done; [ $m = 0 ] && echo 999 || echo $((m/1000)); }
speeds(){ for n in gmc memss fabhbw; do d=$(dir $n) && f=$(cat "$d/cur_freq" 2>/dev/null) && [ -n "$f" ] && printf '%s=%s ' $n $((f/1000000)) || printf '%s=? ' $n; done; }
errs(){ dmesg 2>/dev/null | grep -cE 'MIPM vote|unknown live PF'; }
info(){ for n in gmc memss fabhbw; do d=$(dir $n) || { echo "$n: not found"; continue; }
  echo "$n now $(cat "$d/cur_freq") min $(cat "$d/min_freq") max $(cat "$d/max_freq") gov $(cat "$d/governor")"; echo "  steps: $(cat "$d/available_frequencies")"; done; echo "hottest sensor $(temp) C, vote errors so far $(errs)"; }
run(){ b=$(temp); [ "$b" -le "$START" ] || { echo "REFUSED: hottest sensor is $b C, wait until it is $START C or less"; return 2; }
  ( cd "$AI" && exec ./llama-bench -m m.gguf -t $T -C $MASK --cpu-strict 1 -p 128 -n 64 -r 1 --delay 0 -o csv ) > "$AI/mem.csv" 2> "$AI/mem.err" & P=$!
  i=0; mx=$b; hot=0; while kill -0 $P 2>/dev/null; do c=$(temp); [ $c -gt $mx ] && mx=$c
    [ $c -ge "$HOT" ] && { kill $P; hot=1; echo "STOPPED at $c C"; break; }
    [ $((i%5)) = 0 ] && echo "  $(speeds)MHz, $c C"; i=$((i+1)); sleep 0.2; done
  wait $P; r=$?; P=; echo "result: exit $r, $b C -> max $mx C, vote errors $(errs)"
  awk -F'","' 'NR==1{gsub(/"/,"");n=split($0,h,",");for(i=1;i<=n;i++)k[h[i]]=i;next}{gsub(/^"|"$/,"");print "  prompt",$k["n_prompt"],"write",$k["n_gen"],"=>",$k["avg_ts"],"tokens/s"}' "$AI/mem.csv"
  [ $hot = 0 ] && return $r || return 3; }
P=; D=; undo(){ [ -n "$P" ] && kill $P 2>/dev/null; [ -n "$D" ] && { echo 0 > "$D/min_freq"; echo "put back: min $(cat "$D/min_freq")"; D=; }; }
trap undo EXIT; trap 'exit 130' INT TERM HUP
case $1 in
read) info;;
load) info; echo "idle:"; for i in 1 2 3 4 5; do echo "  $(speeds)MHz"; sleep 0.5; done; echo "model running:"; run;;
step) d=$(dir "$2") || { echo "no such domain: $2"; exit 1; }
  case " $(cat "$d/available_frequencies") " in *" $3 "*) ;; *) echo "REFUSED: $3 is not a listed step for $2"; exit 1;; esac
  b=$(temp); [ "$b" -le "$START" ] || { echo "REFUSED: hottest sensor is $b C, wait until it is $START C or less"; exit 2; }
  e=$(errs); D=$d; echo "$3" > "$d/min_freq" || exit 1; sleep 0.5; echo "asked $2 for at least $3, now $(cat "$d/cur_freq")"
  [ "$(errs)" = "$e" ] || { echo "REFUSED BY THE CHIP: see dmesg"; exit 4; }
  [ "$(cat "$d/cur_freq")" -ge "$3" ] || { echo "NO EFFECT: the chip did not go up to it"; exit 5; }
  run;;
*) sed -n '2,5p' "$0"; exit 1;; esac
