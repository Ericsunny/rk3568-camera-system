"""Check the two isolated format-failure trials without loading a target binary."""
from pathlib import Path
import csv, json, re

def require(cond,what):
    if not cond: raise ValueError("retry " + what)

def series(folder):
    folder=Path(folder)
    k=folder.name
    require(k in ('R1','R2'),'id')
    succeeds=k=='R1'
    count=1 if succeeds else 2
    dq=120 if succeeds else 121
    def text(n):return (folder/n).read_text(encoding='utf8',errors='replace')
    def obj(n):return json.loads(text(n))
    def rows(n):return list(csv.DictReader(text(n).splitlines()))
    meta=obj('main.csv.meta')
    frames=rows('main.csv')
    log=text('service.log')
    accepted=[r for r in rows('main.csv.side.csv') if r['result']=='accepted']
    recorded=obj('exit.json')
    pid=obj('pid.json')['pid']
    stamp=recorded['done']
    require(recorded['rc']==(0 if succeeds else 2),'exit')
    require(meta['seen']==meta['stored']==meta['completed_total']==len(frames)
            and not meta['truncated'] and not meta['write_error']
            and meta['clock']=='CLOCK_MONOTONIC' and meta['epochs']==1+int(succeeds),'metadata')
    require(len(frames)>=300 if succeeds else len(frames)==dq-1,'completion')
    for i,f in enumerate(frames):
        require(int(f['frame_seq'])==i and int(f['epoch'])==1+int(i>=dq-1),'frames')
        require(f['completed']==f['input_dmabuf']=='1' and
                0<int(f['dq_mono_ns'])<=int(f['encode_done_mono_ns'])<=int(f['input_return_mono_ns'])<=int(f['qbuf_done_mono_ns']),'ownership')
        if i>0 and f['epoch']==frames[i-1]['epoch']:
            require((int(f['driver_sequence'])-int(frames[i-1]['driver_sequence']))%4294967296==1,'sequence')
    require(set(f['epoch'] for f in accepted)==set(f['epoch'] for f in frames),'observed epochs')
    for a in accepted:
        f=frames[int(a['frame_seq'])]
        require(a['generation']==a['packet_generation']==a['epoch']==f['epoch']
                and a['driver_seq']==f['driver_sequence'] and a['stamp_ns']==f['driver_timestamp_ns']
                and a['policy']=='latest15' and int(a['dq_total'])==int(a['q_total']) and
                int(a['stamp_ns'])<=int(a['dq_ns'])<=int(a['scale_done_ns'])<=int(a['qbuf_ns'])<=int(a['ready_ns'])<=int(a['apply_ns']),'association')
    require('worker_fault=0' in log and 'recording=disabled' in log and
            'copy_bytes=0 returned=%d'%len(frames) in log and 'writer sealed=0 failed=0 refused=0' in log
            and 'gaps=0 missing=0' in log and not any(t in log for t in
            ['synchronous recovery','worker stop gen=', 'IDR unavailable','RKNN cleanup failed','side metrics errors=','blocked: selfpath']),'health')
    require(log.count('[fault-sim]')==1 and log.count('DQBUF: Input/output error')==1 and
            'capture fault dev=/dev/video5 epoch=1 next_seq=%d used=0 limit=2'%(dq-1) in log,'DQBUF')
    require(log.count('[format-fixture] enabled')==1 and
            '[format-fixture] enabled pid=%d failures=%d'%(pid,count) in log,'fixture')
    fields=[tuple(map(int,f)) for f in re.findall(r'\[format-fixture\] pid=(\d+) index=(\d+) echild=(\d+) inject=(\d+) ns=(\d+)',log)]
    require(len(fields)==3 and [f[1] for f in fields]==[1,2,3] and [f[3] for f in fields]==[0,1,count-1]
            and all(f[0]==pid for f in fields) and fields[2][2]==1,'no child before retry')
    require(log.count('S_FMT: Input/output error')==count,'S_FMT')
    attempts=[tuple(map(int,f)) for f in re.findall(r'capture recovery main_close_ns=(\d+) released_ns=(\d+) open_done_ns=(\d+) rc=(-?\d+)',log)]
    require(len(attempts)==2 and attempts[0][-1]<0 and
            (attempts[1][-1]==0 if succeeds else attempts[1][-1]<0),'attempts')
    def once(pat):
        hits=re.findall(pat,log)
        require(len(hits)==1,'single '+pat)
        return (int(hits[0]),)
    ack,=once(r'selfpath released gen=1 .*received_ns=(\d+)')
    reap,=once(r'capture recovery old_gen=1 reap_done_ns=(\d+) rc=0')
    require(ack<=attempts[0][0]<=attempts[0][1]<=fields[1][4]<=attempts[0][2]<=reap<=attempts[1][0]
            <=attempts[1][1]<=fields[2][4]<=attempts[1][2]<stamp,'timeline')
    old=re.findall(r'selfpath start gen=1 pid=(\d+)',log)
    require(len(old)==1 and len(re.findall(r'selfpath detector cleanup pid='+old[0]+r' begin_ns=\d+ end_ns=\d+ status=0',log))==1,'old cleanup')
    require(log.count('capture reopened epoch=')==int(succeeds) and log.count('selfpath start gen=2 ')==int(succeeds),'epoch renewal')
    if succeeds:
        require('capture reopened epoch=2 next_seq=119 used=2 ' in log and 'reopen_boundaries=1 incomplete=0' in log,'second succeeds')
    else:
        require('reopen_boundaries=1' not in log and 'selfpath start gen=2' not in log,'exhaustion')
    return dict(run=k,pid=pid,dqbuf_at=dq,format_failures=count,attempts=len(attempts),old_worker=int(old[0]),
                released_ns=ack,first_fmt_ns=fields[1][4],first_end_ns=attempts[0][2],reaped_ns=reap,second_fmt_ns=fields[2][4],
                no_children=fields[2][2],first_rc=attempts[0][3],second_rc=attempts[1][3],process_rc=recorded['rc'],
                completed=len(frames),accepted=len(accepted),epochs=meta['epochs'],returned=len(frames),reopened=succeeds)

if __name__=='__main__':
    import sys
    for root in sys.argv[1:]:
        result=series(Path(root))
        print(json.dumps(result,sort_keys=True))
