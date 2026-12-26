"""開発用 rootfs に Alpine の署名付きバイナリと C の開発環境を入れる。"""
import shutil
import subprocess


CLI_PACKAGES = (
    "python3", "py3-numpy", "git", "sqlite", "nodejs", "ruby", "perl",
    "less", "jq", "ripgrep", "zstd", "xz", "ffmpeg", "make", "gcc", "musl-dev",
)


def install(tree, alpine, *, cli=False):
    # 所有者の変更はユーザー名前空間内だけで行う。ホストでは導入時スクリプトを実行しない。
    tree.mkdir(parents=True, exist_ok=True)
    repositories = alpine / "etc/apk/repositories"
    subprocess.run([
        "unshare", "--user", "--map-root-user",
        alpine / "lib/ld-musl-x86_64.so.1",
        "--library-path", f"{alpine}/lib:{alpine}/usr/lib",
        alpine / "sbin/apk",
        "--root", tree,
        "--keys-dir", alpine / "etc/apk/keys",
        "--repositories-file", repositories,
        "add", "--initdb", "--no-scripts", "--no-progress",
        "alpine-keys", "apk-tools", *(CLI_PACKAGES if cli else ("clang", "musl-dev")),
    ], check=True)
    shutil.copyfile(repositories, tree / "etc/apk/repositories")
    for name in ("usr/sbin", "var/lock", "var/cache/apk"):
        (tree / name).mkdir(parents=True, exist_ok=True)
    if cli:
        # --no-scripts で省いた BusyBox のリンクのうち開発用シェルで使うもの。
        for applet in ("awk", "basename", "chmod", "cp", "cut", "date", "diff", "dirname",
                       "du", "find", "head", "ln", "mkdir", "mv", "rm", "rmdir", "sed",
                       "sort", "tail", "tar", "tee", "touch", "tr", "uniq", "xargs"):
            link = tree / "bin" / applet
            if not link.exists() and not link.is_symlink():
                link.symlink_to("busybox")
