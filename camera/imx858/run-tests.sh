# Build and boot the real imx858 driver with its fake-hardware tests. Optional $1: folder with imx858.c
export LC_ALL=C; W=${WORK:?set WORK to an empty folder}; N=$W/out; D="$(cd "$(dirname "$0")" && pwd)"; M=${KERNEL:?set KERNEL to a mainline 7.4 tree}
cat > $W/init.c <<'C'
#define S(n,a,b,c) ({register long x8 asm("x8")=n;register long x0 asm("x0")=(long)(a);register long x1 asm("x1")=(long)(b);register long x2 asm("x2")=(long)(c);asm volatile("svc 0":"+r"(x0):"r"(x8),"r"(x1),"r"(x2):"memory");x0;})
static void load(const char*p){long fd=S(56,-100,p,0);long r=S(273,fd,"",0);if(r)S(64,1,"LOAD FAILED\n",12);}
void _start(void){load("/regmap-i2c.ko");load("/v4l2-cci.ko");load("/imx858.ko");load("/imx858_test.ko");S(142,0xfee1dead,672274793,0x4321fedc);for(;;);}
C
clang --target=aarch64-linux-gnu -nostdlib -static -ffreestanding -fuse-ld=lld -O1 -o $W/init $W/init.c || exit 1
B=$W/b; rm -rf $B $B.r; mkdir -p $B $B.r; cp "$D"/shim.h "$D"/imx858_test.c "$D"/imx858.c $B/
printf 'obj-m := imx858.o imx858_test.o\nCFLAGS_imx858.o := -DIMX858_SHIM_OWNER -include $(src)/shim.h\n' > $B/Makefile
make -C $N M=$B ARCH=arm64 LLVM=1 W=1 -j8 modules > $B.build 2>&1; echo "build $?"; grep -A6 -E "error|warning" $B.build | head -50
[ -f $B/imx858_test.ko ] || exit 1; modinfo -F depends $B/imx858.ko $B/imx858_test.ko; cp $B/*.ko $W/init $(find $N -name regmap-i2c.ko -o -name v4l2-cci.ko) $B.r/; (cd $B.r; find . | cpio -o -H newc 2>/dev/null > $B.cpio)
timeout 50 qemu-system-aarch64 -M virt -cpu cortex-a57 -smp 2 -m 512 -display none -serial stdio -monitor none -nic none -no-reboot -kernel $N/arch/arm64/boot/Image -initrd $B.cpio -append "console=ttyAMA0 rdinit=/init loglevel=7" > "$W/test.log" 2>&1 </dev/null; echo "qemu $?"
grep -aE "ok [0-9]|EXPECTATION|ASSERTION|uses [0-9]|# Totals|WARNING|BUG|panic|LOAD FAILED|Unknown symbol|Call trace|left on|accepted" "$W/test.log" | head -60
