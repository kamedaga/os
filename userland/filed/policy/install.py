"""rootfs の構築時に kobox2 が最初に読むバイナリポリシーを置く。"""
import argparse
from pathlib import Path
import subprocess


# ラベルはホストのファイルに設定せず、イメージを書き出す側に渡す。
LABELS = {
    "/etc": "etc_t",
    "/etc/selinux": "policy_t",
    "/etc/selinux/kobox": "policy_t",
    "/etc/selinux/kobox/policy": "policy_t",
    "/etc/selinux/kobox/enforce": "policy_t",
}


def label_commands():
    for path, kind in LABELS.items():
        yield f"ea_set {path} security.selinux system_u:object_r:{kind}"


def install(root, *, permissive=False, rules=()):
    root.mkdir(parents=True, exist_ok=True)
    directory = root
    for name in ("etc", "selinux", "kobox"):
        directory /= name
        if directory.is_symlink():
            raise ValueError(f"Refusing symlink in policy directory: {directory}")
        directory.mkdir(exist_ok=True)
    script = Path(__file__).with_name("build.sh")
    policy = subprocess.check_output(["bash", script, *rules])
    for name, data in (("policy", policy), ("enforce", b"0\n" if permissive else b"1\n")):
        path = directory / name
        path.unlink(missing_ok=True)
        path.write_bytes(data)
        path.chmod(0o644)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("root", type=Path)
    parser.add_argument("--permissive", action="store_true")
    parser.add_argument("--rules", action="append", default=[], type=Path)
    args = parser.parse_args()
    install(args.root, permissive=args.permissive, rules=args.rules)
    print(*label_commands(), sep="\n")
