#!/bin/bash
# For the phone's owner: choose omamobile's unlock PIN (4 digits or more). You type it into the phone's own passwd program; nothing is stored here.
cd "$(dirname "$0")/.."; export MSYS_NO_PATHCONV=1 SSH_OPTS=-tt
echo "Looking for the phone (about 15 seconds)..."
PHONE_ADDR=$(bash tools/phone-ssh.sh --addr | tail -1); export PHONE_ADDR
exec bash tools/phone-ssh.sh '/data/arch/session shell "echo Choose a PIN for omamobile, digits only, typed twice. Nothing shows while you type.; passwd phone"'
