#!/bin/sh
# On the phone: OpenGL ES test, processor first, then the graphics chip. Stops on any kernel complaint.
A="/data/arch/arch-sh run"
dmesg | wc -l > /tmp/gl.mark; m=$(cat /tmp/gl.mark)
bad() { dmesg | tail -n +$((m+1)) | grep -iE "powervr|imagination|fault|timed out|hang|Oops|BUG|WARNING" ; }
$A 'cc -O2 -o /tmp/gles-test /opt/setup/gles-test.c -lEGL -lGLESv2 -lgbm' || exit 1
echo "== processor"; $A 'GALLIUM_DRIVER=llvmpipe LIBGL_ALWAYS_SOFTWARE=1 GBM_ALWAYS_SOFTWARE=1 timeout 40 /tmp/gles-test /dev/dri/renderD128 3 /tmp/cpu.ppm'
[ -c /dev/dri/renderD128 ] || { echo "no graphics node"; exit 1; }
echo "== graphics chip"; $A 'PVR_I_WANT_A_BROKEN_VULKAN_DRIVER=1 VK_DRIVER_FILES=$(ls /opt/pvr/share/vulkan/icd.d/*.json) GALLIUM_DRIVER=zink /tmp/gles-test /dev/dri/renderD128 '"${1:-30}"' /tmp/gpu.ppm' & p=$!
n=0; while kill -0 $p 2>/dev/null && [ $n -lt 60 ]; do sleep 1; n=$((n+1)); done; kill -0 $p 2>/dev/null && echo "STILL RUNNING after 60 s: leaving it alone"
wait $p; echo "exit $?"
echo "== kernel messages"; bad | tail -20; echo "(end)"
$A 'cmp /tmp/cpu.ppm /tmp/gpu.ppm && echo "pictures identical"'
