"""Verify the packaged SD image directly, without mounting it on the host."""
import hashlib
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

def require(flag, problem):
    if not flag:
        raise ValueError(problem)

def read(*cmd):
    return subprocess.check_output(cmd,stderr=subprocess.DEVNULL)

def digest(p):
    with p.open('rb') as f:
        return hashlib.file_digest(f,'sha256').hexdigest()

def check(image,work):
    expected=image.with_suffix('.img.sha256').read_text().split()[0]
    require(digest(image)==expected, 'SD hash')
    with image.open('rb') as f:
        sector=f.read(512)
        require(sector[510:]==b'\x55\xaa' and struct.unpack_from('<I',sector,440)[0]==0x31614950,'disk signature')
        offset=1<<20
        for i,(name,size) in enumerate(zip(('boot','system','model','data'),(128,256,640,128))):
            record=sector[446+i*16:462+i*16]
            start,sectors=struct.unpack_from('<II',record,8)
            require(record[4]==(12 if i==0 else 131) and start*512==offset and sectors*512==size<<20,name)
            f.seek(offset)
            with (work/name).open('wb') as output:
                for _ in range(size):
                    chunk=f.read(1<<20)
                    require(len(chunk)==1<<20,'partition short')
                    output.write(chunk)
            offset+=size<<20
    for name in ('system','model','data'):
        subprocess.run(['e2fsck','-fn',str(work/name)],check=True,stdout=subprocess.DEVNULL)
    def boot(path):
        return read('mtype','-i',str(work/'boot'),'::'+path)
    for file in ('bootcode.bin','start.elf','fixup.dat','bcm2710-rpi-3-b.dtb','Image'):
        require(len(boot(file))>1000,file)
    require(b'root=PARTUUID=31614950-02' in boot('cmdline.txt'),'root ID')
    require(b'arm_64bit=1' in boot('config.txt'),'firmware')
    def system(path):
        return read('debugfs','-R','cat '+path,str(work/'system'))
    require(b'::once:/usr/sbin/supervisor' in system('/etc/inittab'),'init')
    require(b'mount_part 3 /model' in system('/etc/init.d/rcS'),'mount')
    require(len(system('/usr/share/ai/font.bin'))==32*65536,'font')
    for app in ['usr/sbin/supervisor','usr/bin/aid','usr/bin/ai-shell','usr/bin/controld','bin/busybox']:
        raw=system('/'+app)
        require(raw[:4]==b'\x7fELF' and raw[18:20]==b'\xb7\0',app)
    require(b'busybox' in read('debugfs','-R','stat /usr/bin/sha256sum',str(work/'system')),'sha256sum link')
    def metadata(path):
        return read('debugfs','-R','stat '+path,str(work/'system'))
    if b'Inode:' in metadata('/etc/pi3-debug'):
        client=system('/usr/bin/pi3-rule')
        require(client[18:20]==b'\xb7\0' and b'pi3-rule status' in client,'ARM SSH rule client')
        require(b'CODE %s' in client and b'numlock = ' in system('/usr/bin/aid'),'mouse code generation')
        require(b'Rule diagnostic unavailable' in system('/usr/sbin/supervisor'),'rule endpoint')
        require(b'auto=%s virtualLED=' in system('/usr/bin/controld'),'rule control')
        require(b'debug:x:504:504:' in system('/etc/passwd'),'diagnostic user')
        require(b'/etc/pi3-network' in system('/etc/init.d/rcS'),'network start')
        require(b'dropbear -w ' in system('/etc/pi3-network'),'root SSH disabled')
        require(b'pi3.log' in system('/usr/sbin/supervisor'),'diagnostic logging')
        require(b'eth0' in system('/usr/bin/pi3-status'),'status command')
        usb=system('/usr/bin/pi3-usb')
        require(usb[:4]==b'\x7fELF' and usb[18:20]==b'\xb7\0' and b'/run/pi3-usb.sock' in usb,'USB service')
        require(b'pi3-usb run FILE' in usb and b'stopped and restored' in usb,'mouse program runner')
        require(b'blink FILE' in usb and b'edit FILE REQUEST' in client and
                b'interval ' in system('/usr/bin/aid'),'wheel and timer support')
        require(b'repair FILE' in usb and b'PART %s Original Python:' in usb and
                b'/run/pi3-rule.sock' in usb and b'Repair limit reached' in usb and
                b'PART ' in system('/usr/bin/aid'),'local mouse program repair')
        require(b'/usr/bin/pi3-usb serve' in system('/etc/init.d/rcS'),'USB service startup')
        require(b'--usb-watch' in system('/usr/bin/pi3-status'),'USB capabilities')
        require(b'0600' in metadata('/etc/pi3-host-key'),'device key permissions')
        keys=system('/home/debug/.ssh/authorized_keys').splitlines()
        require(len(keys)==1 and keys[0].startswith(b'ssh-ed25519 '),'single login key')
        require(b'Inode:' in metadata('/usr/sbin/dropbear'),'SSH daemon')
        if b'/usr/sbin/mdnsd' in system('/etc/pi3-lease'):
            require(b'Inode:' in metadata('/usr/sbin/mdnsd'),'mDNS responder')
            require(b'Inode:' in metadata('/etc/mdns.d/ssh.service'),'mDNS service')
            print('PASS: mDNS responder and SSH service')
        print('PASS: SSH diagnostics, login key, permissions')
    else:
        require(b'Inode:' not in metadata('/usr/bin/pi3-usb'),'unexpected USB service')
        require(b'Inode:' not in metadata('/usr/sbin/dropbear'),'unexpected SSH server')
    expected_model='6eb923e7d26e9cea28811e1a8e852009b21242fb157b26149d3b188f3a8c8653'
    require(system('/etc/model.sha256').decode().split()==[expected_model,'/model/qwen.gguf'],'model manifest')
    model=work/'qwen.gguf'
    subprocess.run(['debugfs','-R','dump /qwen.gguf '+str(model),str(work/'model')],check=True)
    require(model.stat().st_size==397808192 and digest(model)==expected_model,'embedded GGUF')
    print('PASS: image, boot, filesystems, ARM64 programs, Japanese font, embedded Qwen')
if __name__=='__main__':
    with tempfile.TemporaryDirectory() as d:
        check(Path(sys.argv[1]).resolve(),Path(d))
