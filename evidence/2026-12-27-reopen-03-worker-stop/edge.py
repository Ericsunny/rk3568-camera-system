"""REOPEN-03. Validate timing trials separately from the 16 unmodified acceptance cases."""
import json,re,csv
from pathlib import Path
from assess import must

def unique(pattern,text):
    matches=re.findall(pattern,text,re.M)
    must(len(matches)==1,'missing or ambiguous '+pattern[:38])
    row=matches[0]
    return tuple(map(int, row if isinstance(row,tuple) else [row]))

def check_edge(folder):
    folder=Path(folder)
    k=folder.name
    must(k in ('M0','F0','M1','F1','M2','F2'),'timing case')
    t=(0,110,320)[int(k[1])]
    s=(folder/'service.log').read_text(encoding='utf8',errors='replace')
    ex=json.loads((folder/'exit.json').read_text())
    pid,at,sz=unique(r'ro3 worker pid=(\d+) gen=2 at=(\d+) bytes=(\d+)',s)
    gen,=unique(r'selfpath start gen=2 pid=(\d+) ns=',s)
    stop,=unique(r'selfpath retire gen=2 pid=%d reason=stop ns=(\d+)'%pid,s)
    closing,closed,status=unique(r'selfpath detector cleanup pid=%d begin_ns=(\d+) end_ns=(\d+) status=(\d+)'%pid,s)
    must(gen==pid and at==t and sz==144 and ex['at']<=stop<=closing<=closed<=ex['done'],'exit identity')
    must('RKNN cleanup failed' not in s and 'selfpath failure ' not in s and 'capture shutdown pid=' not in s
        and 'selfpath exit gen=' not in s and 'IDR unavailable' not in s and 'selfpath synchronous recovery' not in s
        and 'capture stable epoch=2 ' in s and 'capture recovery old_gen=1 ' in s and
        re.search(r'capture recovery old_gen=1 reap_done_ns=\d+ rc=0',s) and
        s.count('selfpath released gen=1 ')==1 and s.count('selfpath start gen=')==2,'worker integrity')
    edge=dict(worker=pid,serial=t,retire_ns=stop,end_ns=ex['done'],exit=ex['rc'],worker_fault=status)
    if t:
        seq,hold_ns=unique(r'ro3 hold pid=%d seq=(\d+) serial=%d ns=(\d+)'%(pid,t),s)
        when,mask,eof,sent,error=unique(r'ro3 send pid=%d seq=%d serial=%d ns=(\d+) hold=1 poll=(\d+) eof=(-?\d+) rc=(-?\d+) errno=(\d+)'%(pid,seq,t),s)
        must(hold_ns<=ex['at']<=stop<=when<=closing and mask>0 and eof==0,'send time and EOF')
        failed=k.startswith('M')
        must((sent,error)==((-1,32) if failed else (sz,0)), 'actual system send')
        edge.update(driver=seq,hold_ns=hold_ns,send_ns=when,poll=mask,eof=eof,sent=sent,error=error)
        with (folder/'main.csv.side.csv').open() as fp:
            adopted=[v for v in csv.DictReader(fp) if v['result']=='accepted' and v['generation']=='2']
        must(adopted and max(int(z['serial']) for z in adopted)<t,'late result applied')
        edge['last_adopted']=max(int(z['serial']) for z in adopted)
    else:
        must(not 'ro3 hold ' in s and not ' hold=1 ' in s,'unexpected hold')
        failed=False
        if ex['rc']==1 and k=='M0':
            when,=unique(r'ro3 send pid=%d seq=\d+ serial=\d+ ns=(\d+) hold=0 poll=0 eof=-9 rc=-1 errno=32'%pid,s)
            must(stop<=when<=closing,'unforced send timing')
            failed=True
    must(status==ex['rc']==int(failed) and
        s.count('observation worker stop gen=2 status=256')==int(failed) and
        s.count('observation worker stop ')==int(failed) and
        unique(r'observation accepted=\d+ .*worker_fault=(\d+)',s)==(int(failed),),'stop result')
    return edge
