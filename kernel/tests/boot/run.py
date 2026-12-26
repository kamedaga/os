#!/usr/bin/env python3
"""UEFIから起動し、転送中のIOMMUと停止後のCPU・ページ表をQEMU側から読む。"""
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import time

import devices as pci
from qmp import command, physical

kernel = Path(__file__).resolve().parents[2]
out = Path(os.environ.get("CAPOS_TEST_OUT", kernel.parent / ".artifacts/phase9")).resolve()
out.mkdir(parents=True, exist_ok=True)
ovmf = Path(os.environ.get("OVMF_DIR", "/usr/share/OVMF"))
qemu = os.environ.get("CAPOS_QEMU", "/usr/bin/qemu-system-x86_64")
banner = "[00000.000] \x1b[1;32mWelcome to the PachaOS Microkernel!\x1b[0m"
timestamp = r"\[([0-9]{5,})\.([0-9]{3})\] "


def inspect_log(log, native=False):
    # Limineの制御列とユーザーの書込みはカーネルの書式検査から分離する。
    if log.count("Welcome to the PachaOS Microkernel!") != 1 or "\n" + banner + "\n" not in log:
        raise RuntimeError("Missing or duplicate kernel banner")
    lines = log.split(banner + "\n", 1)[1]
    if native:
        lines, separator, _ = lines.partition("bootstrap online\n")
        if not separator or not lines.endswith("] Starting the initial task\n"):
            raise RuntimeError("Missing kernel to user handoff")
        if "CR3=" in lines or "boot arena" in lines:
            raise RuntimeError("Test diagnostics on a normal boot")
    previous = 0
    calibrated = started = False
    for line in lines.splitlines():
        if not line or line == "Runtime ready":
            continue
        m = re.fullmatch(timestamp + r"([^\x1b]+)", line)
        if not m or "Log line too long" in line:
            raise RuntimeError(f"Invalid kernel log line: {line!r}")
        ms = int(m[1]) * 1000 + int(m[2])
        calibrated |= m[3].startswith("Clock: ")
        # 起動中の書き手はBSPだけ。実行開始後はCPU間の順序を時刻で決めない。
        if (not calibrated and ms) or (not started and ms < previous):
            raise RuntimeError(f"Invalid boot timestamp: {line!r}")
        if m[3] == "IOAPIC: PIT interrupt delivered" and not ms:
            raise RuntimeError("The clock did not advance during the PIT probe")
        started |= m[3] == "Starting the initial task"
        previous = ms


def limine():
    if "LIMINE_EFI" in os.environ:
        return Path(os.environ["LIMINE_EFI"])
    tool = shutil.which("limine")
    if tool:
        path = Path(tool).resolve().parents[1] / "share/limine/BOOTX64.EFI"
        if path.exists():
            return path
    candidates = list(Path("/nix/store").glob("*-limine-*/share/limine/BOOTX64.EFI"))
    if not candidates:
        raise SystemExit("Set LIMINE_EFI to the Limine BOOTX64.EFI path")
    return max(candidates, key=lambda p: tuple(map(int, re.findall(r"\d+", p.parents[2].name.split("-limine-")[-1]))))


def build(probe, smoke=True, action=None, rounds=0, initial_elf=None, supervisor=False, profile=None, module=None, storage=False):
    args = ["zig", "build", "kernel", "--cache-dir", out / "cache", "--prefix", out / "out"]
    if probe:
        args.append("-Dboot-test=true")
    elif smoke:
        args.append("-Dsmoke=true")
        if rounds:
            args.append(f"-Dstress-rounds={rounds}")
        if action:
            args.append("-Dpower-test=" + action)
    if profile is not None:
        args.append(f"-Droot-profile={profile.resolve()}")
    if storage:
        args.append("-Dinitial-storage=true")
    if supervisor:
        args.append("-Dinitial-supervisor=true")
    if initial_elf is not None:
        args.append(f"-Dinitial-elf={initial_elf.resolve()}")
    subprocess.run(args, cwd=kernel, check=True)
    elf = out / "out/bin" / ("probe.elf" if probe else "kernel.elf")
    image = out / ("probe.img" if probe else "esp.img")
    if initial_elf is not None:
        image = out / (initial_elf.stem + ".img")
    if profile is not None:
        image = out / (profile.stem + ".img")
    config = out / "limine.conf"
    files = [(limine(), "EFI/BOOT/BOOTX64.EFI"), (config, config.name), (elf, "KERNEL.ELF")]
    module_line = ""
    if module is not None:
        module_line = "    module_path: boot():/BOOT.BIN\n"
        files.append((module, "BOOT.BIN"))
    config.write_text("timeout: 0\nserial: yes\ngraphics: no\n/PachaOS\n"
                      "    protocol: limine\n    path: boot():/KERNEL.ELF\n" + module_line)
    # 既存のシステムディスクに触れず、試験専用のFATだけを作成する。
    with image.open("wb") as f:
        f.truncate((16 << 20) + (module.stat().st_size if module else 0) + 511 & ~511)
    subprocess.run(["mformat", "-i", image, "::"], check=True)
    subprocess.run(["mmd", "-i", image, "::/EFI", "::/EFI/BOOT"], check=True)
    for source, dest in files:
        subprocess.run(["mcopy", "-i", image, source, "::/" + dest], check=True)
    symbols = subprocess.check_output(["nm", elf], text=True)
    return image, {name: int(addr, 16) for addr, name in re.findall(r"^([0-9a-f]+) . (\w+)$", symbols, re.M)}


def inspect_cpus(proc, tag, symbols, log, cpus, devices):
    def monitor(line, cpu=0):
        return command(proc, "human-monitor-command", **{"command-line": line, "cpu-index": cpu})

    root = int(re.search(r"Kernel CR3=(0x[0-9a-f]+)", log)[1], 16)
    tables = set()
    for cpu in range(cpus):
        # 最後のシリアル出力の直後には、まだHLTに到達していないことがある。
        deadline = time.monotonic() + 1
        while True:
            regs = monitor("info registers", cpu)
            if "HLT=1" in regs or time.monotonic() >= deadline:
                break
            time.sleep(0.01)
        (out / f"{tag}-cpu{cpu}.regs").write_text(regs)
        if f"CPU#{cpu}" not in regs.splitlines():
            raise RuntimeError("Unexpected QMP CPU index")
        for name, mask, value in [("CR3", (1 << 64) - 1, root), ("CR0", 1 << 16, 1 << 16),
                                  ("CR4", 0x21080, 0), ("EFER", 0x801, 0x800 if tag.startswith("probe") else 0x801)]:
            actual = int(re.search(name + r"=([0-9a-fA-F]+)", regs)[1], 16)
            if actual & mask != value:
                raise RuntimeError("Unexpected register " + name)
        for table, limit in [("GDT", "00000037"), ("IDT", "00000fff")]:
            if not re.search(table + r"=\s+ffffffff[0-9a-f]{8} " + limit, regs):
                raise RuntimeError(f"Invalid {table} base or limit")
        if not re.search(r"TR\s*=0028", regs) or "HLT=1" not in regs:
            raise RuntimeError("Expected a loaded TSS and a halted CPU")

        tss = int(re.search(r"TR\s*=0028 ([a-f0-9]+)", regs)[1], 16)
        gdt = int(re.search(r"GDT=\s+([a-f0-9]+)", regs)[1], 16)
        if any(tss == t or gdt == g for t, g in tables):
            raise RuntimeError("Shared GDT or TSS")
        tables.add((tss, gdt))

    # 物理番地を使ってゲスト自身の変換処理とは独立に検査する。
    def leaf(va):
        table = root
        for shift in (39, 30, 21, 12):
            slot = table + 8 * ((va >> shift) & 511)
            entry = physical(proc, slot)[0]
            if not entry & 1:
                return 0
            if entry & 4:
                raise RuntimeError("User-accessible kernel mapping")
            if shift == 12 or entry & 128:
                return entry
            table = entry & 0x000ffffffffff000

    nx = 1 << 63
    text = symbols["__kernel_text_start"]
    pa = leaf(text) & 0x000ffffffffff000
    for va, flags in [(text, 1), (symbols["__kernel_rodata_start"], nx | 1),
                      (symbols["__kernel_data_start"], nx | 3), (symbols["boot_guard"], 0),
                      (symbols["boot_stack_top"] - 8, nx | 3), (0, 0),
                      (0xffff800000000000 + pa, 0), (0xffff800000000000 + root, nx | 3)]:
        if leaf(va) & (nx | 3) != flags:
            raise RuntimeError(f"Unexpected mapping at 0x{va:x}")

    for mmio in [0xfee00000, 0xfec00000]:
        entry = leaf(0xffff800000000000 + mmio)
        if entry & (nx | 0x000ffffffffff09b) != nx | mmio | 0x1b:
            raise RuntimeError("APIC mapping must be supervisor-only UC, RW and NX")

    pci.inspect_stopped(proc, devices, leaf, monitor)

    # TSSを直接読み、CPUごとのRSP0とISTが独立した書込み可能なスタックか検査する。
    tops = set()
    for tss, _ in tables:
        for offset in (4, 36, 44, 52, 60):
            va = tss + offset
            address = (leaf(va) & 0x000ffffffffff000) + (va & 4095)
            top = physical(proc, address)[0]
            if top in tops or top % 4096 or leaf(top - 8) & (nx | 3) != nx | 3:
                raise RuntimeError("Invalid privilege or interrupt stack")
            tops.add(top)
            # BSPのIST以外は下端に未写像ページを持つ。
            if offset == 4 or top < symbols["__kernel_text_start"]:
                guard = top - (17 if offset == 4 else 5) * 4096
                if leaf(guard):
                    raise RuntimeError("Stack guard is mapped")
    return root


def inspect_events(log, cpus, sparse, rounds):
    records = re.findall(r"CPU(\d+): events=(0x[0-9a-f]+) apic=(\d+)", log)
    if [int(i) for i, _, _ in records] != list(range(cpus)):
        raise RuntimeError(f"Unexpected CPU reports: {records}")
    expected = {0, 1, 2, 4} if sparse else set(range(cpus))
    if {int(apic) for _, _, apic in records} != expected:
        raise RuntimeError(f"Unexpected APIC IDs: {records}")
    flags = [int(value, 16) for _, value, _ in records]
    # 実行経路の到達だけを検査する。TCGの速度や割込み回数には依存しない。
    user, preempt, wake, ipi, drain, migrate, ipc, tlb, timer = (1 << i for i in range(9))
    required = preempt | ipc
    if cpus > 1:
        required |= wake | ipi | drain | migrate | tlb
    seen = 0
    for value in flags:
        seen |= value
    if seen & required != required or not flags[0] & preempt:
        raise RuntimeError(f"Missing scheduler or IPC events: {flags}")
    # 通信試験は最大2組。奇数CPUでは組に入らないCPUにも起動・停止の検査を行う。
    participants = cpus if rounds else 4 if cpus >= 4 else min(cpus, 2)
    if any(value & (user | ipc) != user | ipc for value in flags[:participants]):
        raise RuntimeError(f"CPU did not run user IPC: {flags}")
    if cpus > 1 and (not flags[0] & drain or not flags[1] & tlb):
        raise RuntimeError(f"Missing remote TLB invalidation: {flags}")
    if cpus > 1 and [i for i, value in enumerate(flags) if value & timer] != [1]:
        raise RuntimeError(f"FD timer did not fire on its owner CPU: {flags}")


def inspect_threads(log, cpus, devices, rounds):
    results = re.findall(r"Thread (\d+) exited result=(-?\d+)", log)
    # 強制終了したThreadは既に実行権を返していれば元のCPUに戻らない。
    # 返信待ちと遠隔実行中のどちらも呼出元がTHREAD_RESULTで取消理由を検査する。
    normal = [(i, r) for i, r in results if r != "-8"]
    count = 6 if cpus == 1 else 14 if cpus < 4 else 16
    drivers, killed = pci.drivers(devices)
    count += drivers + 7 + cpus * ((rounds + 255) // 256)
    cancelled = (1 if cpus == 1 else 2) + killed + 1
    if (len(set(i for i, _ in results)) != len(results) or len(results) - len(normal) > cancelled or
            len(normal) != count or [r for _, r in normal].count("0") != count - 2 or
            [r for _, r in normal[1:3]] != ["-11", "-11"]):
        unexpected = [(i, r) for i, r in normal if r != "0"]
        raise RuntimeError(f"Unexpected thread results, expected {count}, got {len(normal)}, "
                           f"cancelled {len(results) - len(normal)}, nonzero {unexpected[:8]}")
    # 意図したユーザー書込み保護違反だけを許す。別の例外で同じ終了値になっても失敗。
    faults = re.findall(r"User fault thread=(\d+) vector=(0x\w+) error=(0x\w+)\n"
                        r"  rip=(0x\w+) cr2=(0x\w+)", re.sub("^" + timestamp, "", log, flags=re.M))
    if len(faults) != 1 or log.count("User fault") != 1:
        raise RuntimeError("Expected one user page fault")
    thread, vector, error, rip, address = faults[0]
    if (thread != normal[1][0] or int(vector, 16) != 14 or int(error, 16) != 7 or
            int(address, 16) != 0x1000000 or not 0x400000 <= int(rip, 16) < 0x410000):
        raise RuntimeError(f"Unexpected user fault: {faults}")
    if re.search(r"Memory: (\d+) free pages", log)[1] != re.search(r"finished, free pages=(\d+)", log)[1]:
        raise RuntimeError("User pages leaked")


def wait_for_stop(proc, cpus, devices, serial, tag, snapshots, rounds):
    deadline = time.monotonic() + 30
    online = False
    partial = b""
    with serial.open("rb") as stream:
        while proc.poll() is None and time.monotonic() < deadline:
            # UART出力は行の途中で区切られる。新しく完結した行だけで期限を更新し、
            # 古い成功行や無関係な出力で停止した試験を延長しない。
            lines, _, partial = (partial + stream.read()).rpartition(b"\n")
            lines = re.sub(b"^" + timestamp.encode(), b"", lines.replace(b"\r", b""), flags=re.M)
            if rounds:
                if re.search(rb"^Thread \d+ exited result=[1-9]", lines, re.M):
                    raise RuntimeError(f"Stress worker failed, see {serial}")
                if re.search(rb"^Thread \d+ exited result=0$", lines, re.M):
                    deadline = time.monotonic() + 30
            if re.search(rb"^(HALTED|No runnable threads|User tasks finished, free pages=\d+)$", lines, re.M):
                return serial.read_text(errors="replace")
            online |= b"SMP: " in lines
            if devices in pci.dma and online:
                pci.inspect_dma(proc, devices, snapshots)
                time.sleep(0.01)
            else:
                time.sleep(0.05)
    if proc.poll() is None:
        for i in range(cpus):
            regs = command(proc, "human-monitor-command",
                           **{"command-line": "info registers", "cpu-index": i})
            (out / f"{tag}-cpu{i}.regs").write_text(regs)
    raise RuntimeError(f"Boot failed, see {serial}")


def boot(image, symbols, cpu, ram, probe=False, no_nx=False, cpus=1, sparse=False, devices=None,
         no_pit=False, rounds=0, low_ram=None, check_program=None, extra_args=()):
    tag = "missing-nx" if no_nx else f"{image.stem}-{ram}-smp{cpus}"
    if low_ram:
        tag += f"-low{low_ram}"
    if rounds:
        tag += f"-stress-{rounds}"
    if cpu in ("max,-rdrand", "max,-rdseed"):
        tag += "-no-" + cpu.split("-")[1]
    topology = str(cpus)
    if devices:
        tag += "-" + devices
    if no_pit:
        tag += "-no-pit"
    if sparse:
        # 3コアのソケットを二つ指定し、2番目のソケットでは先頭のCPUだけを起動する。
        topology += ",maxcpus=6,sockets=2,cores=3,threads=1"
        tag += "-sparse"
    serial = out / (tag + ".log")
    serial.write_bytes(b"")
    variables = out / (tag + ".fd")
    shutil.copyfile(ovmf / "OVMF_VARS_4M.fd", variables)
    machine = "pc" if devices == "legacy" else "q35"
    if low_ram:
        machine += f",max-ram-below-4g={low_ram}M"
    if no_pit:
        machine += ",pit=off"
    emulator = os.environ["CAPOS_QEMU_AMD_PCIE"] if devices == "amd-pcie" else qemu
    args = [emulator, "-machine", f"{machine},accel=tcg", "-cpu", cpu, "-m", f"{ram}M", "-smp", topology,
            "-drive", f"if=pflash,format=raw,readonly=on,file={ovmf}/OVMF_CODE_4M.fd",
            "-drive", f"if=pflash,format=raw,file={variables}",
            "-drive", f"if=virtio,format=raw,snapshot=on,file={image}",
            "-display", "none", "-serial", f"file:{serial}", "-nic", "none",
            "-no-reboot", "-monitor", "none", "-qmp", "stdio"]
    trace = out / (tag + ".trace")
    args += pci.arguments(devices, trace)
    args.extend(extra_args)
    snapshots = {}
    with (out / f"{tag}.stderr").open("w") as errors, subprocess.Popen(
            args, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=errors, text=True) as proc:
        try:
            if "QMP" not in json.loads(proc.stdout.readline()):
                raise RuntimeError("Missing QMP greeting")
            command(proc, "qmp_capabilities")
            log = wait_for_stop(proc, cpus, devices, serial, tag, snapshots, rounds)
            if check_program is not None:
                # 外部ELFの出力はプログラム側の試験が検査する。通常版には試験用CR3表示がない。
                check_program(log)
                command(proc, "quit")
                proc.wait(timeout=5)
                print(f"{tag} ({cpu}) passed")
                return
            inspect_log(log)
            processors = f"{cpus} CPU" + ("s" if cpus != 1 else "")
            markers = [banner, "CPU0: x86-64, GDT, IDT and TSS loaded, NX and WP enabled",
                       "Memory map: ", "Memory: boot arena ", f"ACPI: MADT reports {processors} and 1 I/O APIC",
                       "Kernel CR3=", "free pages"]
            if no_nx:
                markers = [banner, "PANIC stage=Boot reason=NX is required", "HALTED"]
                if "Memory map:" in log or "Kernel CR3=" in log:
                    raise RuntimeError("Boot continued without NX")
            elif probe:
                markers += ["Clock: TSC frequency from PIT channel 2", "IOAPIC: PIT interrupt delivered",
                            "Breakpoint on IST4", "Page fault recovered and VM released",
                            "PANIC stage=Online reason=page fault\n",
                            "  vector=0x000000000000000e error=0x0000000000000003\n",
                            "  rip=0x", " rsp=0x", "  cs=0x", " rflags=0x", "  cr3=0x",
                            f"cr2=0x{symbols['__kernel_rodata_start']:016x} protection write", "HALTED"]
            elif "PANIC" in log or "DMA held" in log:
                raise RuntimeError(f"Unexpected kernel failure, see {serial}")
            else:
                if "IOAPIC: PIT interrupt" in log:
                    raise RuntimeError("Unexpected PIT probe on normal boot")
                markers += ["Clock: TSC frequency from ACPI PM timer" if no_pit else "Clock: TSC frequency from ",
                            "PCI: ", "FPU: using " + ("XSAVE" if cpu.split(",")[0] == "max" else "FXSAVE"),
                            f"SMP: {processors} online", "Starting the initial task", "User tasks finished"]
                inspect_threads(log, cpus, devices, rounds)
                inspect_events(log, cpus, sparse, rounds)
                if devices in pci.amd:
                    pci.inspect_amd_interrupts(proc, snapshots)
            pos = 0
            for marker in markers:
                pos = log.index(marker, pos) + len(marker)
            root = None if no_nx else inspect_cpus(proc, tag, symbols, log, cpus, devices)
            command(proc, "quit")
            proc.wait(timeout=5)
            if devices:
                try:
                    pci.inspect_devices(log, trace, devices, snapshots)
                finally:
                    if devices in pci.dma:
                        (out / f"{tag}.dma.json").write_text(json.dumps(snapshots, indent=2) + "\n")
            print(f"{tag} ({cpu}) passed")
            return root, snapshots
        finally:
            if proc.poll() is None:
                proc.terminate()
                proc.wait(timeout=5)


if __name__ == "__main__":
    normal = build(False)
    for cpus in (1, 2, 4):
        boot(*normal, "max", 256, cpus=cpus)
        boot(*normal, "qemu64", 512, cpus=cpus)
        boot(*normal, "max", 256, cpus=cpus, devices="intx")
        boot(*normal, "max", 256, cpus=cpus, devices="remap")
        boot(*normal, "max", 256, cpus=cpus, devices="amd")
    for mode in ("legacy", "no-ir", "no-dma", "bridge", "shared", "nic", "no-drain",
                 "amd-no-ir", "wide", "remap-bridge", "acs", "nvme", "amd-nvme"):
        boot(*normal, "max", 256, cpus=2, devices=mode)
    for mode in ("two", "amd-two"):
        boot(*normal, "max", 256, cpus=4, devices=mode)
    # QEMU 8.2のAMD-Viはバス番号割当て前のBDFを使う。二次バスは
    # 割当て後のBDFを使うモデルを明示して試す。ゲストに別名を許可しない。
    if "CAPOS_QEMU_AMD_PCIE" in os.environ:
        boot(*normal, "max", 256, cpus=2, devices="amd-pcie")
    boot(*normal, "max", 256, cpus=4, sparse=True)
    boot(*normal, "max", 256, cpus=2, devices="remap", no_pit=True)
    boot(*normal, "max,-rdseed", 256, cpus=2)
    boot(*normal, "max,-rdrand", 256, cpus=2)
    boot(*normal, "max,-nx", 256, no_nx=True)
    boot(*build(True), "max", 256, probe=True)
