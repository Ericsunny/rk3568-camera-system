"""Acceptance from main, side, supervisor and recorder logs. Inputs are immutable."""
from assess import must,NS,MS,pct,jl,rows,files,analyze,load
import math,statistics as st,collections,re,bisect
def metrics(a):
    return dict(count=len(a),p50=pct(a,50),p95=pct(a,95),p99=pct(a),maximum=max(a))
def simple(data,meta,split=False):
    group=collections.defaultdict(list)
    k=2 if split else 1
    must(meta['clock']=='CLOCK_MONOTONIC' and meta['epochs']==k and meta['schema']==1 and
         meta['capacity']==4096 and meta['completed_total']==meta['seen']==meta['stored']==len(data)<=4096 and
         not meta['truncated'] and not meta['write_error'],'capture accounting')
    for i,m in enumerate(data):
        times=[m[t] for t in ['driver_timestamp_ns','dq_mono_ns','encode_done_mono_ns','input_return_mono_ns','qbuf_done_mono_ns']]
        must(m['completed']==m['input_dmabuf']==1 and times==sorted(times) and times[0]>0,'return order')
        must(m['frame_seq']==i and not (m['buffer_flags']&64),'frame sequence or flag')
        group[m['epoch']].append(m)
    must(list(group)==list(range(1,k+1)),'epoch set')
    res=[]
    for epoch,v in group.items():
        must(len(v)>60,'short epoch')
        stamps=[m['driver_timestamp_ns'] for m in v]
        seq=[m['driver_sequence'] for m in v]
        must(all(x<y for x,y in zip(stamps,stamps[1:])),'stamp order')
        must(all((y-x)%2**32==1 for x,y in zip(seq,seq[1:])),'gap in epoch')
        fps=(len(v)-1)*NS/(stamps[-1]-stamps[0])
        hold=metrics([(m['qbuf_done_mono_ns']-m['dq_mono_ns'])/MS for m in v])
        must(29.9<=fps<=30.1 and hold['p99']<33.33,'fps or hold '+str([fps,hold]))
        res.append(dict(epoch=epoch,frames=len(v),start=seq[0],end=seq[-1],first_ns=stamps[0],last_ns=stamps[-1],fps=fps,hold=hold))
    return res
def gap_review(k,folder,log):
    data=rows(folder/'main.csv')
    meta=load(folder/'main.csv.meta')
    epochs=simple(data,meta,k=='G02')
    must(len(data)>=500 and (k!='G02' or len(data)>=665),'GAP frames')
    evidence=re.findall(r'capture_gap evidence=(\S+)',log)
    must(evidence==(['rkisp-vir0']*len(epochs) if k!='G00' else []),'kmsg routing')
    raw=re.findall(r'capture_gap_summary gaps=\d+[^\n]*',log)
    must(raw,'no final gap ledger')
    t={key:int(value) for key,value in re.findall(r'(\w+)=(\d+)',raw[-1])}
    keys=['gaps','missing','isp_pressure_hint','link_error_hint','conflict','unknown','duplicate','backward','reopen_boundaries','incomplete']
    must(t=={x:int(x=='reopen_boundaries' and k=='G02') for x in keys},'GAP counters '+str(t))
    if k=='G02':
        must(log.count('[fault-sim]')==1 and 'DQBUF: Input/output error' in log and
             log.count('capture reopened epoch=2')==1 and 'used=1' in log and
             log.count('capture_gap reason=reopen epoch=2 prev_epoch=1')==1 and
             'missing=0 missing_known=0' in log,'single EIO recovery')
        must(epochs[0]['frames']<=119 and epochs[1]['frames']>=480,'simulated call index')
        first=epochs[1]['first_ns']
        last=epochs[0]['last_ns']
        must(first>last and 'from_ns=%d to_ns=%d'%(last,first) in log,'boundary timestamps')
    else:
        must('[fault-sim]' not in log and 'capture reopened' not in log,'unplanned reopen')
    return dict(id=k,frames=len(data),epochs=epochs,counts=t,evidence=evidence)
def rate(q,dur,half,long):
    samples=[r['view'] for r in q]
    f=[x['frame'] for x in samples]
    must(len(q)>30 and len({(s['owner'],s['recorder'],s['instance']) for s in samples})==1,'sample or instance')
    must(all(0<b['now_ns']-a['now_ns']<=2*NS for a,b in zip(samples,samples[1:])),'snapshot gap')
    ca=[p['complete_ns'] for p in f]
    ta=[p['valid_ns'] for p in f]
    start=bisect.bisect_left(ta,ta[1]+20*NS)
    end=bisect.bisect_left(ta,ta[start]+dur*NS)
    must(end<len(q),'insufficient valid time')
    def slope(i,j,key='accepted',clock=ta):
        return (f[j][key]-f[i][key])*NS/(clock[j]-clock[i])
    hz=slope(start,end)
    old=slope(start,end,clock=ca)
    fps=slope(start,end,'completed',ca)
    issues=[]
    if not 29.9<=fps<=30.1: issues.append('source')
    if any(p['health']!=1 or p['generation']!=1 or p['epoch']!=1 or p['stale'] or
           p['received']-p['accepted'] not in [0,1] or any(p['reject']) for p in f[start:end+1]):
        issues.append('result_health')
    if not (14.9<=hz<=15.1 if half else hz>=29.9): issues.append('rate')
    b=dict(view_start=start,view_end=end,ns0=ta[start],ns1=ta[end],stride=f[end]['accepted']-f[start]['accepted'],
           accepted_hz=hz,old_hz=old,fps=fps,samples=len(q),rate_issues=issues)
    if long:
        v=[slope(i,bisect.bisect_left(ta,ta[i]+10*NS)) for i in range(start,end) if ta[i]+10*NS<=ta[end]]
        front=slope(start,bisect.bisect_left(ta,ta[start]+60*NS))
        tail=slope(bisect.bisect_right(ta,ta[end]-60*NS)-1,end)
        b.update(worst10=min(v),windows=len(v),first60=front,last60=tail,decline=1-tail/front)
        if min(v)<29.7 or tail<front*.99: issues.append('sustain')
    return b
def observation(log,side,run):
    o=re.findall(r'observation accepted=(\d+) samples=(\d+) selected=(\d+) confirmations=(\d+) worker_fault=(\d+)',log)
    must(len(o)==1,'observation closure')
    acc,sampled,selected,confirmed,wfault=map(int,o[0])
    must(acc and not wfault and 0<=confirmed<=selected<=acc and
         'selfpath observe policy=%s output=%s mean=%s recording=disabled'%(run['policy'],run['output'],run['mean']) in log,'observation identity')
    chunks=re.findall(r'observation epoch=1 gen=1 accepted_delta=(\d+) valid_delta_ns=(\d+) accepted_hz=([\d.]+)',log)
    must(chunks and all(5*NS<=int(span)<6*NS and abs(int(n)*NS/int(span)-float(x))<=.00000051 for n,span,x in chunks),'clock output')
    tagged=run['mean']=='sampled'
    if side:
        valid=[s for s in side if s['result']=='accepted']
        must(len(valid)==acc,'valid count')
        must(sampled==sum(not tagged or s['serial']<=3 or s['serial']%15==0 for s in valid),'mean count')
        a=0
        recomputed=[]
        for i,s in enumerate(valid):
            elapsed=s['apply_ns']-valid[a]['apply_ns']
            if elapsed>=5*NS:
                recomputed.append((i-a,elapsed)); a=i
        must(recomputed==[(int(n),int(span)) for n,span,_ in chunks],'valid clock mismatch')
        anchor=valid[0]['driver_seq']%2
        streak=positive=projected=0
        prev=None
        for s in side:
            if s['restart'] or s['result']!='accepted': streak=0
            if s['result']!='accepted' or s['driver_seq']%2!=anchor: continue
            if prev is None or (s['driver_seq']-prev['driver_seq'])%2**32!=2 or not 0<s['stamp_ns']-prev['stamp_ns']<=100*MS:
                streak=0
            prev=s
            projected+=1
            streak=streak+1 if s['hit'] else 0
            if streak==3: positive+=1
        must(projected==selected and positive==confirmed,'shadow counts')
    return dict(total=acc,means=sampled,selected=selected,confirmations=confirmed,clock_windows=len(chunks),worker_fault=wfault)

def assess_run(folder,run):
    k=run['id']
    managed=run['kind'] not in ('baseline','reopen')
    observe=run['kind']=='observe'
    det=run['policy']!='-'
    high=run['profile']=='H'
    log=(folder/'service.log').read_text(errors='replace')
    q=jl(folder/'samples.jsonl')
    end=load(folder/'exit.json')
    must(end['rc']==0,'exit code')
    must('frame-metrics:' in log and not re.search(r'(metrics (write|rotation) failed|side metrics errors=|^ERROR: ld[.]so|selfpath exit gen=|unexpected camera)',log,re.M),'logs')
    if managed:
        must('[service] capture exit=0 ' in log and 'encoder_failures=0 return_failures=0' in log and re.search(r'peak=.*errors=0 .*failed=0',log),'exit or return')
    must('failed=0 refused=0' in log,'writer failure')
    traces=run['csv']=='1'
    if traces:
        meta=load(folder/'main.csv.meta')
        must(not meta['truncated'] and not meta['write_error'] and 0<meta['seen']==meta['completed_total']==meta['stored']<=4096,'main truncation')
    else:
        must(not list(folder.glob('main.csv*')),'unexpected traces')
    if k.startswith('G'):
        r=gap_review(k,folder,log)
    else:
        r=dict(id=k)
    r.update(issues=[],temp_max=max(max(s['temp']) for s in q),rss_peak=max(sum(z['rss'] for z in s['tasks']) for s in q),
             rss_start=sum(z['rss'] for z in q[0]['tasks']),rss_end=sum(z['rss'] for z in q[-1]['tasks']),
             free_min=min(s['free'] for s in q),mem_min=min(s['available'] for s in q))
    if managed:
        clients=[s['view']['frame']['clients'] for s in q]
        r.update(dual_samples=clients.count(2),delivered=q[-1]['view']['delivered'])
        if run['preview']=='1':
            checks=load(folder/'players.json')
            must(all(j['rc']==0 and j['count']==180 and j['regular'] for j in checks) and len(checks)==2 and clients.count(2)>=3,'dual playback')
        if k=='M01':
            r['epochs']=simple(rows(folder/'main.csv'),meta)
            must(r['delivered']==1 and 'writer sealed=1 failed=0' in log and 'delivered=1 ' in log,'manual delivery')
        if run['kind']=='normal':
            must(q[-1]['view']['frame']['gaps']==0,'public gaps')
    if not det: return r
    must(log.count('selfpath start gen=')==1 and 'selfpath retire gen=1' in log and 'reason=stop' in log and
         'selfpath worker scan=neon policy='+run['policy'] in log,'worker lifecycle')
    must('observation worker stop' not in log,'worker cleanup')
    if observe:
        must('writer sealed=0 failed=0' in log and 'event summary ended=0 ' in log and not r['delivered'],'observation triggered')
    else:
        must('selfpath observe' not in log and 'observation accepted=' not in log,'unexpected observer')
    if k!='W00':
        z=rate(q,int(run['score_s']),run['policy']=='latest15',k=='LF1')
        r['rates']=z
        r['issues']+=z['rate_issues']
    side=[]
    if traces:
        data=files(folder)
        side=data[1]
        stt,detail=analyze(data,run['policy'],detail=True)
        mv,sub,_,_,_,valid,_,gaps=detail
        r['frames']=stt
        r['issues']+=stt['fails']
        r['ages']=metrics([(s['apply_ns']-s['stamp_ns'])/MS for s in sub])
        r['main_holds']=metrics([(m['qbuf_done_mono_ns']-m['dq_mono_ns'])/MS for m in mv])
        r['inference_after_q']=metrics([(s['ready_ns']-s['qbuf_ns'])/MS for s in sub])
        r['gap_ms']=metrics([x/MS for x in gaps])
        r['side_total']=side[-1]['dq_total']
        r['skipped']=sum(s['skipped'] for s in side)
        if any(m['buffer_flags']&64 for m in data[0]): r['issues'].append('buffer_flag')
        if stt['rejected']: r['issues'].append('reject')
        if stt['max_gap']>100: r['issues'].append('interval')
        if stt['faults']: r['issues'].append('evidence')
    if observe:
        r['observation']=observation(log,side,run)
        if not side:
            o=r['observation']
            # A tail packet may be pending at stop. Count only accepted jobs.
            if not any(s['view']['frame']['received']!=s['view']['frame']['accepted'] for s in q):
                if o['means']!=o['total']//15+3: r['issues'].append('samples')
    return r
def gates(results):
    failures={}
    controls={}
    for key,r in results.items():
        issues=list(r['issues'])
        if key[:2] in ['SB','CB']:
            issues=[m for m in issues if m not in ('rate','gap','rolling','coverage','age_p99','age_drift','interval')]
        if issues: failures[key]=issues
    for arm in 'BF':
        ref=st.median(results['S'+arm+str(i)]['rates']['accepted_hz'] for i in range(1,5))
        for j in '12':
            k='C'+arm+j
            hz=results[k]['rates']['accepted_hz']
            controls[k]=hz-ref
            if abs(hz-ref)>.30 or (hz>=29.9)!=(ref>=29.9):
                failures.setdefault(k,[]).append('observation_shift')
    rel=[results['SF'+i]['frames']['main99']/results['SB'+i]['frames']['main99']-1 for i in '1234']
    if st.median(rel)>.10: failures['main']=['relative p99']
    return dict(passed=not failures,controls=controls,relative=rel,failures=failures)
