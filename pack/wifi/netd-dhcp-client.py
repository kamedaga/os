#!/usr/bin/python3
"""Report netd's IPv4 lease using NetworkManager's external dhclient hook."""
import argparse
import ipaddress
import os
from pathlib import Path
import subprocess
import time

STATUS = Path("/run/pachaos/wifi/status")
HOOK = "/usr/libexec/nm-dhcp-helper"


def lease():
    try:
        lines = STATUS.read_text().splitlines()
    except FileNotFoundError:
        return None
    values = {}
    for line in lines:
        key, separator, value = line.partition("=")
        if separator:
            values.setdefault(key, value)
    if values.get("status") != "0" or "dhcp_expires_ms" not in values:
        return None
    expiry = int(values["dhcp_expires_ms"])
    remaining = (expiry - time.monotonic_ns() // 1_000_000) // 1000
    if remaining <= 0:
        return None
    options = {}
    for key, option in (("ip_address", "ip_address"), ("dhcp_mask", "subnet_mask"),
                        ("dhcp_router", "routers"), ("dhcp_dns", "domain_name_servers"),
                        ("dhcp_server", "dhcp_server_identifier")):
        address = ipaddress.IPv4Address(values[key])
        if int(address):
            options["new_" + option] = str(address)
    return expiry, options, remaining


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False, add_help=False)
    parser.add_argument("-d", action="store_true", required=True)
    parser.add_argument("-q", action="store_true", required=True)
    parser.add_argument("-B", action="store_true")
    parser.add_argument("-r", dest="release", action="store_true")
    parser.add_argument("-sf", choices=[HOOK], required=True)
    parser.add_argument("-pf", choices=["/run/NetworkManager/dhclient-net0.pid"])
    parser.add_argument("-lf", required=True)
    parser.add_argument("-cf")
    parser.add_argument("-e", action="append", default=[])
    parser.add_argument("interface", choices=["net0"])
    args = parser.parse_args()
    if args.release:
        return
    if args.pf:
        fd = os.open(args.pf, os.O_WRONLY | os.O_CREAT | os.O_TRUNC | os.O_NOFOLLOW, 0o600)
        with os.fdopen(fd, "w") as pid_file:
            pid_file.write(f"{os.getpid()}\n")
    manager = os.getppid()
    previous = None
    while manager != 1 and os.getppid() == manager:
        current = lease()
        identity = current[:2] if current else None
        if identity != previous:
            env = {"PATH": "/usr/bin:/bin", "interface": args.interface, "pid": str(os.getpid())}
            if current:
                env.update(current[1], new_dhcp_lease_time=str(current[2]),
                           reason="RENEW" if previous else "BOUND")
            else:
                env["reason"] = "EXPIRE"
            subprocess.run([HOOK], env=env, check=True)
            previous = identity
        time.sleep(1)


if __name__ == "__main__":
    main()
