#!/usr/bin/env python3
"""通常の初期サービスが別Taskで起動し、IPCに応答するまで確認する。"""
import json
import shutil
import subprocess
import time

import run


def boot(image, cpus, action=None):
    name = f"native-{cpus}-{action or 'boot'}"
    log = run.out / (name + ".log")
    log.write_bytes(b"")
    variables = run.out / (name + ".fd")
    shutil.copyfile(run.ovmf / "OVMF_VARS_4M.fd", variables)
    args = [run.qemu, "-machine", "q35,accel=tcg", "-cpu", "max", "-smp", str(cpus), "-m", "256M",
            "-drive", f"if=pflash,format=raw,readonly=on,file={run.ovmf}/OVMF_CODE_4M.fd",
            "-drive", f"if=pflash,format=raw,file={variables}",
            "-drive", f"if=virtio,format=raw,snapshot=on,file={image}",
            "-display", "none", "-monitor", "none", "-serial", f"file:{log}", "-nic", "none", "-no-reboot"]
    if action:
        args += ["-qmp", "stdio"]
    with subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True) as proc:
        try:
            if action:
                # -no-rebootでは再起動要求でもQEMUが終了する。終了コードだけで区別しない。
                output, _ = proc.communicate('{"execute":"qmp_capabilities"}\n', timeout=20)
                events = [json.loads(line) for line in output.splitlines()]
                reasons = [e["data"]["reason"] for e in events if e.get("event") == "SHUTDOWN"]
                expected = "guest-shutdown" if action == "off" else "guest-reset"
                if expected not in reasons or "Runtime ready" not in log.read_text(errors="replace"):
                    raise RuntimeError(f"Expected {expected}, got {reasons}, see {log}")
                print(name, "passed")
                return
            end = time.monotonic() + 20
            while time.monotonic() < end:
                text = log.read_text(errors="replace")
                if any(item in text for item in ("PANIC", "User fault", "failed", "exited result")):
                    break
                if "seed0boot supervising logd" in text:
                    run.inspect_log(text, native=True)
                    for marker in ("seed0boot online", "logd online", "seed0boot services ready"):
                        if marker not in text:
                            raise RuntimeError(f"Missing {marker}")
                    print(name, "passed")
                    return
                if proc.poll() is not None:
                    break
                time.sleep(0.05)
            raise RuntimeError(f"Boot failed, see {log}")
        finally:
            if proc.poll() is None:
                proc.terminate()


if __name__ == "__main__":
    image, _ = run.build(False, smoke=False)
    for cpus in (1, 2, 4):
        boot(image, cpus)
    for action in ("off", "reboot"):
        image, _ = run.build(False, action=action)
        boot(image, 2, action)
