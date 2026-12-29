# Runs on the phone. Usage: memset.sh GMC_MHZ MEMSS_MHZ [FABHBW_MHZ]  (0 = give up our request)
D=/sys/class/devfreq; echo ${1}000000 > $D/gmc-freq/min_freq; echo ${2}000000 > $D/memss-freq/min_freq; [ -n "$3" ] && echo ${3}000000 > $D/fabhbw-freq/min_freq; sleep 0.5
echo "asked $1/$2/${3:--}, now $(($(cat $D/gmc-freq/cur_freq)/1000000))/$(($(cat $D/memss-freq/cur_freq)/1000000))/$(($(cat $D/fabhbw-freq/cur_freq)/1000000)) MHz"
