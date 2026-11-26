#!/usr/bin/env python3
"""Run on LPR with the TERMD Linux VT worker, before starting a compositor."""
import ctypes
import errno
import fcntl
import os
import select
import stat
import struct
import subprocess
import sys
import time

path = '/sys/class/tty/tty0/active'
if len(sys.argv) > 1:
    fd = int(sys.argv[1])
    assert os.read(fd, 32) == b'y2\n'
    print('VT_ACTIVE_EXEC_PASS', flush=True)
    sys.exit(0)

# No Linux CAP_SYS_ADMIN is advertised: ordinary mount attempts must fail
# for lack of authority, allowing existing container-aware userland fallback.
libc = ctypes.CDLL(None, use_errno=True)
assert libc.mount(b'tmpfs', b'/run/vt-denied', b'tmpfs', 6, None) == -1
assert ctypes.get_errno() == errno.EPERM
assert os.access('/dev/tty0', os.F_OK)
assert stat.S_ISCHR(os.stat('/dev/tty0').st_mode)
assert os.access(path, os.R_OK)
fd = os.open(path, os.O_RDONLY | os.O_CLOEXEC)
assert stat.S_ISREG(os.fstat(fd).st_mode)
assert not os.isatty(fd)
try:
    os.open(path, os.O_WRONLY)
    raise AssertionError('writable active attribute')
except OSError as e:
    assert e.errno in (errno.EACCES, errno.EROFS)

tty = os.open('/dev/tty0', os.O_RDWR | os.O_NOCTTY)
state = bytearray(6)
fcntl.ioctl(tty, 0x5603, state, True)
original = struct.unpack('HHH', state)[0]
other = 2 if original != 2 else 1
allocated = os.open('/dev/tty%d' % other, os.O_RDWR | os.O_NOCTTY)
poller = select.poll()
poller.register(fd, select.POLLPRI)
epoll = select.epoll()
epoll.register(fd, 0)  # elogind watches unconditional EPOLLERR from kernfs

def active():
    os.lseek(fd, 0, os.SEEK_SET)
    return os.read(fd, 32)

def switch(vt):
    fcntl.ioctl(tty, 0x5606, vt)
    deadline = time.monotonic() + 3
    while True:
        fcntl.ioctl(tty, 0x5603, state, True)
        if struct.unpack('HHH', state)[0] == vt:
            break
        assert time.monotonic() < deadline, 'VT switch timed out'
        time.sleep(0.01)

try:
    assert active() == ('tty%d\n' % original).encode()
    assert not poller.poll(0), 'idle sysfs attribute is spuriously ready'
    assert not epoll.poll(0)
    switch(other)
    assert poller.poll(2000), 'missing POLLPRI/ERR wakeup'
    assert epoll.poll(2), 'missing epoll ERR wakeup'
    assert active() == ('tty%d\n' % other).encode()
    assert not poller.poll(0)
    assert not epoll.poll(0)
    switch(original)
    switch(other)
    assert poller.poll(2000), 'lost round-trip VT change'
    assert active() == ('tty%d\n' % other).encode()
    os.lseek(fd, 0, os.SEEK_SET)
    duplicate = os.dup(fd)
    assert os.read(fd, 2) == b'tt'
    assert os.read(duplicate, 32) == ('y%d\n' % other).encode()
    os.close(duplicate)
    # A fork and then exec must retain the same upstream kernfs open file.
    switch(2)
    assert active() == b'tty2\n'
    os.lseek(fd, 2, os.SEEK_SET)
    subprocess.run([sys.executable, __file__, str(fd)], pass_fds=(fd,), check=True)
    assert os.read(fd, 32) == b''
    print('VT_ACTIVE_PASS access stat read seek dup fork exec poll epoll switch roundtrip', flush=True)
finally:
    switch(original)
    epoll.close()
    os.close(allocated)
    os.close(tty)
    os.close(fd)
