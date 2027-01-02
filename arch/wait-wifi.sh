#!/bin/bash
[ -e /run/trial/wifi ] || exit 0
for i in {1..75}; do busctl --system status org.freedesktop.NetworkManager >/dev/null 2>&1 && exit 0; sleep 0.2; done
echo "no NetworkManager, starting without a Wi-Fi menu"
