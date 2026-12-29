export LC_ALL=C; exec 2>&1; V=/root/pixel10/vk; M=$(ls -d $V/src/mesa-*); S="/mnt/c/Pixel 10 Mainline/gpu/first-calc"; L=/usr/aarch64-linux-gnu/lib; B=$V/bundle; export PATH=$V/host/bin:$PATH
[ -s $V/arm/lib/libvulkan_powervr_mesa.so ] || { echo "no driver"; exit 1; }
# test program
cd $V/calc && aarch64-linux-gnu-gcc -O2 -Wall -Wextra -Werror -I. -idirafter /usr/include -o gpu-calc "$S/gpu-calc.c" -ldl || exit 1
aarch64-linux-gnu-gcc -O2 -Wall -shared -fPIC -I$M/include/drm-uapi -o rehearse.so "$S/rehearse-ioctl.c" -ldl || exit 1
# phone bundle: own C library, since the phone's system uses a different one
mkdir -p $B; cp -L $L/ld-linux-aarch64.so.1 $L/libc.so.6 $L/libm.so.6 $L/libstdc++.so.6 $L/libgcc_s.so.1 $V/arm/lib/libdrm.so.2 $V/arm/lib/libvulkan_powervr_mesa.so $V/calc/gpu-calc $B/ || exit 1
for x in libdl.so.2 libpthread.so.0 librt.so.1; do [ -e $L/$x ] && cp -L $L/$x $B/; done
Z=$(find /usr/aarch64-linux-gnu $V/arm -name 'libz.so.1*' | head -1); [ -n "$Z" ] && cp -L "$Z" $B/libz.so.1
aarch64-linux-gnu-strip --strip-unneeded $B/*.so* $B/gpu-calc
echo "missing libraries:"; for f in $B/*; do aarch64-linux-gnu-readelf -d $f 2>/dev/null | sed -n 's/.*NEEDED.*\[\(.*\)\]/\1/p'; done | sort -u | while read n; do [ -e $B/$n ] || echo "  $n"; done; ls -l $B; du -sh $B
# pretend GPU, separate from the installed driver
cd $V; meson configure b-arm -Dtools=drm-shim > shim.log 2>&1 && nice -n 10 ninja -j8 -C b-arm src/imagination/drm-shim/libpowervr_noop_drm_shim.so >> shim.log 2>&1; r=$?; echo "pretend GPU build $r"; [ $r = 0 ] || { tail -15 shim.log; exit 1; }
Q="timeout 60 qemu-aarch64-static -E LD_LIBRARY_PATH=$B:$L -E PVR_SHIM_DEVICE_BVNC=71.2.2448.1212 -E PVR_I_WANT_A_BROKEN_VULKAN_DRIVER=1 -E LD_PRELOAD=$V/calc/rehearse.so:$V/b-arm/src/imagination/drm-shim/libpowervr_noop_drm_shim.so"
R="$B/ld-linux-aarch64.so.1 --library-path $B:$L $B/gpu-calc $B/libvulkan_powervr_mesa.so"
for c in "info:" "info:-E REFUSE_UNMAP=1" "run:-E REFUSE_UNMAP=1"; do echo "######## $c"; $Q ${c#*:} $R ${c%%:*} > r.txt 2>&1; echo "exit $?"; grep -v 'about to' r.txt | uniq -c | tail -45; done
