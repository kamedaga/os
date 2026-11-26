"""Input-to-display wake integration probe for an active PachaOS Plasma session.

Run only while testing display power: this deliberately switches the screen off.
After DPMS_OFF_CONFIRMED, move the physical mouse or inject a QEMU input event.
The test requires both an evdev event and DRM ACTIVE before reporting success.
It always requests display-on during cleanup, including after timeout/failure.
PACHA_DPMS_TIMEOUT sets the input observation window (default 20 seconds).
Only event-type counts are logged; key codes and input contents are not logged.
"""
import ctypes as c,os,fcntl,struct,time,subprocess,glob,json,sys
u=c.c_uint32;q=c.c_uint64;P=c.POINTER
class Res(c.Structure):_fields_=[('nf',c.c_int),('fbs',P(u)),('nc',c.c_int),('crtcs',P(u)),('nn',c.c_int),('connectors',P(u)),('ne',c.c_int),('encoders',P(u))]
class Props(c.Structure):_fields_=[('count',u),('ids',P(u)),('values',P(q))]
class Prop(c.Structure):_fields_=[('id',u),('flags',u),('name',c.c_char*32)]
d=c.CDLL('libdrm.so.2',use_errno=True)
def fn(n,a,r):f=getattr(d,n);f.argtypes=a;f.restype=r;return f
getres=fn('drmModeGetResources',[c.c_int],P(Res));getprops=fn('drmModeObjectGetProperties',[c.c_int,u,u],P(Props));getprop=fn('drmModeGetProperty',[c.c_int,u],P(Prop))
for n in ['Resources','ObjectProperties','Property']:fn('drmModeFree'+n,[c.c_void_p],None)
fn('drmSetClientCap',[c.c_int,q,q],c.c_int)
fd=os.open('/dev/dri/card0',os.O_RDWR|os.O_CLOEXEC);d.drmSetClientCap(fd,2,1);d.drmSetClientCap(fd,3,1)
r=getres(fd);assert r
crtcs=[r.contents.crtcs[i] for i in range(r.contents.nc)];d.drmModeFreeResources(r)
def active():
 on=[]
 for crtc in crtcs:
  props=getprops(fd,crtc,0xcccccccc);assert props
  try:
   for i in range(props.contents.count):
    prop=getprop(fd,props.contents.ids[i]);assert prop
    try:
     if prop.contents.name==b'ACTIVE' and props.contents.values[i]:on.append(crtc)
    finally:d.drmModeFreeProperty(prop)
  finally:d.drmModeFreeObjectProperties(props)
 return on
for p in os.listdir('/proc'):
 if not p.isdecimal():continue
 try:
  if open('/proc/'+p+'/comm').read().strip()!='plasmashell':continue
  env=dict(x.split('=',1) for x in open('/proc/'+p+'/environ').read().split('\0') if '=' in x);break
 except FileNotFoundError:pass
else:raise RuntimeError('no Plasma shell')
inputs=[]
for path in sorted(glob.glob('/dev/input/event*')):
 f=None
 try:
  f=os.open(path,os.O_RDONLY|os.O_NONBLOCK|os.O_CLOEXEC)
  fcntl.ioctl(f,0x400445a0,struct.pack('i',1));inputs.append(f)
 except OSError as error:
  if f is not None:os.close(f)
  print('INPUT_SKIP',path,error.errno,flush=True)
assert inputs,'no evdev input access'
def drain():
 counts={}
 for f in inputs:
  while True:
   try:data=os.read(f,24*64)
   except BlockingIOError:break
   if not data:break
   for sec,usec,typ,code,value in struct.iter_unpack('qqHHi',data):
    if typ in (1,2,3):counts[typ]=counts.get(typ,0)+1
 return counts
def dpms(mode):subprocess.run(['kscreen-doctor','--dpms',mode],env=env,check=True,timeout=10,stdout=subprocess.DEVNULL)
try:
 dpms('on');assert active(),'display must start active';drain()
 print('DPMS_TEST_BEGIN',flush=True);dpms('off')
 until=time.monotonic()+15
 while active() and time.monotonic()<until:time.sleep(.1)
 assert not active(),'display did not turn off'
 drain();print('DPMS_OFF_CONFIRMED',flush=True)
 deadline=time.monotonic()+float(os.environ.get("PACHA_DPMS_TIMEOUT","20"));counts={};woke=False
 while time.monotonic()<deadline:
  for k,v in drain().items():counts[k]=counts.get(k,0)+v
  if active():woke=True;break
  time.sleep(.05)
 print('DPMS_RESULT',json.dumps({'woke':woke,'input_type_counts':counts,'active_crtcs':active()}),flush=True)
 if not woke:raise RuntimeError('display did not wake before deadline')
 if not counts:raise RuntimeError('display woke without an observed physical input event')
 print('DPMS_INPUT_WAKE_PASS',flush=True)
finally:
 dpms('on')
 for f in inputs:os.close(f)
 os.close(fd)
