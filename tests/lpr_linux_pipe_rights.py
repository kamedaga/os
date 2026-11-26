#!/usr/bin/env python3
"""SCM_RIGHTS pipe lifetime, direction, forwarding and CLOEXEC regression."""
import array
import fcntl
import os
import socket


def transfer(channel, peer, fd):
    channel.sendmsg([b'p'], [(socket.SOL_SOCKET, socket.SCM_RIGHTS, array.array('i', [fd]))],
                    socket.MSG_CMSG_CLOEXEC | socket.MSG_DONTWAIT)
    data, control, flags, _ = peer.recvmsg(1, socket.CMSG_SPACE(4), socket.MSG_CMSG_CLOEXEC)
    assert data == b'p' and not (flags & socket.MSG_CTRUNC)
    assert len(control) == 1 and control[0][:2] == (socket.SOL_SOCKET, socket.SCM_RIGHTS)
    received = array.array('i')
    received.frombytes(control[0][2])
    assert len(received) == 1
    assert fcntl.fcntl(received[0], fcntl.F_GETFD) & fcntl.FD_CLOEXEC
    return received[0]


a, b = socket.socketpair()
for flags in (0, os.O_NONBLOCK):
    read, write = os.pipe2(flags | os.O_CLOEXEC)
    transferred_read = transfer(a, b, read)
    forwarded_read = transfer(b, a, transferred_read)
    transferred_write = transfer(a, b, write)
    os.close(read)
    os.close(transferred_read)
    os.close(write)
    assert fcntl.fcntl(forwarded_read, fcntl.F_GETFL) & os.O_ACCMODE == os.O_RDONLY
    assert fcntl.fcntl(transferred_write, fcntl.F_GETFL) & os.O_ACCMODE == os.O_WRONLY
    assert bool(fcntl.fcntl(forwarded_read, fcntl.F_GETFL) & os.O_NONBLOCK) == bool(flags)
    assert os.write(transferred_write, b'pipe survives sender close') == 26
    assert os.read(forwarded_read, 64) == b'pipe survives sender close'
    os.close(transferred_write)
    assert os.read(forwarded_read, 1) == b''
    os.close(forwarded_read)
a.close()
b.close()
print('SCM_RIGHTS pipe forwarding, access, CLOEXEC, nonblocking and EOF: PASS')
