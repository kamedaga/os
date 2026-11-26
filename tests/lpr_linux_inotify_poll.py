#!/usr/bin/env python3
"""Exercise timer-backed LPR inotify and already queued events through libc."""
import ctypes
import fcntl
import termios
import os
import select
import struct
import tempfile

libc = ctypes.CDLL(None, use_errno=True)
libc.inotify_init1.argtypes = [ctypes.c_int]
libc.inotify_add_watch.argtypes = [ctypes.c_int, ctypes.c_char_p, ctypes.c_uint32]
libc.inotify_rm_watch.argtypes = [ctypes.c_int, ctypes.c_int]
fd = libc.inotify_init1(os.O_NONBLOCK | os.O_CLOEXEC)
assert fd >= 0

def available():
    return struct.unpack('i', fcntl.ioctl(fd, termios.FIONREAD, struct.pack('i', 0)))[0]

try:
    with tempfile.TemporaryDirectory(prefix='inotify-poll-') as directory:
        path = os.path.join(directory, 'watched')
        open(path, 'wb').close()
        wd = libc.inotify_add_watch(fd, os.fsencode(path), 0x2 | 0x400)
        assert wd >= 0
        poll = select.poll()
        poll.register(fd, select.POLLIN)
        assert poll.poll(0) == [] and available() == 0
        with open(path, 'wb') as output:
            output.write(b'changed size')
        assert poll.poll(2000)
        size = available()
        assert size >= 16 and available() == size
        data = os.read(fd, size)
        assert len(data) == size and available() == 0
        watch, mask, _, _ = struct.unpack_from('iIII', data)
        assert watch == wd and mask & 0x2
        for _ in range(100):
            assert poll.poll(0) == []
        assert libc.inotify_rm_watch(fd, wd) == 0
        assert available() == 16
        assert poll.poll(0)  # IN_IGNORED was queued directly, without a timer tick.
        assert struct.unpack_from('iIII', os.read(fd, 4096))[1] & 0x8000
        wd = libc.inotify_add_watch(fd, os.fsencode(path), 0x400)
        assert wd >= 0
        os.unlink(path)
        assert poll.poll(2000)
        data = os.read(fd, 4096)
        seen = 0
        offset = 0
        while offset < len(data):
            watch, mask, _, length = struct.unpack_from('iIII', data, offset)
            assert watch == wd
            seen |= mask
            offset += 16 + length
        assert seen & 0x400 and seen & 0x8000
finally:
    os.close(fd)
print('INOTIFY_POLL_PASS FIONREAD/read, empty polls, queued ignored event, delete')
