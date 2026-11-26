#!/usr/bin/env python3
"""Exercise the proc root directory description used by PipeWire checks."""
import errno
import os
import stat
import subprocess
import sys
import tempfile

flags = os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC
assert os.readlink('/proc/self/root') == '/'
root = os.open('/proc/self/root', flags)
try:
    assert stat.S_ISDIR(os.fstat(root).st_mode)
    with tempfile.NamedTemporaryFile(prefix='proc-root-') as output:
        output.write(b'root directory lookup')
        output.flush()
        fd = os.open(output.name.lstrip('/'), os.O_RDONLY, dir_fd=root)
        try:
            assert os.read(fd, 128) == b'root directory lookup'
        finally:
            os.close(fd)
finally:
    os.close(root)
child = subprocess.Popen([sys.executable, '-c', 'import time;time.sleep(10)'])
try:
    peer = os.open(f'/proc/{child.pid}/root', flags)
    assert stat.S_ISDIR(os.fstat(peer).st_mode)
    os.close(peer)
finally:
    child.terminate()
    child.wait()
for path, extra, expected in [('/proc/999999999/root', 0, errno.ENOENT),
                               ('/proc/self/root', os.O_NOFOLLOW, errno.ENOTDIR)]:
    try:
        os.open(path, flags | extra)
    except OSError as error:
        assert error.errno == expected, error
    else:
        raise AssertionError(path)
print('PROC_ROOT_PASS self, live peer, openat directory lookup, absent PID and NOFOLLOW')
