#!/usr/bin/env python3
"""Integration probe: run on PachaOS through the Linux personality."""
import os,time,mmap,json,threading

if "PACHA_METRICS_EXEC_CPU" in os.environ:
 previous=float(os.environ["PACHA_METRICS_EXEC_CPU"])
 assert time.process_time()>=previous, (previous,time.process_time())
 print("EXEC_CPU_PASS",time.process_time(),flush=True)
 raise SystemExit(0)

def cpu():
 return [int(x) for x in open('/proc/stat').readline().split()[1:]]
def proc():
 s=open('/proc/self/stat').read(); a=s[s.rfind(')')+2:].split()
 return {'cpu_ticks':int(a[11])+int(a[12]),'threads':int(a[17]),'start':int(a[19]),'vsize':int(a[20]),'rss':int(a[21]),'statm':open('/proc/self/statm').read().strip()}
def sample(kind,duration):
 c=cpu();p=proc();t=time.monotonic();pt=time.process_time()
 if kind=='busy':
  while time.monotonic()-t<duration: pass
 else: time.sleep(duration)
 q=proc();d=cpu();dt=time.monotonic()-t;dp=time.process_time()-pt
 assert abs((q['cpu_ticks']-p['cpu_ticks'])/100-dp)<0.08, (p,q,dp)
 if kind=='sleep': assert dp<0.25, dp
 else: assert dp>0.1, dp
 print(json.dumps({'phase':kind,'wall':dt,'process_seconds':dp,'process_ticks_delta':q['cpu_ticks']-p['cpu_ticks'],'global_ticks_delta':[b-a for a,b in zip(c,d)],'process':q}),flush=True)
print('BEFORE',json.dumps(proc()),flush=True)
sample('sleep',2);sample('busy',2)
before=proc();m=mmap.mmap(-1,32*1024*1024)
for i in range(0,len(m),4096):m[i]=1
allocated=proc();m.close();after=proc()
print('MEMORY',json.dumps({'before':before,'allocated':allocated,'after':after}),flush=True)
assert allocated['rss']-before['rss']>=7000
assert allocated['vsize']-before['vsize']>=32*1024*1024
print('METRICS_MEMORY_PASS',flush=True)

thread_values=[]
ready=threading.Event()
def worker():
 start=time.thread_time(); ready.set()
 until=time.monotonic()+0.4
 while time.monotonic()<until: pass
 thread_values.append(time.thread_time()-start)
base=time.process_time();t=threading.Thread(target=worker);t.start();ready.wait()
assert proc()['threads']>=2
t.join();assert thread_values[0]>0.01
assert time.process_time()-base>=thread_values[0]-0.01
assert proc()['threads']==1
print('THREAD_CPU_PASS',thread_values,flush=True)
env=dict(os.environ,PACHA_METRICS_EXEC_CPU=str(time.process_time()))
os.execve('/usr/bin/python3',['python3',__file__],env)
