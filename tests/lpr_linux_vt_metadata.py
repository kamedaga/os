#!/usr/bin/env python3
"""LPR integration: real VT inode lifetime and metadata authorization."""
import array
import errno
import os
import socket
import stat
import subprocess
import sys

if len(sys.argv)>1:
    fd=int(sys.argv[1])
    os.fchown(fd,124,456)
    assert os.fstat(fd).st_uid==124
    print('VT_METADATA_EXEC_PASS',flush=True)
    sys.exit(0)

path='/dev/tty8'
held='/dev/vt-metadata-held'
fd=os.open(path,os.O_RDWR|os.O_NOCTTY|os.O_CLOEXEC)
original=os.fstat(fd)
assert stat.S_ISCHR(original.st_mode)
assert (original.st_ino,original.st_dev)==(os.stat(path).st_ino,os.stat(path).st_dev)
a=b=None
received=None
renamed=False
try:
    os.fchown(fd,123,456)
    assert (os.stat(path).st_uid,os.stat(path).st_gid)==(123,456)
    duplicate=os.dup(fd)
    os.fchmod(duplicate,0o620)
    assert stat.S_IMODE(os.stat(path).st_mode)==0o620
    os.close(duplicate)
    subprocess.run([sys.executable,__file__,str(fd)],pass_fds=(fd,),check=True)
    assert os.fstat(fd).st_uid==124
    child=os.fork()
    if child==0:
        try:
            try:
                os.setgroups([])
                os.setgid(65534)
                os.setuid(65534)
            except PermissionError:
                os._exit(77) # This launch may not delegate identity changes.
            try:
                os.fchown(fd,0,-1)
                os._exit(2)
            except OSError as e:
                os._exit(0 if e.errno==errno.EPERM else 3)
        except BaseException:
            os._exit(4)
    _,status=os.waitpid(child,0)
    code=os.waitstatus_to_exitcode(status)
    assert code in (0,77),('unprivileged fchown was not denied',code)
    print('VT_METADATA_AUTH_PASS' if code==0 else
          'VT_METADATA_AUTH_SKIP identity changes not delegated',flush=True)
    os.rename(path,held)
    renamed=True
    os.mknod(path,stat.S_IFCHR|0o600,os.makedev(4,8))
    replacement=os.stat(path)
    assert replacement.st_ino!=original.st_ino
    os.fchown(fd,125,456)
    assert os.stat(held).st_uid==125 and os.stat(path).st_uid==0
    a,b=socket.socketpair(socket.AF_UNIX,socket.SOCK_STREAM)
    a.sendmsg([b'x'],[(socket.SOL_SOCKET,socket.SCM_RIGHTS,array.array('i',[fd]))])
    data,ancillary,_,_=b.recvmsg(1,socket.CMSG_SPACE(array.array('i').itemsize))
    assert data==b'x' and len(ancillary)==1
    transferred=array.array('i'); transferred.frombytes(ancillary[0][2])
    received=transferred[0]
    os.close(fd);fd=None
    os.unlink(held);renamed=False
    os.chmod("/proc/self/fd/%d" % received,0o640)
    assert stat.S_IMODE(os.fstat(received).st_mode)==0o640
    os.fchown(received,126,456)
    assert os.fstat(received).st_uid==126 and os.fstat(received).st_nlink==0
    assert os.stat(path).st_uid==0
    subprocess.run([sys.executable,__file__,str(received)],pass_fds=(received,),check=True)
    assert os.fstat(received).st_uid==124
    print('VT_METADATA_PASS fstat fchown fchmod dup fork exec rename replacement SCM_RIGHTS unlink lifetime',flush=True)
finally:
    if fd is not None: os.close(fd)
    if received is not None: os.close(received)
    if a is not None: a.close()
    if b is not None: b.close()
    if renamed:
        os.unlink(path)
        os.rename(held,path)
    os.chown(path,original.st_uid,original.st_gid)
    os.chmod(path,stat.S_IMODE(original.st_mode))
