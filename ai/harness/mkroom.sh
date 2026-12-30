#!/bin/sh
# Runs on the phone: builds the small file tree Qwen lives in (RAM only). usage: mkroom.sh DIR
R=$1; [ -n "$R" ] && [ ! -e "$R" ] || { echo "folder missing or already there"; exit 1; }
grep -q '^/dev/[^ ]* /data ext4 rw' /proc/mounts || { echo "/data is not connected"; exit 1; }
umask 022; mkdir -p $R/bin $R/lib $R/usr/lib $R/etc/ssl/certs $R/work $R/models $R/tmp $R/dev /data/qwen-work
: > $R/dev/null; : > $R/dev/urandom; chown 1500:1500 /data/qwen-work; chmod 700 /data/qwen-work
cp /usr/bin/ssl_client /data/ai/readpage $R/bin/; cp /lib/ld-musl-aarch64.so.1 $R/lib/; cp -L /usr/lib/libssl.so.3 /usr/lib/libcrypto.so.3 $R/usr/lib/
cp -L /etc/ssl/cert.pem $R/etc/ssl/certs/ca-certificates.crt; ln -s certs/ca-certificates.crt $R/etc/ssl/cert.pem; cp /etc/ssl/openssl.cnf $R/etc/ssl/ 2>/dev/null
grep '^nameserver' /etc/resolv.conf > $R/etc/resolv.conf; echo 'qwen:x:1500:1500::/work:/none' > $R/etc/passwd
