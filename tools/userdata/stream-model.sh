#!/bin/bash
# PC: streams one Hugging Face file straight to the phone in 512 MiB pieces, 4 at a time. Nothing is stored on the PC.
# usage: stream-model.sh URL SIZE SHA256 PHONE_FILE   (PHONE_ADDR must be set). Safe to rerun: finished pieces are skipped.
cd "$(dirname "$0")/../.." || exit 1; URL=$1; SIZE=$2; SHA=$3; OUT=$4; C=536870912; export URL SIZE OUT C
N=$(( (SIZE + C - 1) / C ))
bash tools/phone-ssh.sh "grep -q ' /data ext4 rw' /proc/mounts || exit 1; mkdir -p $OUT.parts; [ -f $OUT ] || truncate -s $SIZE $OUT" </dev/null || { echo "phone not ready"; exit 1; }
piece(){ k=$1; a=$((k*C)); b=$((a+C-1)); [ $b -ge $SIZE ] && b=$((SIZE-1)); want=$((b-a+1))
 bash tools/phone-ssh.sh "[ -f $OUT.parts/$k ]" </dev/null && return 0
 for t in 1 2 3 4; do got=$(curl -sfL --connect-timeout 20 --speed-limit 50000 --speed-time 40 -r $a-$b "$URL" | bash tools/phone-ssh.sh "dd of=$OUT bs=1M seek=$((k*512)) iflag=fullblock conv=notrunc 2>&1 | sed -n 's/^\([0-9]*\) bytes.*/\1/p'"); [ "$got" = $want ] && { bash tools/phone-ssh.sh "touch $OUT.parts/$k" </dev/null; echo "piece $((k+1))/$N ok $(date +%T)"; return 0; }; echo "piece $k try $t got '$got' want $want"; sleep 5; done; return 1; }
export -f piece; export N; seq 0 $((N-1)) | xargs -P 4 -I{} bash -c 'piece {}' || { echo "INCOMPLETE"; exit 1; }
H=$(bash tools/phone-ssh.sh "sync; echo 3 > /proc/sys/vm/drop_caches; sha256sum $OUT | cut -c1-64" </dev/null); [ "$H" = "$SHA" ] && { bash tools/phone-ssh.sh "rm -r $OUT.parts" </dev/null; echo "HASH-OK $OUT"; } || { echo "HASH-BAD $OUT $H"; exit 1; }
