import bisect, csv, json, math, statistics as st, collections, re
from pathlib import Path
NS=10**9
MS=10**6
MASK=(1<<32)-1
def must(ok,why):
    if not ok: raise ValueError(why)
def load(p):
    return json.loads(Path(p).read_text(encoding='utf-8'))
def checkfreq(z,H):
    c,n,d=z['cpu'],z['npu'],z['dmc']
    must(z['gov']==['interactive','rknpu_ondemand','dmc_ondemand'],'governors')
    must(H is False,'no tuning')
    must(c[:2]==[408000,1992000] and n[:2]==[200000000,1000000000] and d[:2]==[324000000,1560000000],'D bounds')
