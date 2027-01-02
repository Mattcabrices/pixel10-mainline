# Build and boot old, patch 1, and patch 1+2 side by side.
export LC_ALL=C; M=${KERNEL:?set KERNEL to a mainline 7.4 tree}; W=${WORK:?set WORK to an empty folder}; N=$W/out; D="$(cd "$(dirname "$0")" && pwd)"
cat > $W/init.c <<'C'
#define S(n,a,b,c) ({register long x8 asm("x8")=n;register long x0 asm("x0")=(long)(a);register long x1 asm("x1")=(long)(b);register long x2 asm("x2")=(long)(c);asm volatile("svc 0":"+r"(x0):"r"(x8),"r"(x1),"r"(x2):"memory");x0;})
static void load(const char*p){long fd=S(56,-100,p,0);long r=S(273,fd,"",0);if(r)S(64,1,"LOAD FAILED\n",12);}
void _start(void){load("/regmap-i2c.ko");load("/rt6160-regulator.ko");load("/rt6160_test.ko");S(142,0xfee1dead,672274793,0x4321fedc);for(;;);}
C
clang --target=aarch64-linux-gnu -nostdlib -static -ffreestanding -fuse-ld=lld -O1 -o $W/init $W/init.c || exit 1
one(){ v=$1; B=$W/$v; rm -rf $B; mkdir -p $B $B.r; cp "$D/shim.h" "$D/rt6160_test.c" $B/
if [ $v = old ]; then cp $M/drivers/regulator/rt6160-regulator.c $B/; else cp $M/drivers/regulator/rt6160-regulator.c $B/ && (cd $B && for i in $(seq ${v#p}); do patch -sp3 < "$D"/../000$i-*.patch; done) || return 1; fi
printf 'obj-m := rt6160-regulator.o rt6160_test.o\nCFLAGS_rt6160-regulator.o := -DRT6160_SHIM_OWNER -include $(src)/shim.h\n' > $B/Makefile
make -C $N M=$B ARCH=arm64 LLVM=1 W=1 -j3 modules > $B.build 2>&1; echo "== $v build $?"; grep -A5 -E "error|warning" $B.build | head -20
cp $B/*.ko $W/init $N/drivers/base/regmap/regmap-i2c.ko $B.r/; (cd $B.r; find . | cpio -o -H newc 2>/dev/null > $B.cpio)
timeout 50 qemu-system-aarch64 -M virt -cpu cortex-a57 -smp 2 -m 512 -display none -serial stdio -monitor none -nic none -no-reboot -kernel $N/arch/arm64/boot/Image -initrd $B.cpio -append "console=ttyAMA0 rdinit=/init loglevel=7" > $B.log 2>&1 </dev/null; echo "$v qemu $?"
grep -aE "ok [0-9]|EXPECTATION|ASSERTION|left on|startup uses|# Totals|WARNING|BUG|panic|LOAD FAILED|lockdep|Call trace" $B.log | sort | uniq -c | sort -k2 | head -40; }
for v in old p1 p2; do one $v > $W/$v.out 2>&1 & done; wait; cat $W/old.out $W/p1.out $W/p2.out
