# small arm64 mainline 7.4 test kernel with the camera framework, private output only
export LC_ALL=C; M=${KERNEL:?set KERNEL to a mainline 7.4 tree}; N=${WORK:?set WORK to an empty folder}/out; mkdir -p $N; cd $M
make O=$N ARCH=arm64 LLVM=1 allnoconfig >/dev/null 2>&1
scripts/config --file $N/.config -e MODULES -e MODULE_UNLOAD -e PRINTK -e TTY -e SERIAL_AMBA_PL011 -e SERIAL_AMBA_PL011_CONSOLE -e BLK_DEV_INITRD -e BINFMT_ELF -e OF -e PM -e KUNIT -e I2C -e GPIOLIB -e REGULATOR -e COMMON_CLK -e FW_LOADER -e MEDIA_SUPPORT -e MEDIA_CAMERA_SUPPORT -e MEDIA_SUPPORT_FILTER -d MEDIA_SUBDRV_AUTOSELECT -e VIDEO_DEV -e MEDIA_CONTROLLER -e VIDEO_V4L2_SUBDEV_API -e VIDEO_CAMERA_SENSOR -m VIDEO_IMX355 -m VIDEO_IMX219 -e DEBUG_KERNEL -e PROVE_LOCKING -e DEBUG_ATOMIC_SLEEP -e PSCI_CHECKER -d PSCI_CHECKER
make O=$N ARCH=arm64 LLVM=1 olddefconfig >/dev/null 2>&1
grep -E "^CONFIG_(KUNIT|PM|V4L2_CCI_I2C|V4L2_FWNODE|V4L2_ASYNC|VIDEO_V4L2_SUBDEV_API|REGULATOR|COMMON_CLK|FW_LOADER|PROVE_LOCKING|VIDEO_IMX219)=" $N/.config
make O=$N ARCH=arm64 LLVM=1 -j10 Image modules 2>&1 | grep -E "error|Error" | head; ls -l $N/arch/arm64/boot/Image $N/Module.symvers; du -sh $N
