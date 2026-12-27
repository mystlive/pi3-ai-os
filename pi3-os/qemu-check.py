"""Boot the disk on QEMU's Pi 3 model with the kernel and DTB extracted from FAT.
The firmware is not emulated. The original file is not modified.
"""
import argparse, mmap, os, sys, subprocess, tempfile, time, selectors
from pathlib import Path

def test(image, tmp, mode):
    disk=tmp/'sd.img'
    subprocess.run(['cp','--sparse=always',str(image),str(disk)],check=True)
    with disk.open('r+b') as f:
        f.truncate(2<<30)
        if mode=='missing':
            f.seek(446+2*16)
            f.write(bytes(16))
        if mode in ('corrupt','full-corrupt'):
            with mmap.mmap(f.fileno(),0) as data:
                start=data.find(b'GGUF\x03\0\0\0',385<<20,1025<<20)
                if start<0: raise RuntimeError('model not found')
                data[start if mode=='corrupt' else start+8192] ^= 1
    for name in ['Image','bcm2710-rpi-3-b.dtb','cmdline.txt']:
        subprocess.run(['mcopy','-i',str(image)+'@@1048576','::'+name,str(tmp/name)],check=True)
    dtb=tmp/'bcm2710-rpi-3-b.dtb'
    # Model B normally assigns PL011 to Bluetooth. Only the test DT enables
    # serial for capture by QEMU, leaving the SD's HDMI-only config intact.
    node=subprocess.check_output(['fdtget',str(dtb),'/aliases','uart0'],text=True).strip()
    subprocess.run(['fdtput','-d',str(dtb),'/aliases','serial1'],check=True)
    subprocess.run(['fdtput','-t','s',str(dtb),'/aliases','serial0',node],check=True)
    for unused in [node+'/bluetooth','/soc/serial@7e215040','/soc/mmcnr@7e300000']:
        subprocess.run(['fdtput','-t','s',str(dtb),unused,'status','disabled'],check=True)
    if mode in ('chat','rules'):
        # Route the existing terminal's output to the test serial console.
        for parent in ['/soc','/']:
            for child in subprocess.check_output(['fdtget','-l',str(dtb),parent],text=True).split():
                if child.split('@')[0] in ('fb','framebuffer'):
                    path=parent.rstrip('/')+'/'+child
                    subprocess.run(['fdtput','-t','s',str(dtb),path,'status','disabled'],check=True)
    subprocess.run(['fdtput','-t','s',str(dtb),node,'status','okay'],check=True)
    cmdline=(tmp/'cmdline.txt').read_text().strip().replace('quiet loglevel=3','loglevel=6')
    cmdline=cmdline.replace('console=tty1','console=ttyAMA0,115200 earlycon=pl011,0x3f201000 pi3.emulation=1')
    if mode=='full-corrupt':
        cmdline=cmdline.replace('pi3.verify=quick','pi3.verify=full')
    cmd=['qemu-system-aarch64','-M','raspi3b','-m','1G','-smp','4','-no-reboot',
         '-kernel',str(tmp/'Image'),'-dtb',str(dtb),'-append',cmdline,
         '-drive','if=sd,format=raw,file='+str(disk),'-display','none','-serial','stdio',
         '-monitor','none','-nic','none']
    p=subprocess.Popen(cmd,stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.STDOUT)
    try:
        selector=selectors.DefaultSelector()
        selector.register(p.stdout,selectors.EVENT_READ)
        buf=b''
        deadline=time.monotonic()+950
        asked=False
        steps=[
            (b'YES / NO >', b'YES\r'),
            (b'auto=active virtualLED=', b'8'),
            (b'source=sim on=30 off=27', b'9'),
            (b'automation stopped', b'8'),
            (b'auto=stopped virtualLED=OFF', None)
        ]
        while time.monotonic()<deadline:
            if not selector.select(timeout=1):
                continue
            data=os.read(p.stdout.fileno(),4096)
            if not data: break
            sys.stdout.buffer.write(data)
            sys.stdout.flush()
            buf=(buf+data)[-32768:]
            if mode in ('missing','corrupt','full-corrupt'):
                if b'OS ready' in buf: raise SystemExit('invalid model accepted')
                if b'ERROR Maintenance: model missing or hash mismatch' in buf:
                    print('PASS: rejected '+mode+' model')
                    return
            elif b'OS ready' in buf and not asked:
                if b'CPU temperature verified via AI' not in buf or b'Model sample matched' not in buf: break
                print('PASS: Linux + init + model + first inference + CPU temperature',flush=True)
                if mode=='boot': return
                time.sleep(2)
                if mode=='rules': p.stdin.write(b'7sim on=30 off=27\r')
                else: p.stdin.write(b'5What is 2+2? Reply in one digit.\r')
                p.stdin.flush()
                asked=True
                buf=b''
                deadline=time.monotonic()+600
            elif mode=='rules' and asked:
                if b'ERROR ' in buf or b'mismatch' in buf: break
                if steps[0][0] in buf:
                    matched,keys=steps.pop(0)
                    print('PASS rule:',matched,flush=True)
                    if keys is None: return
                    buf=b''
                    time.sleep(2)
                    p.stdin.write(keys)
                    p.stdin.flush()
            elif asked and b'\n4\n' in buf.replace(b'\r',b''):
                print('PASS: terminal + free question + correct response')
                return
            if b'Kernel panic' in buf or (b'ERROR Maintenance:' in buf and b'\n' in buf.split(b'ERROR Maintenance:',1)[1]):
                break
        raise SystemExit('OS readiness was not confirmed')
    finally:
        p.terminate()
        try: p.wait(timeout=5)
        except subprocess.TimeoutExpired:
            p.kill()
            p.wait()

if __name__=='__main__':
    parser=argparse.ArgumentParser()
    parser.add_argument('image',type=Path)
    parser.add_argument('mode',choices=['boot','chat','rules','missing','corrupt','full-corrupt'],nargs='?',default='boot')
    args=parser.parse_args()
    with tempfile.TemporaryDirectory() as d:
        test(args.image.resolve(),Path(d),args.mode)
