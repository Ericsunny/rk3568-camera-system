"""S12 uses S8 r01 clocks and business scoring. Integer MONOTONIC nanoseconds. Code shared by board gate and host replay."""
import bisect, csv, json, math, statistics as st, collections, re
from pathlib import Path
NS=10**9
MS=10**6
MASK=(1<<32)-1
def must(ok,why):
    if not ok: raise ValueError(why)
def load(p):
    return json.loads(Path(p).read_text(encoding='utf-8'))
def jl(p):
    return [json.loads(l) for l in Path(p).read_text(encoding='utf-8').splitlines()]
def pct(v,q=99):
    return sorted(v)[math.ceil(q*len(v)/100)-1] if v else None
def longest(bits):
    cur=top=0
    for yes in bits:
        cur=cur+1 if yes else 0
        top=max(cur,top)
    return top
def rows(path):
    with path.open(encoding='utf-8',newline='') as f:
        return [{k:v if k in ('result','score','policy') else int(v) for k,v in row.items()} for row in csv.DictReader(f)]
def files(folder):
    d=Path(folder)
    main=rows(d/'main.csv')
    meta=load(d/'main.csv.meta')
    must(meta['clock']=='CLOCK_MONOTONIC' and meta['schema']==1 and meta['capacity']==4096 and
         meta['seen']==meta['stored']==len(main)<=4096 and not meta['truncated'] and not meta['write_error'],'main truncated')
    side=[]
    names=list(d.glob('main.csv.side*.csv'))
    must(1<=len(names)<=3,'side files')
    for i in range(len(names)):
        part=rows(d/('main.csv.side'+('.%d'%i if i else '')+'.csv'))
        must(len(part)==4096 or (0<len(part)<4096 and i==len(names)-1),'side truncation')
        side.extend(part)
    return main,side,meta
def key(s):
    return (s['epoch'],s['driver_seq'],s['stamp_ns'])
def analyze(data,policy,warm=20,dur=90,history=False,detail=False):
    main,side,meta=data
    t=main[0]['driver_timestamp_ns']+warm*NS
    end=t+dur*NS
    T=lambda m:m['driver_timestamp_ns']
    ok=lambda n:t<=n<end
    A=policy=='latest15'
    phase=side[0]['driver_seq']&1
    faults={}
    def test(check,kind,n):
        if not check: faults.setdefault(kind,n)
    src={}
    last=None
    for m in main:
        s=T(m)
        z=m['driver_sequence']
        test(m['completed']==m['input_dmabuf']==1 and 0<s<=m['dq_mono_ns']<=m['encode_done_mono_ns']<=m['input_return_mono_ns']<=m['qbuf_done_mono_ns'],'main_return',z)
        test(m['epoch']==1 and m['frame_seq']==len(src),'main_epoch',z)
        if last:
            test(z==(last['driver_sequence']+1)&MASK and s>T(last),'main_gap',z)
        src[(m['epoch'],z,s)]=m['frame_seq']
        last=m
    test(meta['epochs']==1 and meta['completed_total']==len(main)==len(src),'meta_complete',0)
    test(T(last)>=end+(0 if history else 4900*MS),'main_tail',T(last))
    test(side[0]['apply_ns']<=t-(0 if history else 10*NS) and side[-1]['apply_ns']>=end+(0 if history else 4*NS),'side_range',side[0]['apply_ns'])
    mv=[m for m in main if ok(T(m))]
    N=len(mv)
    delivery=[]
    chosen={}
    skip=set()
    rejected={}
    prev=None
    for s in side:
        z=s['driver_seq']
        test(s['policy']==policy,'policy',z)
        test(s['generation']==s['packet_generation']==1,'generation',z)
        test(0<s['stamp_ns']<=s['dq_ns']<=s['scale_done_ns']<=s['qbuf_ns']<=s['ready_ns']<=s['apply_ns'],'side_time',z)
        test(not s['send_lost'],'send_lost',z)
        test(not s['driver_breaks'],'driver_breaks',z)
        test(s['q_total']==s['dq_total'],'side_return',z)
        test(not A or (z&1)==phase,'phase',z)
        inc=1+s['skipped']
        if prev:
            seqok=((z-prev['driver_seq'])&MASK)==inc and 0<inc<=len(main)
            intact=s['serial']==prev['serial']+1 and s['driver_breaks']==prev['driver_breaks'] and s['send_lost']==prev['send_lost']
            test(intact,'serial',z)
            test(seqok and s['dq_total']==prev['dq_total']+inc,'stride',z)
            test(s['apply_ns']>prev['apply_ns'] and s['stamp_ns']>prev['stamp_ns'] and s['cpu_ns']>=prev['cpu_ns'],'order',z)
            if seqok and intact and s['dq_total']==prev['dq_total']+inc:
                skip.update((z-i)&MASK for i in range(1,inc))
        else:
            test(s['serial']==1,'serial',z)
        prev=s
        if s['result']!='accepted':
            rejected[z]=s['result']
            continue
        k=key(s)
        valid=(s['generation']==s['packet_generation']==1 and k in src and src[k]==s['frame_seq'] and
               0<=s['apply_ns']-s['stamp_ns']<=200*MS and z not in chosen and
               (not delivery or (0<((z-delivery[-1]['driver_seq'])&MASK)<1<<31 and s['apply_ns']>delivery[-1]['apply_ns'])))
        test(valid,'bad_accept',z)
        if valid:
            delivery.append(s)
            chosen[z]=s
    marks=[]
    why=collections.Counter()
    for m in mv:
        z=m['driver_sequence']
        tag='accepted' if z in chosen else 'skip' if z in skip else rejected.get(z,'unresolved')
        test(not (z in skip and (z in chosen or z in rejected)),'overlap',z)
        marks.append((z,tag))
        why[tag]+=1
    test(not why['unresolved'],'unresolved',next((z for z,v in marks if v=='unresolved'),None))
    sub=[s for s in delivery if ok(s['apply_ns'])]
    srcres=[s for s in delivery if ok(s['stamp_ns'])]
    allterm=[s for s in side if ok(s['apply_ns'])]
    M,V=len(sub),len(srcres)
    ts=[s['apply_ns'] for s in delivery]
    l,r=bisect.bisect_left(ts,t),bisect.bisect_left(ts,end)
    test(0<l and r<len(ts),'boundary',l)
    gaps=[ts[i]-ts[i-1] for i in range(max(l,1),min(r+1,len(ts)))]
    counts=[bisect.bisect_left(ts,t+(j+10)*NS)-bisect.bisect_left(ts,t+j*NS) for j in range(dur-9)]
    incoming=[s['driver_seq'] for s in sub if s['stamp_ns']<t]
    outgoing=[s['driver_seq'] for s in srcres if s['apply_ns']>=end]
    test(M==V+len(incoming)-len(outgoing),'boundary_balance',0)
    ages=lambda arr:[(s['apply_ns']-s['stamp_ns'])/MS for s in arr]
    period=(T(mv[-1])-T(mv[0]))/(N-1)
    fps=NS/period
    ptime=[(m['qbuf_done_mono_ns']-m['dq_mono_ns'])/MS for m in mv]
    p99=pct(ages(sub))
    p99main=pct(ptime)
    first=[s for s in sub if s['apply_ns']<t+min(30,dur)*NS]
    final=[s for s in sub if s['apply_ns']>=end-min(30,dur)*NS]
    shift=pct(ages(final),50)-pct(ages(first),50)
    target=[(z,v) for z,v in marks if not A or z&1==phase]
    PV=sum(v=='accepted' for z,v in target)
    gap=max(gaps)/MS
    reasons=[]
    if faults: reasons.append('invalid_or_fault')
    if not 29.9<=fps<=30.1: reasons.append('source_fps')
    if p99main>=33.33: reasons.append('main_p99')
    if p99>100: reasons.append('age_p99')
    if A:
        if not 14.9<=M/dur<=15.1: reasons.append('cadence')
        if PV/len(target)<.999: reasons.append('phase_coverage')
    else:
        if min(V,M)/dur<29.9: reasons.append('rate')
        if V/N<.999: reasons.append('coverage')
        if min(counts)<298: reasons.append('rolling')
        if gap>100: reasons.append('gap')
        if shift>period/MS: reasons.append('age_drift')
        if rejected: reasons.append('reject')
    cpu=(sub[-1]['cpu_ns']-sub[0]['cpu_ns'])*1000/(sub[-1]['ready_ns']-sub[0]['ready_ns'])
    d=dict(t0=t,t1=end,N=N,V=V,M=M,source_fps=fps,delivered_hz=M/dur,source_hz=V/dur,coverage=V/N,phase=phase if A else None,
           target=len(target),target_v=PV,plan=PV/len(target),in_seq=incoming,out_seq=outgoing,min10=min(counts),fixed10=counts[::10],
           rolling=counts,age99=p99,age_shift=shift,max_gap=gap,main99=p99main,main_max=max(ptime),worker_cpu=cpu,
           max_miss=longest(v!='accepted' for z,v in marks),lost_first=next((z for z,v in target if v!='accepted'),None),ledger=dict(why),
           fails=reasons,faults=faults,rows=len(main),terminal=len(side),accepted=len(delivery),rejected=len(rejected),rx=len(allterm),
           first30=len(first),last30=len(final),startup_ns=side[0]['apply_ns']-T(main[0]),span_s=(T(main[-1])-T(main[0]))/NS)
    if detail: return d,(mv,sub,allterm,srcres,marks,delivery,ages(allterm),gaps)
    return d

def checkfreq(z,H):
    c,n,d=z['cpu'],z['npu'],z['dmc']
    must(z['gov']==['interactive','rknpu_ondemand','dmc_ondemand'],'governors')
    if H:
        must(c==[1800000]*8+[1800000000] and n==[1000000000]*6 and d==[1560000000]*5,'H frequencies')
    else:
        must(c[:2]==[408000,1992000] and n[:2]==[200000000,1000000000] and d[:2]==[324000000,1560000000],'D bounds')
def snapshots(q,dur,kind):
    must(len(q)>20,'snapshot count')
    def f(k,a): return q[k]['view']['frame'][a]
    times=[f(i,'complete_ns') for i in range(len(q))]
    v=[s['view'] for s in q]
    must(len({(s['owner'],s['recorder'],s['instance']) for s in v})==1,'replaced')
    must(all(0<b['now_ns']-a['now_ns']<=2*NS for a,b in zip(v,v[1:])),'snapshot gap')
    first=next(i for i in range(1,len(q)) if f(i,'completed')>f(i-1,'completed'))
    start=bisect.bisect_left(times,times[first]+20*NS)
    stop=bisect.bisect_left(times,times[start]+dur*NS)
    must(stop<len(q),'short counter run')
    def rate(i,j,k='accepted'):
        return (f(j,k)-f(i,k))*NS/(times[j]-times[i])
    hz=rate(start,stop)
    fps=rate(start,stop,'completed')
    part=v[start:stop+1]
    issues=[]
    if not 29.9<=fps<=30.1: issues.append('source')
    if any(x['frame']['health']!=1 or x['frame']['gaps'] or x['frame']['failed'] or x['frame']['return_failures'] or
           x['frame']['encoder_failures'] or x['frame']['recovery_count'] or x['frame']['stale'] or x['frame']['generation']!=1 or
           x['frame']['epoch']!=1 or x['frame']['received']!=x['frame']['accepted'] or x['errors'] for x in part):
        issues.append('health')
    if any(x['frame']['clients'] or x['frame']['event'] or x['frame']['opened'] or x['frame']['positive']>=3 and x['frame']['admitted'] for x in v):
        issues.append('disturbance')
    d=dict(view_start=start,view_end=stop,samples=len(q),light_t0=times[start],light_t1=times[stop],
           light_hz=hz,light_fps=fps,light_s=(times[stop]-times[start])/NS,light_m=f(stop,'accepted')-f(start,'accepted'),
           light_n=f(stop,'completed')-f(start,'completed'),light_issues=issues,max_sample_gap=max((b['now_ns']-a['now_ns'])/NS for a,b in zip(v,v[1:])))
    if kind=='LF1':
        worst=min(rate(i,bisect.bisect_left(times,times[i]+10*NS)) for i in range(start,stop) if times[i]+10*NS<=times[stop])
        front=rate(start,bisect.bisect_left(times,times[start]+60*NS))
        tail=rate(bisect.bisect_right(times,times[stop]-60*NS)-1,stop)
        d.update(hold_min=worst,front=front,tail=tail)
        if worst<29.7 or tail<front*.99: issues.append('sustain')
    return d

def decisions(r):
    reasons={}
    pairs=[('SB%d'%j,'SF%d'%j) for j in range(1,5)]
    control={}
    for p in 'BF':
        scored=['S'+p+str(j) for j in range(1,5)]
        ref=st.median(r[k]['light_hz'] for k in scored)
        for k in scored + [m+p+str(j) for m in 'DC' for j in (1,2)]:
            v=r[k]
            issues=list(v['evidence'])+list(v['light_issues'])
            if k[0]!='C':
                issues+=[x for x in v['fails'] if p=='F' or x not in ('rate','rolling','coverage','gap','age_p99','age_drift')]
            else:
                if p=='F' and v['light_hz']<29.9: issues.append('rate')
            if k[0]!='S':
                control[k]=v['light_hz']-ref
                if abs(control[k])>.30 or (v['light_hz']>=29.9)!=(ref>=29.9):
                    issues.append('observation_shift')
            reasons[k]=issues
    delta=[r[b]['main99']/r[a]['main99']-1 for a,b in pairs]
    if st.median(delta)>.10: reasons['main']=['relative']
    return dict(passed=not any(reasons.values()),pairs=delta,controls=control,why=reasons)
