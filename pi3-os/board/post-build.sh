#!/bin/bash
set -eu
here=$(cd "$(dirname "$0")"; pwd)
target=$1
export OUT=$(dirname "$BUILD_DIR")
export ASSETS=${ASSETS:-$(dirname "$OUT")/assets}
export PATH=/usr/bin:/bin:$PATH
bash "$here/../cross.sh"
DESTDIR="$target" cmake --install "$OUT/pi3-runtime" --strip
install -d "$target"/{model,data,run,usr/share/ai,etc/init.d}
install -m644 "$here/inittab" "$target/etc/inittab"
install -m755 "$here/rcS" "$target/etc/init.d/rcS"
if [ -s "$here/debug.pub" ]; then
    "$OUT/host/bin/aarch64-linux-gcc" -Os -Wall -Wextra -Werror -s "$here/clock.c" -o "$target/usr/sbin/pi3-clock"
    "$OUT/host/bin/aarch64-linux-gcc" -Os -Wall -Wextra -Werror -s "$here/../runtime/pi3-rule.c" -o "$target/usr/bin/pi3-rule"
    "$OUT/host/bin/aarch64-linux-gcc" -Os -Wall -Wextra -Werror -s "$here/../runtime/pi3-usb.c" -o "$target/usr/bin/pi3-usb"
    test -x "$target/usr/sbin/dropbear"
    test -x "$target/usr/sbin/mdnsd"
    test -x "$target/usr/bin/dropbearkey"
    for name in pi3-network pi3-lease pi3-status; do
        /bin/sh -n "$here/$name"
    done
    install -m755 "$here/pi3-status" "$target/usr/bin/pi3-status"
    install -m755 "$here/pi3-network" "$here/pi3-lease" "$target/etc/"
    install -d -m755 "$target/home/debug" "$target/home/debug/.ssh"
    install -m644 "$here/debug.pub" "$target/home/debug/.ssh/authorized_keys"
    keys="$(dirname "$OUT")/device"
    install -d -m700 "$keys"
    if [ ! -f "$keys/host" ]; then
        dropbearkey -t ed25519 -f "$keys/host" >/dev/null
    fi
    install -m600 "$keys/host" "$target/etc/pi3-host-key"
    dropbearkey -y -f "$keys/host" | awk '$1=="ssh-ed25519" {print "pi3-ai",$1,$2}' > "$keys/known_hosts"
    test -s "$keys/known_hosts"
    touch "$target/etc/pi3-debug"
    chmod 0644 "$target/etc/pi3-debug"
fi
python3 "$here/font.py" "$target/usr/share/ai/font.bin"
cp /usr/share/doc/unifont/copyright "$target/usr/share/ai/unifont-copyright"
cp "$ASSETS/llama/LICENSE" "$target/usr/share/ai/llama-license"
echo '6eb923e7d26e9cea28811e1a8e852009b21242fb157b26149d3b188f3a8c8653  /model/qwen.gguf' > "$target/etc/model.sha256"
# Only derive the quick check from the pinned model.
(cd "$ASSETS"; echo "6eb923e7d26e9cea28811e1a8e852009b21242fb157b26149d3b188f3a8c8653  qwen.gguf" | sha256sum -c -)
python3 - "$ASSETS/qwen.gguf" "$target/etc/model.sample" <<'PY'
import os, struct, sys
with open(sys.argv[1],'rb') as src, open(sys.argv[2],'wb') as dst:
    size=os.fstat(src.fileno()).st_size
    dst.write(struct.pack('<Q',size))
    for offset in (0, size//2, size-4096):
        src.seek(offset)
        dst.write(src.read(4096))
PY
for app in usr/bin/aid usr/bin/ai-shell usr/bin/controld usr/sbin/supervisor usr/bin/sha256sum; do
    test -e "$target/$app" || { echo "Missing $app"; exit 1; }
done
