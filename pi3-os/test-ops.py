"""Linux native tests. Supply an aid executable and GGUF or a single controld executable."""
import contextlib, os, re, socket, sys

@contextlib.contextmanager
def launch(argv,disconnect_status=0):
    left,right=socket.socketpair(socket.AF_UNIX,socket.SOCK_SEQPACKET)
    if left.fileno()!=3: raise RuntimeError("fd3 reserved")
    pid=os.fork()
    if not pid:
        left.close()
        os.dup2(right.fileno(),3,inheritable=True)
        right.close()
        os.execvp(argv[0],argv)
    right.close()
    left.settimeout(180)
    try:
        yield left
    finally:
        left.close()
        _,status=os.waitpid(pid,0)
        code=os.waitstatus_to_exitcode(status)
        if code!=disconnect_status: raise RuntimeError("program exited with status "+str(code))

def response(channel,request):
    if request is not None:
        channel.send(request.encode())
    while True:
        data=channel.recv(4096)
        if not data: raise RuntimeError("disconnected")
        if data!=b"PROGRESS": break
    return data.decode()

def expect(channel,request,wanted):
    actual=response(channel,request)
    if actual!=wanted: raise ValueError((request,actual,wanted))
    print('PASS',request,actual,flush=True)

on='{"op":"set","id":"led","value":true}'
off='{"op":"set","id":"led","value":false}'
if len(sys.argv)==3:
    with launch(sys.argv[1:]) as s:
        expect(s,None,'READY')
        expect(s,'BOOT CPU温度を確認','RESULT {"op":"read","id":"cpu_temp"}')
        for q,action in [('CPU温度を確認','{"op":"read","id":"cpu_temp"}'),
                         ('空きメモリを確認','{"op":"read","id":"mem_free"}'),
                         ('LEDを点灯',on),('LEDを消灯',off),
                         ('電源状態を確認','{"op":"read","id":"power"}')]:
            expect(s,'OP '+q,'RESULT '+action)
        expect(s,'CHAT What is 2+2? Reply in one digit.','TEXT 4')
        code=response(s,'CODE 左クリック(left)で点灯、右クリック(right)で消灯。この2つだけ。')
        if not code.startswith('TEXT if '):
            raise ValueError(code)
        blocks=code[5:].splitlines()
        if len(blocks)!=4:
            raise ValueError(code)
        found={}
        for cond,stmt in zip(blocks[::2],blocks[1::2]):
            button=re.fullmatch(r'(?:if|elif) ([a-z]+):',cond)
            assign=re.fullmatch(r'    numlock = ([01])',stmt)
            if not button or not assign:
                raise ValueError(code)
            found[button[1]]=int(assign[1])
        if found!={'left':1,'right':0}:
            raise ValueError(code)
        print('PASS generated mouse program',found)
elif len(sys.argv)==2:
    # The real supervisor terminates controld by signal. Unexpected peer
    # closure here must cause an error exit, never a silent control loop.
    with launch(sys.argv[1:],disconnect_status=1) as s:
        invalid='ERROR No active confirmation'
        expect(s,'YES',invalid)
        expect(s,'CHECK '+on,'ERROR CPU probe mismatch')
        expect(s,'OP '+on,'CONFIRM Virtual LED ON?')
        expect(s,'NO','TEXT Cancelled')
        expect(s,'YES',invalid)
        expect(s,'OP '+on,'CONFIRM Virtual LED ON?')
        s.send(b'RESET')
        expect(s,'YES',invalid)
        expect(s,'OP '+on+' {}','ERROR Rejected control request')
        expect(s,'OP '+on+'\x00','ERROR Invalid control packet')
        expect(s,'OP '+on,'CONFIRM Virtual LED ON?')
        expect(s,'YES','TEXT Virtual LED ON')
        expect(s,'YES',invalid)
        expect(s,'OP '+off,'CONFIRM Virtual LED OFF?')
        expect(s,'YES','TEXT Virtual LED OFF')
else:
    raise SystemExit('test-ops.py <aid> <model> OR test-ops.py <controld>')
