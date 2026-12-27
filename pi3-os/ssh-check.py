"""Boot an isolated copy and leave SSH on container loopback for a manual check.

python3 ssh-check.py sdcard.img [normal|missing]
The image's own SSH configuration and authorized keys are used unchanged.
"""
import argparse
import os
from pathlib import Path
import selectors
import socket
import subprocess
import sys
import tempfile
import time


STOP = Path('/work/stop-ssh-test')
ADDRESS = ('127.0.0.1', 2222)


def log(message):
    print(message, flush=True)


def stop_stamp():
    try:
        st = STOP.stat()
    except FileNotFoundError:
        return None
    return st.st_ino, st.st_mtime_ns


def run_checked(*args):
    result = subprocess.run(args, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if result.returncode:
        raise RuntimeError(f'{args[0]} failed: ' + result.stdout[-1024:].decode(errors='replace'))


def has_banner():
    # A successful connect only proves that QEMU has bound its forwarding port.
    try:
        with socket.create_connection(ADDRESS, timeout=1) as conn:
            buf = b''
            end = time.monotonic() + 1.5
            while len(buf) < 2048 and time.monotonic() < end:
                chunk = conn.recv(512)
                if not chunk:
                    break
                buf += chunk
                if any(line.startswith(b'SSH-2.0-') for line in buf.split(b'\n')[:-1]):
                    return True
    except OSError:
        pass
    return False


def monitor(p, mode, before):
    start = time.monotonic()
    next_probe, next_report = start + 3, start + 60
    ready = False
    pending = b''
    remaining = 16384
    with selectors.DefaultSelector() as selector:
        selector.register(p.stdout, selectors.EVENT_READ)
        while True:
            now = time.monotonic()
            stamp = stop_stamp()
            if stamp is not None and stamp != before:
                log('Stop requested via ' + str(STOP))
                return 0 if ready else 1
            if now - start >= 1200:
                log('Time limit reached (1200 s)')
                return 0 if ready else 1
            if now >= next_report:
                log(f'Elapsed {int(now-start)} s, SSH banner received: {ready}')
                next_report = now + 60
            if not ready and now >= next_probe:
                next_probe = now + 5
                if has_banner() and p.poll() is None:
                    ready = True
                    log(f'SSH_READY mode={mode} host={ADDRESS[0]} port={ADDRESS[1]}')
            if not selector.select(timeout=0.5):
                if p.poll() is not None:
                    raise RuntimeError(f'QEMU exited early ({p.returncode})')
                continue
            data = os.read(p.stdout.fileno(), 4096)
            if not data:
                raise RuntimeError('QEMU closed the serial console: ' +
                                   pending[-512:].decode(errors='replace'))
            pending += data
            if b'Kernel panic' in pending or b'Could not set up host forwarding' in pending:
                raise RuntimeError(pending[-1024:].decode(errors='replace'))
            *lines, pending = pending.split(b'\n')
            pending = pending[-4096:]
            for line in lines:
                if not remaining:
                    break
                text = line.strip().decode(errors='replace')
                if text:
                    text = ''.join(c for c in text[:min(384, remaining)] if c.isprintable())
                    log(text)
                    remaining = max(0, remaining-len(text)-1)


def test(image, mode, tmp):
    before = stop_stamp()
    disk, kernel = tmp/'sd.img', tmp/'Image'
    run_checked('cp', '--sparse=always', str(image), str(disk))
    if mode == 'missing':
        with disk.open('r+b') as f:
            f.seek(446 + 2*16)
            entry = f.read(16)
            if len(entry) != 16 or entry[4] != 0x83:
                raise ValueError('No Linux partition in MBR slot 3')
            f.seek(446 + 2*16)
            f.write(bytes(16))
    run_checked('mcopy', '-i', str(image)+'@@1048576', '::Image', str(kernel))
    args = [
        'qemu-system-aarch64', '-M', 'virt', '-cpu', 'cortex-a53', '-smp', '4', '-m', '1G',
        '-kernel', str(kernel), '-append',
        'console=ttyAMA0 root=PARTUUID=31614950-02 rootwait rootfstype=ext4 ro loglevel=6 pi3.emulation=1',
        '-drive', 'if=none,format=raw,id=d0,file='+str(disk),
        '-device', 'virtio-blk-device,drive=d0',
        '-netdev', 'user,id=lan,hostfwd=tcp:127.0.0.1:2222-:22',
        '-device', 'virtio-net-device,netdev=lan',
        '-no-reboot', '-display', 'none', '-serial', 'stdio', '-monitor', 'none',
    ]
    log(f'Starting QEMU virt ({mode}), SSH on container loopback only')
    with subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT) as p:
        try:
            return monitor(p, mode, before)
        finally:
            if p.poll() is None:
                p.terminate()
                try:
                    p.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    p.kill()
                    p.wait()
            log('QEMU stopped')


if __name__ == '__main__':
    sys.stderr = sys.stdout
    parser = argparse.ArgumentParser()
    parser.add_argument('image', type=Path)
    parser.add_argument('mode', choices=['normal', 'missing'], nargs='?', default='normal')
    args = parser.parse_args()
    try:
        with tempfile.TemporaryDirectory() as d:
            sys.exit(test(args.image.resolve(strict=True), args.mode, Path(d)))
    except (ValueError, OSError, RuntimeError) as e:
        log(f'ERROR: {e}')
        sys.exit(1)
