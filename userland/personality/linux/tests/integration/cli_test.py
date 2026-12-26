"""console.py --cli --build-only で作った rootfs で CLI の実作業を試す。"""
from login_test import enter_desktop, leave_desktop, run


def workloads(expect, send, log):
    enter_desktop(expect, send)

    def check(line, output=None):
        start = len(log)
        send(line.encode() + b"; echo cli-status=$?\n")
        expect(b"\ncli-status=")
        expect(b"~ $ ")
        transcript = log[start:].replace(b"\r", b"").splitlines()
        if b"cli-status=0" not in transcript or (output and output.encode() not in transcript):
            raise RuntimeError(f"CLI check failed for {line}")
        print("PASS", line, flush=True)

    start = len(log)
    check("/bin/seccomp-test run")
    if not any(warning in log[start:] for warning in
               (b"without PKU isolation", b"uses PKU and syscall interception")):
        raise RuntimeError("Missing seccomp isolation warning")
    check("/bin/fsgsbase")
    check("/bin/signal_wait", "signal waits passed")
    # 終端 NUL を含めて 32 バイトまでが接続時に収まる。両経路で内容と位置を確認する。
    for length in (31, 32):
        path = "/home/guest/".ljust(length, "a")
        check(f"""python3 -c 'import os; p="{path}"; data=bytes(range(256))*257; """
              """open(p,"wb").write(data); f=os.open(p,os.O_RDONLY); """
              """assert os.pread(f,65536,1)==data[1:65537]; """
              """assert os.read(f,65536)==data[:65536]; """
              """assert os.read(f,65536)==data[65536:] and not os.read(f,1); """
              """os.close(f); os.unlink(p)'""")
    check("! cat /etc/shadow >/dev/null 2>&1 && ! cat /missing-cli-file >/dev/null 2>&1")
    check("python3 -c 'import os; assert all(0 <= v < 3600 for v in os.times()); "
          """assert 0 < os.sysconf("SC_AVPHYS_PAGES") <= os.sysconf("SC_PHYS_PAGES") <= 524288'""")
    check("""python3 -c 'import concurrent.futures as f; print(sum(f.ThreadPoolExecutor(4).map(lambda i:i*i,range(128))))'""",
          "690880")
    check("""python3 -c 'import numpy as n; a=n.ones((256,256)); print((a@a).sum())'""", "16777216.0")
    check("""python3 -c 'import asyncio,subprocess; asyncio.run(asyncio.sleep(.01)); subprocess.check_call(["/bin/true"])'""")
    check("python3 -c 'import multiprocessing as m; p=m.Pool(2); print(p.map(abs,[-3,-4])); p.close(); p.join()'", "[3, 4]")
    check("sqlite3 test.db 'create table t(x); with recursive n(i) as (values(1) union all "
          "select i+1 from n where i<10000) insert into t select i from n; select sum(x) from t;'",
          "50005000")
    check("sqlite3 test.db 'pragma integrity_check;'", "ok")
    check("sqlite3 test.db 'pragma journal_mode=wal; begin; insert into t values(0); commit;'", "wal")
    check("sqlite3 test.db 'select count(*) from t;'", "10001")
    check("git init -q repo && echo hello >repo/a && git -C repo add a")
    check("git -C repo -c user.name=test -c user.email=test@example.org commit -qm hello")
    check("git -C repo gc --quiet && git -C repo fsck --no-progress && git --no-pager -C repo show HEAD:a", "hello")
    check("""node -e 'const {Worker}=require("worker_threads"); new Worker("console.log(42)",{eval:true})'""", "42")
    check(r"""perl -MJSON::PP -e 'print length(encode_json([1..10000])),qq(\n)'""", "48895")
    check("ruby -rjson -e 'puts JSON.generate((1..10000).to_a).size'", "48895")
    check("echo '[1,2,3]' | jq -M add", "6")
    check("rg --color never --no-heading --no-line-number -j 2 -x hello repo/a", "hello")
    check("zstd -q /bin/sh -o sh.zst && zstd -qt sh.zst")
    check("xz -c /bin/sh >sh.xz && xz -t sh.xz")
    check("ffmpeg -hide_banner -loglevel error -f lavfi -i testsrc=size=128x96:rate=10 "
          "-frames:v 10 -c:v mpeg4 -y test.mp4")
    check("ffprobe -v error -show_entries stream=nb_frames test.mp4", "nb_frames=10")
    check("ffmpeg -loglevel error -f lavfi -i testsrc2=size=320x240:rate=25 "
          "-frames:v 50 -c:v libx264 -threads 2 -y video.mp4")
    check("ffprobe -v error -show_entries stream=nb_frames video.mp4", "nb_frames=50")
    check("ffmpeg -loglevel error -f lavfi -i sine=frequency=440:duration=1 -c:a flac out.flac")
    check("ffprobe -v error -show_entries stream=sample_rate out.flac", "sample_rate=44100")
    check("cp /locks.c . && make CC=gcc locks && ./locks", "record locks passed")
    leave_desktop(expect, send)


if __name__ == "__main__":
    run(workloads, "--cli")
