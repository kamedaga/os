"""ゲスト用の Linux ELF と、実際にリンクしている共有ライブラリを収録する。"""
from pathlib import Path
import shutil
import subprocess
import os


def install_program(tree, program, env=None):
    libraries = tree / "lib/x86_64-linux-gnu"
    shutil.copy(program, tree / "bin")
    listing = subprocess.check_output(["ldd", program], text=True, env=env)
    for line in listing.splitlines():
        fields = line.split()
        if len(fields) >= 3 and fields[1] == "=>":
            library = Path(fields[2])
            if not library.is_absolute():
                raise RuntimeError(f"Missing dependency for {program}: {fields[0]}")
            shutil.copy(library, libraries / fields[0])


def install(tree):
    libraries = tree / "lib/x86_64-linux-gnu"
    libraries.mkdir(parents=True, exist_ok=True)
    (tree / "lib64").mkdir(exist_ok=True)
    (tree / "etc").mkdir(exist_ok=True)
    shutil.copy("/lib64/ld-linux-x86-64.so.2", tree / "lib64")
    for name in ("curl", "wget", "ssh"):
        program = Path("/usr/bin") / name
        install_program(tree, program)

    (tree / "etc/hosts").write_text("127.0.0.1 localhost\n::1 localhost\n")
    (tree / "etc/services").write_text("ssh 22/tcp\nhttp 80/tcp\nhttps 443/tcp\n")
    certificates = Path("/etc/ssl/certs/ca-certificates.crt")
    (tree / "etc/ssl/certs").mkdir(parents=True, exist_ok=True)
    shutil.copy(certificates, tree / "etc/ssl/certs")

    if package := os.environ.get("KOBOX_WIFI_PACKAGE"):
        for tool in ("wpa_supplicant", "wpa_cli"):
            shutil.copy(Path(package) / "userspace" / tool, tree / "bin")

    for program, source in (("net-check", "network_check.c"), ("lan-check", "lan_check.c")):
        subprocess.run(["cc", "-fPIE", "-pie", "-Wall", "-Wextra", "-Werror",
                        "-o", tree / "bin" / program, Path(__file__).with_name(source)],
                       check=True)


def instrument(keys):
    # 試験するときだけ、一時コピーに鍵と認証ドメイン用の同一 ELF を追加する。
    return [
        f"write {keys}/client /home/guest/key",
        "set_inode_field /home/guest/key uid 1000",
        "set_inode_field /home/guest/key mode 0100600",
        f"write {keys}/known_hosts /etc/ssh_known_hosts",
        f"write {keys}/net-check /bin/net-denied",
        "set_inode_field /bin/net-denied mode 0100755",
        "ea_set /bin/net-denied security.selinux system_u:object_r:auth_exec_t",
    ]


def driver_files(root, package, sandbox):
    yield f"{root}/sandbox.elf={sandbox}"
    for item in (package / "core.so", package / "manifest.bin",
                 *sorted((package / "modules").glob("*.ko"))):
        yield f"{root}/{item.relative_to(package)}={item}"


def boot_files(build, adapter, tree, package):
    root = "/srv/kobox2/network"
    yield f"{root}/policy={tree}/etc/selinux/kobox/policy"
    yield from driver_files(root, Path(package).resolve(), build.out / "net-sandbox.elf")
    if wifi := os.environ.get("KOBOX_WIFI_PACKAGE"):
        sandbox = build.out / "wifi-sandbox.elf"
        subprocess.run(["bash", adapter / "build-sandbox.sh", sandbox, "--wifi"],
                       check=True, cwd=build.repo)
        root = "/srv/kobox2/wifi"
        artifacts = Path(wifi).resolve()
        yield f"{root}/firmware.bundle={artifacts}/firmware.bundle"
        yield from driver_files(root, artifacts / "linux-package", sandbox)


def install_wireless(tree, artifacts):
    package = artifacts / "wifi-test/usr"
    env = dict(os.environ, LD_LIBRARY_PATH=str(package / "lib/x86_64-linux-gnu"))
    install_program(tree, package / "sbin/hostapd", env)
    subprocess.run(["cc", "-fPIE", "-pie", "-Wall", "-Wextra", "-Werror",
                    "-o", tree / "bin/wifi-data", Path(__file__).with_name("wifi_data.c")],
                   check=True)
    (tree / "ap.conf").write_text("""interface=wlan1
driver=nl80211
ssid=pacha-hwsim
hw_mode=g
channel=1
wpa=2
wpa_key_mgmt=WPA-PSK
wpa_passphrase=virtual-test-key
rsn_pairwise=CCMP
""")
    (tree / "sta.conf").write_text("""ctrl_interface=/tmp/ctrl
network={
    ssid="pacha-hwsim"
    psk="virtual-test-key"
    scan_freq=2412
}
""")


def grant_wireless(disk, base):
    import struct

    # 試験イメージ内の対象 ELF にだけ付与する。シェルは非特権のまま。
    commands = []
    for tool in ("hostapd", "wpa_supplicant", "wifi-data"):
        mask = 1 << 13  # CAP_NET_RAW
        if tool != "wifi-data":
            mask |= 1 << 12  # CAP_NET_ADMIN
        caps = base / f"{tool}.cap"
        caps.write_bytes(struct.pack("<5I", 0x02000001, mask, 0, 0, 0))
        commands.append(f"ea_set -f {caps} /bin/{tool} security.capability")
    disk.edit_ext4(base / "fixture.img", commands)
