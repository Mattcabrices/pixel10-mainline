# Small arm64 7.4 test kernel in a private output folder. Source tree is only read.
export LC_ALL=C; M=${KERNEL:?set KERNEL to a mainline 7.4 tree}; N=${WORK:?set WORK to an empty folder}/out; mkdir -p $N; cd $M
make O=$N ARCH=arm64 LLVM=1 allnoconfig >/dev/null 2>&1
scripts/config --file $N/.config -e MODULES -e MODULE_UNLOAD -e PRINTK -e TTY -e SERIAL_AMBA_PL011 -e SERIAL_AMBA_PL011_CONSOLE -e BLK_DEV_INITRD -e BINFMT_ELF -e KUNIT -e I2C -e GPIOLIB -e REGULATOR -e OF -e PROC_FS -e SYSFS -e DEBUG_KERNEL -e PROVE_LOCKING -e REGULATOR_RT6160 -e MULTIUSER -e ARM_AMBA -e RD_GZIP
make O=$N ARCH=arm64 LLVM=1 olddefconfig >/dev/null 2>&1; sed -i 's/^CONFIG_REGULATOR_RT6160=y/# CONFIG_REGULATOR_RT6160 is not set/' $N/.config
scripts/config --file $N/.config -m REGULATOR_RT6160; make O=$N ARCH=arm64 LLVM=1 olddefconfig >/dev/null 2>&1
grep -E "^CONFIG_(I2C|REGMAP_I2C|REGULATOR|REGULATOR_RT6160|GPIOLIB|KUNIT|PROVE_LOCKING|SERIAL_AMBA_PL011_CONSOLE|MODULES)=" $N/.config
nice -n 10 make O=$N ARCH=arm64 LLVM=1 -j9 Image modules 2>&1 | grep -vE "^  (CC|AR|LD|AS|HOST|GEN|UPD|WRAP|OBJ|SYSHDR|CALL|CHK|KSYM|NM|VDSO)" | tail -8
ls -l $N/arch/arm64/boot/Image; du -sm $N
