#!/bin/bash
# Use a fresh Linux working directory for each release.
set -euo pipefail
here=$(cd "$(dirname "$0")"; pwd)
base=$(realpath -m "${1:-/work/pi3}")
mkdir -p "$base"
export FORCE_UNSAFE_CONFIGURE=1 JOBS=${JOBS:-10}
export OUT="$base/output" ASSETS="$base/assets" BR2_DL_DIR="$base/dl"
mkdir -p "$ASSETS" "$BR2_DL_DIR"/{rpi-firmware,linux} "$base/external"
fetch() {
    local file=$1 sha=$2 url=$3
    if [ ! -f "$file" ]; then
        curl -fLsS --retry 3 --connect-timeout 25 "$url" -o "$file.part"
        echo "$sha  $file.part" | sha256sum -c -
        mv "$file.part" "$file"
    fi
    echo "$sha  $file" | sha256sum -c -
}
linux=576cc10e1ed50a9eacffc7a05c796051d7343ea4
firmware=5476720d52cf579dc1627715262b30ba1242525e
llama=4801e3c567d5131dd41b387df5f2d4b1370d92be
fetch "$ASSETS/br.tar.xz" 858c945fd98894e68c0ee92ed70fe3f083eff32776da25c42605394993ac0a07 https://buildroot.org/downloads/buildroot-2025.02.21.tar.xz
fetch "$ASSETS/llama.tar.gz" 8e37522d821b341b324c691caaf8fa9181ec690b7692760d41c113b235e39942 "https://codeload.github.com/ggml-org/llama.cpp/tar.gz/$llama"
fetch "$ASSETS/qwen.gguf" 6eb923e7d26e9cea28811e1a8e852009b21242fb157b26149d3b188f3a8c8653 https://huggingface.co/bartowski/Qwen2.5-0.5B-Instruct-GGUF/resolve/main/Qwen2.5-0.5B-Instruct-Q4_K_M.gguf
fetch "$BR2_DL_DIR/linux/linux-$linux.tar.gz" dab3052783c68c46a5bc645b1c38d9705da995ab42823566518b62eb1fa1ef97 "https://codeload.github.com/raspberrypi/linux/tar.gz/$linux"
fetch "$BR2_DL_DIR/rpi-firmware/rpi-firmware-$firmware.tar.gz" 00fe5487376e9d5ed14cbc72a9b7a5bd8d6900c84aee10f6d656f192a26d161c "https://codeload.github.com/raspberrypi/firmware/tar.gz/$firmware"
if [ ! -f "$base/br/.extracted" ]; then
    mkdir -p "$base/br"
    tar -xf "$ASSETS/br.tar.xz" -C "$base/br" --strip-components=1
    touch "$base/br/.extracted"
fi
if [ ! -f "$ASSETS/llama/.extracted" ]; then
    mkdir -p "$ASSETS/llama"
    tar -xf "$ASSETS/llama.tar.gz" -C "$ASSETS/llama" --strip-components=1
    touch "$ASSETS/llama/.extracted"
fi
cp -a "$here"/{external.desc,external.mk,Config.in,board,configs,cross.sh,runtime} "$base/external/"
profile=offline
if [ -n "${2:-}" ]; then
    profile=debug
fi
if [ -e "$base/profile" ] && [ "$(cat "$base/profile")" != "$profile" ]; then
    echo 'Use a separate work directory for each image profile.' >&2
    exit 1
fi
printf '%s\n' "$profile" > "$base/profile"
if [ "$profile" = debug ]; then
    ssh-keygen -l -f "$2" | grep -q '(ED25519)$'
    awk 'NR==1 && $1=="ssh-ed25519" && $2 ~ /^[a-zA-Z0-9+\/=]+$/ {print $1, $2; valid=1} END {exit !(NR==1 && valid)}' "$2" > "$base/external/board/debug.pub"
    defconfig="$base/external/configs/pi3_ai_defconfig"
    cat "$here/board/debug-br.fragment" >> "$defconfig"
    sed -i '/^BR2_LINUX_KERNEL_CONFIG_FRAGMENT_FILES=/s|"$| $(BR2_EXTERNAL_PI3_PATH)/board/debug-linux.fragment"|; /^BR2_PACKAGE_BUSYBOX_CONFIG_FRAGMENT_FILES=/s|"$| $(BR2_EXTERNAL_PI3_PATH)/board/debug-busybox.fragment"|' "$defconfig"
    echo 'debug 504 debug 504 ! /home/debug /bin/sh - Diagnostic' >> "$base/external/board/users"
fi
chmod +x "$base"/external/board/{post-build.sh,post-image.sh,rcS}
# Avoid converting hundreds of optional driver modules into built-ins.
tar -xOf "$BR2_DL_DIR/linux/linux-$linux.tar.gz" "linux-$linux/arch/arm64/configs/bcmrpi3_defconfig" |
    sed -n 's/^\(CONFIG_[A-Za-z0-9_]*\)=m$/# \1 is not set/p' > "$base/external/board/omit-modules.fragment"
test -s "$base/external/board/omit-modules.fragment"
make -C "$base/br" O="$OUT" BR2_EXTERNAL="$base/external" pi3_ai_defconfig
make -C "$OUT" -j"$JOBS" BR2_JLEVEL="$JOBS"
python3 "$here/check-image.py" "$OUT/images/sdcard.img"
