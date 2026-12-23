#!/bin/sh
# Pushes build/wiibeam.wuhb to a Wii U over the network, into wiiu/apps/wiibeam/ on the SD card.
#
# On the console: open Aroma and enable the FTPiiU plugin (Aroma's plugin menu, or the ftpiiu_plugin),
# which serves the SD card over FTP. Note the IP it shows.
#
# Usage: ./send.sh <wii-u-ip>        e.g. ./send.sh 192.168.0.42
#        WIIU_IP=192.168.0.42 ./send.sh
set -e
cd "$(dirname "$0")"

IP="${1:-$WIIU_IP}"
if [ -z "$IP" ]; then
    echo "Usage: ./send.sh <wii-u-ip>   (enable the FTPiiU plugin on the console first)" >&2
    exit 1
fi

[ -f build/wiibeam.wuhb ] || ./build.sh

# FTPiiU serves the SD card under /fs/vol/external01. --ftp-create-dirs makes the wiibeam folder if needed.
curl --connect-timeout 10 --ftp-create-dirs -T build/wiibeam.wuhb \
    "ftp://${IP}/fs/vol/external01/wiiu/apps/wiibeam/wiibeam.wuhb"

echo "Sent to ${IP}. Launch WiiBeam from the Wii U Menu (Aroma)."
