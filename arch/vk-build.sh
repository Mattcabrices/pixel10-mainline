#!/bin/bash
# Build the open PowerVR Vulkan driver (with our linear-filter change) on the phone.
set -e
cd /opt/src/mesa-036c26c8*
[ -e /opt/src/b/build.ninja ] || meson setup /opt/src/b . -Dbuildtype=release -Db_ndebug=true -Dprefix=/opt/pvr -Dlibdir=lib -Dplatforms=wayland -Dgallium-drivers= -Dvulkan-drivers=imagination -Dimagination-srv=false -Dopengl=false -Dgles1=disabled -Dgles2=disabled -Degl=disabled -Dglx=disabled -Dgbm=disabled -Dglvnd=disabled -Dllvm=enabled -Dvulkan-layers= >/var/log/vk-setup.log 2>&1 || { tail -15 /var/log/vk-setup.log; exit 1; }
taskset -c 0-6 ninja -C /opt/src/b -j7 install > /var/log/vk-build.log 2>&1 || { grep -E "error|FAILED" -A5 /var/log/vk-build.log | head -40; exit 1; }
ls -l /opt/pvr/lib/*.so /opt/pvr/share/vulkan/icd.d; cat /opt/pvr/share/vulkan/icd.d/*.json
