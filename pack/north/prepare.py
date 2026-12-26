"""North Linux 上流のビルダーで、配布版 Paint を使ってインストール用 root を作る。"""
import argparse
import email.parser
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import zipfile


def paint_package(source, archive, stage):
    """配布物の control とバイナリをそのまま使い、上流と同じ位置に配置する。"""
    package = stage / "package"
    files = {
        "control": "DEBIAN/control",
        "north-paint-pro": "usr/bin/north-paint-pro",
        "north-paint.png": "usr/share/icons/hicolor/512x512/apps/north-paint-pro.png",
    }
    for doc in ("Guide.md", "Linux.md", "copyright"):
        files[doc] = f"usr/share/doc/north-paint-pro/{doc}"
    with zipfile.ZipFile(archive) as z:
        controls = [name for name in z.namelist() if name.endswith("/control")]
        if len(controls) != 1:
            raise ValueError("Expected the North Paint Pro Linux ZIP")
        prefix = controls[0][:-len("control")]
        metadata = email.parser.BytesParser().parsebytes(z.read(controls[0]))
        if metadata["Package"] != "north-paint-pro" or metadata["Architecture"] != "amd64":
            raise ValueError("Expected north-paint-pro for amd64")
        # アーカイブ内のパスやシンボリックリンクを展開先として信用しない。
        for name, path in files.items():
            dest = package / path
            dest.parent.mkdir(parents=True, exist_ok=True)
            with z.open(prefix + name) as src, dest.open("xb") as out:
                shutil.copyfileobj(src, out)
            dest.chmod(0o755 if name == "north-paint-pro" else 0o644)
    for name, path in (("north-paint-pro.desktop", "applications/north-paint-pro.desktop"),
                       ("npp.xml", "mime/packages/north-paint-pro.xml")):
        dest = package / "usr/share" / path
        dest.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(source / "paint" / name, dest)
    deb = stage / "paint.deb"
    subprocess.run(["dpkg-deb", "--root-owner-group", "--build", package, deb], check=True)
    return deb


def prepare(source, archive, work):
    if work == Path("/") or not work.is_absolute() or work.is_symlink():
        raise ValueError("Expected a dedicated NORTH_WORK directory")
    env = dict(os.environ, NORTH_WORK=str(work))
    if not (work / ".packages-ready").is_file():
        subprocess.run(["bash", "build/prepare.sh"], cwd=source, env=env, check=True)
    tree = work / "root"
    if tree.resolve(strict=True) != tree or not (work / ".north-base-26.04.1").is_file():
        raise ValueError("Not a North Linux build directory")
    with tempfile.TemporaryDirectory(dir=work) as tmp:
        stage = Path(tmp)
        deb = paint_package(source, archive, stage)
        # 上流 install.sh の入力名だけが固定。dpkg に入る版は ZIP の control が決める。
        (stage / "north-paint-pro_0.3.0-2_amd64.deb").symlink_to(deb.name)
        subprocess.run(["bash", "build/install.sh"], cwd=source,
                       env=dict(env, NORTH_DIST=tmp), check=True)
    # 上流 iso.sh がインストール用の層を固める直前の処理。Live 用の層は重ねない。
    subprocess.run(["python3", "build/desktop.py", tree, "--installed"], cwd=source, check=True)
    for command in (["update-desktop-database"], ["gtk-update-icon-cache", "-qtf", "/usr/share/icons/hicolor"],
                    ["apt-get", "check"], ["apt-get", "clean"]):
        subprocess.run(["chroot", tree, *command], check=True)
    audit = subprocess.check_output(["chroot", tree, "dpkg", "--audit"], text=True)
    if audit.strip():
        raise RuntimeError(audit)
    # 上流のパッケージ一覧と照合し、依存関係だけが満たされた不完全なツリーを弾く。
    packages = subprocess.check_output(
        ["chroot", tree, "dpkg-query", "-W", "-f=${Package} ${Status}\\n"], text=True)
    installed = {line.split()[0] for line in packages.splitlines() if line.endswith(" install ok installed")}
    required = set((source / "build/packages.txt").read_text().split()) | {"north-paint-pro"}
    if missing := required - installed:
        raise RuntimeError("Missing North Linux packages: " + ", ".join(sorted(missing)))
    print(f"North Linux: {len(installed)} packages installed, including all {len(required)} requested packages")
    print(tree)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path, help="north-linux のチェックアウト")
    parser.add_argument("paint", type=Path, help="BOOTH の North Paint Pro Linux ZIP")
    parser.add_argument("work", type=Path, help="上流ビルダーの NORTH_WORK")
    args = parser.parse_args()
    prepare(args.source.resolve(strict=True), args.paint.resolve(strict=True), args.work.absolute())
