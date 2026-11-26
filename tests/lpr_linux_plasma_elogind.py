#!/usr/bin/env python3
"""Root-only full-session probe. Run with busybox openvt -c1 -f -s -- python3 ...

This exercises session/device ownership, not PAM or authentication. FileD's
published sysfs graph is a projection, so use sd-device's existing explicit
verification setting rather than misreporting the backing filesystem magic.
udevadm test evaluates stock rules and writes the initial device database;
this does not test a kernel uevent/hotplug bridge or execute RUN actions.
"""
import os
from pathlib import Path
import signal
import stat
import subprocess
import time
from gi.repository import Gio, GLib

assert os.getuid() == 0, 'requires the root development profile'
terminal = os.fstat(0)
assert stat.S_ISCHR(terminal.st_mode) and os.major(terminal.st_rdev) == 4
vt = os.minor(terminal.st_rdev)
assert 1 <= vt <= 63, 'must be launched on a real VT'
logs = Path('/run/plasma-elogind-test')
logs.mkdir(mode=0o700, exist_ok=True)
bus = Gio.bus_get_sync(Gio.BusType.SYSTEM, None)

def owns_login1():
    return bus.call_sync('org.freedesktop.DBus', '/org/freedesktop/DBus',
        'org.freedesktop.DBus', 'NameHasOwner',
        GLib.Variant('(s)', ('org.freedesktop.login1',)), None,
        Gio.DBusCallFlags.NONE, 2000, None).unpack()[0]

assert not owns_login1(), 'stop the previous diagnostic elogind first'
# Only initial seat ownership is needed. Input event entries already have
# INPUTD's real ID_INPUT properties; seat tags belong to their input parents.
paths = sorted(Path('/sys/class/drm').glob('card[0-9]*'))
paths += sorted(Path('/sys/class/input').glob('input[0-9]*'))
assert paths, 'no published devices'
for path in paths:
    with (logs / ('udev-' + path.name + '.log')).open('wb') as output:
        subprocess.run(['/sbin/udevadm', 'test', '--resolve-names=never',
            '--action=add', str(path)], stdout=output,
            stderr=subprocess.STDOUT, timeout=20, check=True)
print('UDEV_INITIAL_SEATS_OK', [p.name for p in paths], flush=True)
env = dict(os.environ, SYSTEMD_DEVICE_VERIFY_SYSFS='0',
    ELOGIND_LOG_LEVEL='debug', ELOGIND_LOG_TARGET='console',
    SYSTEMD_LOG_LEVEL='debug', SYSTEMD_LOG_TARGET='console')
with (logs / 'elogind.log').open('wb') as output:
    daemon = subprocess.Popen(['/usr/libexec/elogind/elogind'], env=env,
        stdout=output, stderr=subprocess.STDOUT)
    keepalive = None
    child = None
    session_id = None
    fds = None
    try:
        deadline = time.monotonic() + 10
        while not owns_login1():
            assert daemon.poll() is None, 'elogind exited during startup'
            assert time.monotonic() < deadline, 'elogind bus startup timed out'
            time.sleep(0.05)
        args = (os.getuid(), os.getpid(), 'pacha-elogind-probe', 'wayland',
            'user', 'KDE', 'seat0', vt, 'tty%d' % vt, '', False, '', '', [])
        result, fds = bus.call_with_unix_fd_list_sync('org.freedesktop.login1',
            '/org/freedesktop/login1', 'org.freedesktop.login1.Manager',
            'CreateSession', GLib.Variant('(uusssssussbssa(sv))', args), None,
            Gio.DBusCallFlags.NONE, 15000, None, None)
        values = result.unpack()
        session_id = values[0]
        keepalive = fds.get(values[3])
        print('CREATE_SESSION_OK', values, flush=True)
        session_env = dict(os.environ, XDG_SESSION_ID=values[0],
            XDG_RUNTIME_DIR=values[2], XDG_SEAT=values[5],
            XDG_VTNR=str(values[6]), HOME='/root', USER='root', LOGNAME='root')
        child = subprocess.Popen(['/sbin/pacha-plasma-session'], env=session_env)
        print('PLASMA_SESSION_PID', child.pid, flush=True)
        status = child.wait()
        print('PLASMA_SESSION_EXIT', status, flush=True)
        assert status == 0, 'Plasma session failed'
    finally:
        try:
            if child is not None and child.poll() is None:
                child.terminate()
                child.wait(timeout=15)
            if keepalive is not None:
                os.close(keepalive)
            # UnixFDList retains the original FIFO as well as get()'s duplicate.
            fds = None
            if session_id is not None:
                try:
                    bus.call_sync('org.freedesktop.login1', '/org/freedesktop/login1',
                        'org.freedesktop.login1.Manager', 'ReleaseSession',
                        GLib.Variant('(s)', (session_id,)), None,
                        Gio.DBusCallFlags.NONE, 2000, None)
                except GLib.Error:
                    sessions = bus.call_sync('org.freedesktop.login1',
                        '/org/freedesktop/login1', 'org.freedesktop.login1.Manager',
                        'ListSessions', None, None, Gio.DBusCallFlags.NONE, 2000, None).unpack()[0]
                    if any(entry[0] == session_id for entry in sessions):
                        raise
                deadline = time.monotonic() + 5
                while True:
                    sessions = bus.call_sync('org.freedesktop.login1',
                        '/org/freedesktop/login1', 'org.freedesktop.login1.Manager',
                        'ListSessions', None, None, Gio.DBusCallFlags.NONE, 2000, None).unpack()[0]
                    if all(entry[0] != session_id for entry in sessions):
                        break
                    assert time.monotonic() < deadline, 'session remained after FIFO close/release'
                    time.sleep(0.05)
                print('SESSION_RELEASED', session_id, flush=True)
        finally:
            if daemon.poll() is None:
                daemon.send_signal(signal.SIGTERM)
            daemon.wait(timeout=10)
