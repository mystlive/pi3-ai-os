#!/bin/bash
set -eu
here=$(cd "$(dirname "$0")"; pwd)
assets=${ASSETS:-$(dirname "$(dirname "$BUILD_DIR")")/assets}
cd "$BINARIES_DIR"
cp "$here/cmdline.txt" rpi-firmware/cmdline.txt
sed -i '1s/$/ pi3.verify=quick/' rpi-firmware/cmdline.txt
cp "$here/config.txt" rpi-firmware/config.txt
tmp=$(mktemp -d "$BUILD_DIR"/pi3-images.XXXXXX)
mkdir "$tmp"/{model,empty}
cp "$assets/qwen.gguf" "$tmp/model/"
cp /usr/share/common-licenses/Apache-2.0 "$tmp/model/LICENSE"
echo 'Qwen2.5-0.5B-Instruct Q4_K_M | Qwen | GGUF quantization by bartowski | Apache-2.0' > "$tmp/model/NOTICE"
(cd "$tmp/model"; echo "6eb923e7d26e9cea28811e1a8e852009b21242fb157b26149d3b188f3a8c8653  qwen.gguf" | sha256sum -c -)
chmod 0644 "$tmp"/model/*
/usr/sbin/mkfs.ext4 -q -L model -m0 -O ^has_journal -d "$tmp/model" -F "$tmp/model.ext4" 640M
/usr/sbin/mkfs.ext4 -q -L data -m0 -F "$tmp/data.ext4" 128M
cp --sparse=always "$tmp/model.ext4" "$tmp/data.ext4" .
"$HOST_DIR/bin/genimage" --rootpath "$tmp/empty" --tmppath "$tmp/gi" --inputpath "$BINARIES_DIR" --outputpath "$BINARIES_DIR" --config "$here/genimage.cfg"
sha256sum sdcard.img >sdcard.img.sha256
