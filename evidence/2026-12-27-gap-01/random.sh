#!/bin/bash
set -euo pipefail
python3 - <<'PY'
import random,subprocess,hashlib
R=random.Random(3568)
frames=[]
expected=[]
epoch=1
seq=0xffffffff
events=recovery=missing=duplicate=backwards=unknown=0
for i in range(30000):
    if i and R.randrange(67)==0:
        epoch+=1
        seq=R.randrange(1<<32)
        recovery+=1
    elif i:
        step=R.choice([-40,-1,0,1,1,1,2,6,11,65536,(1<<31)-1,1<<31])
        seq=(seq+step)&0xffffffff
        if step!=1: events+=1
        if step==0: duplicate+=1
        elif step<0 or step>=1<<31: backwards+=1
        elif step>1: missing+=step-1; unknown+=1
    frames.append(f"g{i} {epoch} {seq} {100000000000+i*33333333}\n")
    expected.append((epoch,seq,events,recovery,missing,duplicate,backwards,recovery,unknown))
stream=''.join(frames).encode()
print('seed=3568 sha256='+hashlib.sha256(stream).hexdigest())
for mode in ['0','1']:
    p=subprocess.run(['build/host-next/replay_capture_gaps',mode],input=stream,capture_output=True,timeout=20)
    assert p.returncode==0
    result=p.stdout.decode().splitlines()
    assert len(result)==len(expected)
    for i,(row,oracle) in enumerate(zip(result,expected)):
        a=row.split(',')
        assert a[0]==f'g{i}' and a[1]==mode and tuple(map(int,a[2:]))==oracle,(i,a,oracle)
    print('PASS managed='+mode+' rows='+str(len(result))+' output_sha256='+hashlib.sha256(p.stdout).hexdigest())
    print('last='+result[-1])
PY
