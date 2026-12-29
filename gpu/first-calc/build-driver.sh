export LC_ALL=C; exec 2>&1; V=/root/pixel10/vk; M=$(ls -d $V/src/mesa-*); D=$V/src/libdrm-2.4.134; cd $V
timeout 90 pacman -S --needed --noconfirm spirv-llvm-translator python-ply > $V/pac.log 2>&1 || { tail -5 $V/pac.log; exit 1; }
echo "27.0.0-freepvr.036c26c" > $M/VERSION
cat > cross.ini <<C
[binaries]
c = 'aarch64-linux-gnu-gcc'
cpp = 'aarch64-linux-gnu-g++'
ar = 'aarch64-linux-gnu-ar'
strip = 'aarch64-linux-gnu-strip'
pkg-config = 'pkg-config'
[properties]
pkg_config_libdir = '$V/arm/lib/pkgconfig'
[host_machine]
system = 'linux'
cpu_family = 'aarch64'
cpu = 'armv8-a'
endian = 'little'
C
DO="-Dintel=disabled -Dradeon=disabled -Damdgpu=disabled -Dnouveau=disabled -Dvmwgfx=disabled -Dtests=false -Dman-pages=disabled -Dvalgrind=disabled -Dcairo-tests=disabled --libdir lib"
meson setup $D b-drm-host $DO --prefix $V/host > drm-host.log 2>&1 && ninja -C b-drm-host install >> drm-host.log 2>&1; echo "libdrm host $?"
meson setup $D b-drm-arm $DO --prefix $V/arm --cross-file cross.ini > drm-arm.log 2>&1 && ninja -C b-drm-arm install >> drm-arm.log 2>&1; echo "libdrm arm $?"
MO="-Dplatforms= -Dgallium-drivers= -Dvulkan-drivers=imagination -Dimagination-srv=false -Dvulkan-layers= -Dopengl=false -Dgles1=disabled -Dgles2=disabled -Degl=disabled -Dglx=disabled -Dglvnd=disabled -Dgbm=disabled -Dgallium-va=disabled -Dgallium-rusticl=false -Dmicrosoft-clc=disabled -Dlmsensors=disabled -Dhtml-docs=disabled -Dvalgrind=disabled -Dlibunwind=disabled -Dzstd=disabled -Dshader-cache=disabled -Dexpat=disabled -Dxmlconfig=disabled -Dandroid-libbacktrace=disabled --buildtype release -Db_ndebug=true --libdir lib"
PKG_CONFIG_PATH=$V/host/lib/pkgconfig meson setup $M b-host $MO --prefix $V/host -Dmesa-clc=enabled -Dprecomp-compiler=enabled -Dinstall-mesa-clc=true -Dinstall-precomp-compiler=true > host-setup.log 2>&1; r=$?; echo "host setup $r"; [ $r = 0 ] || { tail -15 host-setup.log; exit 1; }
T=$(ninja -C b-host -t targets all | grep -oE '^[^:]*/(mesa_clc|vtn_bindgen2|pco_clc|pdsc_precomp):' | tr -d :); echo "tools: $T"
s=$(date +%s); nice -n 10 ninja -j8 -C b-host $T > host-build.log 2>&1; r=$?; echo "host tools $r in $(( $(date +%s)-s )) s"; [ $r = 0 ] || { grep -nE 'error|FAILED' host-build.log | head -15; exit 1; }
mkdir -p host/bin; for t in $T; do cp b-host/$t host/bin/; done; export PATH=$V/host/bin:$PATH
meson setup $M b-arm $MO --prefix $V/arm --cross-file cross.ini -Dllvm=disabled -Dmesa-clc=system -Dprecomp-compiler=system > arm-setup.log 2>&1; r=$?; echo "arm setup $r"; [ $r = 0 ] || { tail -15 arm-setup.log; exit 1; }
s=$(date +%s); nice -n 10 ninja -j8 -C b-arm install > arm-build.log 2>&1; r=$?; echo "arm build $r in $(( $(date +%s)-s )) s"; [ $r = 0 ] || { grep -nE 'error|FAILED' arm-build.log | head -15; exit 1; }
find arm -name '*.so*' -o -name '*icd*' | xargs ls -l; aarch64-linux-gnu-readelf -d arm/lib/libvulkan_powervr_mesa.so | grep NEEDED; echo BUILD DONE
