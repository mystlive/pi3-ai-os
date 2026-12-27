"""Linux host regression for the actual aid and controld binaries."""
from pathlib import Path
import sys, time
exec(Path(__file__).with_name('test-ops.py').read_text().split('if len(sys.argv)==3:')[0])

def ask(s, msg, prefix):
    s.send(msg.encode())
    while True:
        b=s.recv(4096)
        if b!=b'PROGRESS':break
    text=b.decode()
    if not text.startswith(prefix):
        raise ValueError((msg,text,prefix))
    print('PASS',msg,text,flush=True)
    return text

aid, model, controller = sys.argv[1:4]
draft='{"on":30,"off":27}'
phrase='30℃以上でLEDを点灯し、27℃以下で消灯'
with launch([aid,model]) as s:
    expect(s,None,'READY')
    for q,out in [(phrase,draft),('on=30 off=27',draft),
                  ('on=55 off=50','{"on":55,"off":50}'),
                  ('Turn the LED on at 42 C or above and off at 39 C or below','{"on":42,"off":39}')]:
        ask(s,'RULE '+q,'DRAFT '+out)
    expect(s,'OP CPU温度を確認','RESULT {"op":"read","id":"cpu_temp"}')
with launch([controller],disconnect_status=1) as s:
    plan='PLAN '+draft+' sim '+phrase
    for bad in ['sim 暑ければ点灯','sim '+phrase+'しないで','sim on=30 off=31',
                'sim on=31 off=27','gpu on=30 off=27','sim on=30 off=27!',
                'sim on=100 off=27','sim 30℃以上でファンを回し、27℃以下で消灯']:
        ask(s,'PLAN '+draft+' '+bad,'ERROR ')
    ask(s,plan,'CONFIRM ')
    ask(s,'NO','TEXT Cancelled')
    ask(s,'YES','ERROR ')
    ask(s,plan,'CONFIRM ')
    s.send(b'RESET')
    ask(s,'YES','ERROR ')
    ask(s,plan,'CONFIRM ')
    ask(s,'YES','TEXT auto=active virtualLED=OFF')
    t=time.monotonic()
    ask(s,'YES','ERROR ')
    ask(s,'OP '+on,'ERROR Stop')
    ask(s,plan,'ERROR Stop')
    s.send(b'RESET')
    for i,state in enumerate(('ON','ON','OFF','ON'),1):
        time.sleep(max(0,t+i+.2-time.monotonic()))
        answer=ask(s,'WATCH','TEXT auto=active virtualLED='+state)
        assert 'missed=0' in answer and 'ticks='+str(i+1)+' ' in answer
    ask(s,'STOP','HALTED ')
    ask(s,'WATCH','TEXT auto=stopped virtualLED=OFF')
    ask(s,plan,'CONFIRM ')
    ask(s,'STOP','HALTED ')
    ask(s,'YES','ERROR ')
    if len(sys.argv)==5:
        sensor=Path(sys.argv[4])
        sensor.write_text('30500')
        ask(s,'PLAN '+draft+' cpu on=30 off=27','CONFIRM CPU')
        ask(s,'YES','TEXT auto=active virtualLED=ON')
        sensor.write_text('invalid')
        time.sleep(1.2)
        assert 'reason=sensor-fault' in ask(s,'WATCH','TEXT auto=stopped virtualLED=OFF')
        sensor.write_text('30500')
        ask(s,'WATCH','TEXT auto=stopped virtualLED=OFF')
print('PASS automation')
