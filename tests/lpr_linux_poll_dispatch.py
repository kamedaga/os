#!/usr/bin/env python3
"""Linux/LPR poll dispatch across native pipes, Unix sockets and eventfd."""
import os
import select
import socket

read, write = os.pipe2(os.O_NONBLOCK | os.O_CLOEXEC)
a, b = socket.socketpair()
event = os.eventfd(0, os.EFD_NONBLOCK | os.EFD_CLOEXEC)
poll = select.poll()
for fd in (read, a.fileno(), event):
    poll.register(fd, select.POLLIN)
assert poll.poll(0) == []
os.write(write, b'p')
b.send(b's')
os.eventfd_write(event, 1)
ready = dict(poll.poll(0))
assert all(ready[fd] & select.POLLIN for fd in (read, a.fileno(), event))
assert os.read(read, 1) == b'p' and a.recv(1) == b's' and os.eventfd_read(event) == 1
assert poll.poll(0) == []
with select.epoll() as epoll:
    epoll.register(read, select.EPOLLIN)
    os.write(write, b'x')
    os.close(write)
    assert dict(poll.poll(0))[read] == (select.POLLIN | select.POLLHUP)
    assert dict(epoll.poll(0))[read] == (select.EPOLLIN | select.EPOLLHUP)
    assert os.read(read, 1) == b'x'
    assert dict(poll.poll(0))[read] == select.POLLHUP
    assert dict(epoll.poll(0))[read] == select.EPOLLHUP
os.close(read)
assert dict(poll.poll(0))[read] & select.POLLNVAL
poll.unregister(read)
a.close()
b.close()
os.close(event)
print('POLL_DISPATCH_LINUX_PASS pipe/socket/eventfd readiness, drain, HUP and invalid FD')
