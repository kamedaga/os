"""仮想無線機 2 台で WPA2 接続後、実際に STA から AP へデータを送る。"""
from pathlib import Path
import subprocess
import sys

from terminal_test import check


def wireless(expect, send, log):
    expect(b"SELinux: network policy loaded, enforcing=1")
    expect(b"~ $ ")

    def shell(command):
        start = len(log)
        send(command.encode() + b"\n")
        expect(b"~ $ ")
        return bytes(log[start:])

    shell("hostapd -d /ap.conf >/tmp/ap.log 2>&1 & ap=$!; sleep 1")
    for _ in range(5):
        if b"AP-ENABLED" in shell("sleep 1; busybox grep 'AP-.NABLED' /tmp/ap.log"):
            break
    else:
        raise RuntimeError("Virtual AP did not start")

    shell("wpa_supplicant -i wlan0 -Dnl80211 -c /sta.conf >/tmp/sta.log 2>&1 & sleep 1")
    for _ in range(10):
        state = shell("sleep 1; wpa_cli -p /tmp/ctrl -i wlan0 status")
        if b"wpa_state=COMPLETED" in state and b"key_mgmt=WPA2-PSK" in state:
            break
    else:
        shell("cat /tmp/sta.log /tmp/ap.log")
        raise RuntimeError("WPA2 association failed")

    if b"Wi-Fi data passed" not in shell("wifi-data"):
        raise RuntimeError("Wi-Fi station to AP transfer failed")
    shell("wpa_cli -p /tmp/ctrl -i wlan0 terminate; kill $ap; wait; true")
    send(b"exit\n")
    expect(b"NATIVE_NET_DEVICE_LIFECYCLE=PASS")
    expect(b"NATIVE_NET_MODULE_LIFECYCLE=PASS")


if __name__ == "__main__":
    command = [sys.executable, "-Bu", Path(__file__).with_name("console.py"),
               "--hwsim", "--reuse"]
    with subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as proc:
        try:
            check(proc, wireless)
        finally:
            if proc.poll() is None:
                proc.send_signal(2)
    print("Wi-Fi WPA2 association and data passed")
