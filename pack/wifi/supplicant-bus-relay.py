#!/usr/bin/env python3
"""Connect the hosted supplicant's byte streams to its filtered D-Bus socket."""
import contextlib
import os
import select
import socket
import stat
import subprocess
import sys
import time


def auth_line(read):
    data = bytearray()
    while len(data) < 8192:
        byte = read(1)
        if not byte:
            raise EOFError("D-Bus authentication stream closed")
        data.extend(byte)
        if data.endswith(b"\r\n"):
            return bytes(data)
    raise ValueError("Oversized D-Bus authentication line")


def write_all(fd, data):
    while data:
        try:
            count = os.write(fd, data)
        except BlockingIOError:
            select.select([], [fd], [])
            continue
        data = data[count:]


def read_auth(fd, size, deadline):
    # FileD must stay available while netd opens and services the other end.
    while time.monotonic() < deadline:
        try:
            data = os.read(fd, size)
            if data:
                return data
        except BlockingIOError:
            pass
        time.sleep(0.01)
    raise TimeoutError("Timed out waiting for supplicant authentication")


def authenticate(incoming, outgoing, bus, initial):
    deadline = time.monotonic() + 60
    if initial != b"\0":
        raise ValueError("Missing D-Bus credentials byte")
    bus.sendall(b"\0")
    while True:
        line = auth_line(lambda size: read_auth(incoming, size, deadline))
        # There is no descriptor namespace shared with the hosted driver.
        if line == b"NEGOTIATE_UNIX_FD\r\n":
            write_all(outgoing, b"ERROR Unix FD passing unavailable\r\n")
            continue
        bus.sendall(line)
        if line == b"BEGIN\r\n":
            return
        write_all(outgoing, auth_line(bus.recv))


def relay(incoming, outgoing, bus):
    """Bound pending data independently in each direction during backpressure."""
    os.set_blocking(incoming, False)
    os.set_blocking(outgoing, False)
    bus.setblocking(False)
    to_bus = bytearray()
    to_guest = bytearray()
    while True:
        readers = ([incoming] if not to_bus else []) + ([bus] if not to_guest else [])
        writers = ([bus] if to_bus else []) + ([outgoing] if to_guest else [])
        ready, writable, _ = select.select(readers, writers, [])
        if incoming in ready:
            data = os.read(incoming, 32768)
            if not data:
                return
            to_bus.extend(data)
        if bus in ready:
            data = bus.recv(32768)
            if not data:
                return
            to_guest.extend(data)
        if bus in writable:
            del to_bus[:bus.send(to_bus)]
        if outgoing in writable:
            del to_guest[:os.write(outgoing, to_guest)]


def forward(address, incoming, outgoing, initial, report=False):
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as connection:
        connection.connect(address)
        authenticate(incoming, outgoing, connection, initial)
        if report:
            print("Supplicant authenticated with the filtered system bus", file=sys.stderr, flush=True)
        relay(incoming, outgoing, connection)


def forward_guest(paths, resources, address):
    incoming = os.open(paths[0], os.O_RDONLY | os.O_NONBLOCK | os.O_NOFOLLOW)
    resources.callback(os.close, incoming)
    # netd opens to-guest for reading before forwarding this byte.
    # Waiting here keeps writer-open independent of startup timing.
    initial = read_auth(incoming, 1, time.monotonic() + 60)
    outgoing = os.open(paths[1], os.O_WRONLY | os.O_NONBLOCK | os.O_NOFOLLOW)
    resources.callback(os.close, outgoing)
    print("Supplicant transport opened", file=sys.stderr, flush=True)
    forward(address, incoming, outgoing, initial, report=True)


def serve_system():
    directory = "/run/pachaos/wifi"
    # netd creates and validates the private directory before enabling its pump.
    info = os.lstat(directory)
    if not stat.S_ISDIR(info.st_mode) or info.st_uid or stat.S_IMODE(info.st_mode) != 0o700:
        raise PermissionError(directory)
    paths = [os.path.join(directory, name) for name in ("from-guest", "to-guest")]
    for path in paths:
        try:
            os.mkfifo(path, 0o600)
        except FileExistsError:
            info = os.lstat(path)
            if not stat.S_ISFIFO(info.st_mode) or info.st_uid or stat.S_IMODE(info.st_mode) != 0o600:
                raise PermissionError(path)
    address = os.path.join(directory, "supplicant-bus.sock")
    ready, notify = os.pipe()
    with contextlib.ExitStack() as resources:
        resources.callback(os.close, ready)
        try:
            proxy = subprocess.Popen(["/usr/bin/xdg-dbus-proxy", "--fd=" + str(notify),
                "unix:path=/run/dbus/system_bus_socket", address, "--filter",
                "--own=fi.w1.wpa_supplicant1", "--talk=org.freedesktop.NetworkManager"],
                pass_fds=[notify])
        finally:
            os.close(notify)
        resources.callback(proxy.wait)
        try:
            if not os.read(ready, 1):
                raise RuntimeError("D-Bus proxy exited before listening")
            forward_guest(paths, resources, address)
        finally:
            if proxy.poll() is None:
                proxy.terminate()


if __name__ == "__main__":
    if len(sys.argv) == 1:
        serve_system()
    else:
        forward(sys.argv[1], 0, 1, read_auth(0, 1, time.monotonic() + 60))
