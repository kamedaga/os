"""PCIの構成ごとに、割込み・DMA転送・終了後の状態をゲストの外から照合する。"""
import re
from qmp import command, physical

vtd = {"remap", "wide", "two", "no-drain", "remap-bridge", "acs", "nvme"}
amd = {"amd", "amd-two", "amd-nvme", "amd-pcie"}
nvme = {"nvme", "amd-nvme", "amd-pcie"}
downstream = {"nvme", "amd-pcie", "acs"}
dma = vtd.union(amd) - {"no-drain"}
dual = {"two", "amd-two"}
address_mask = 0x000ffffffffff000


def arguments(devices, trace):
    if not devices or devices == "legacy":
        return []
    args = []
    nic = "addr=09.0" if devices == "shared" else "addr=06.0"
    if devices in downstream or devices in ("bridge", "remap-bridge"):
        disable = ",disable-acs=on" if devices == "remap-bridge" else ""
        args += ["-device", f"pcie-root-port,id=rp1,addr=04.0,chassis=1{disable}"]
    if devices in nvme:
        location = "bus=rp1,addr=00.0" if devices in downstream else "addr=04.0"
        args += ["-device", f"nvme,serial=PachaPhase9,{location}"]
    elif devices in ("bridge", "remap-bridge", "acs"):
        nic = "bus=rp1,addr=00.0"
    if devices != "nic":
        args += ["-device", "edu,addr=05.0", "-device", "pci-testdev,addr=07.0,membar=8M"]
    if devices in dual:
        args += ["-device", "edu,addr=08.0"]
    args += ["-netdev", "user,id=local,restrict=on",
             "-device", f"e1000e,{nic},romfile=,netdev=local"]
    iommu = {
        **dict.fromkeys(vtd, "intel-iommu,intremap=on"),
        **dict.fromkeys(amd, "amd-iommu,intremap=on"),
        "wide": "intel-iommu,intremap=on,aw-bits=48,caching-mode=on",
        "no-ir": "intel-iommu,intremap=off",
        "no-dma": "intel-iommu,intremap=on,dma-translation=off",
        "no-drain": "intel-iommu,intremap=on,dma-drain=off",
        "amd-pcie": "amd-iommu,intremap=on,dma-remap=on",
        "amd-no-ir": "amd-iommu,intremap=off",
    }
    if devices in iommu:
        args += ["-device", iommu[devices]]
    events = trace.parent / "pci.events"
    events.write_text("pci_cfg_write\nioapic_set_irq\nvtd_ir_remap_type\ne1000e_irq_msix_notify_vec\n"
                      "vtd_dmar_translate\nvtd_dmar_fault\nvtd_inv_desc_wait_sw\nvtd_inv_desc_iotlb_global\n"
                      "vtd_inv_desc_iotlb_domain\n"
                      "amdvi_completion_wait\namdvi_translation_result\namdvi_all_inval\namdvi_invalid_dte\n"
                      "amdvi_devtab_inval\namdvi_pages_inval\namdvi_ir_remap_msi\namdvi_ir_irte_val\n")
    args += ["-trace", f"events={events},file={trace}"]
    return args


def drivers(devices):
    has_intx = devices in vtd or devices in amd or devices in ("intx", "no-ir", "no-dma", "bridge", "amd-no-ir")
    msi = devices in vtd or devices in amd
    msix = msi and devices != "remap-bridge"
    return int(has_intx) + int(msi) + int(msix), int(has_intx)


def context(proc, mode, sid):
    if mode in amd:
        base = physical(proc, 0xfed80000)[0] & address_mask
        entry, domain, irq, reserved = physical(proc, base + sid * 32, 4)
        if irq != 1 and (irq & ~address_mask) != ((2 << 60) | 23):
            raise RuntimeError("Unexpected AMD-Vi interrupt mapping")
        if reserved or not entry & 1:
            raise RuntimeError("AMD-Vi requester protection disabled")
        if not entry & 2:
            if entry != 1:
                raise RuntimeError("Unexpected disabled device entry")
            return None
        if entry & ~address_mask != (3 << 61) | (3 << 9) | 3:
            raise RuntimeError("Unexpected AMD-Vi translation mode")
    else:
        base = physical(proc, 0xfed90020)[0]
        root = physical(proc, base + (sid >> 8) * 16)[0]
        if not root:
            return None
        entry, high = physical(proc, (root & address_mask) + (sid & 255) * 16, 2)
        if not entry:
            return None
        if root & ~address_mask != 1 or entry & ~address_mask != 1 or high & 255 != (2 if mode == "wide" else 1):
            raise RuntimeError("Unexpected VT-d translation mode")
        domain = high >> 8
    if not 0 < domain <= 65535:
        raise RuntimeError("Invalid DMA domain")
    return domain, entry & address_mask, base


def walk_dma(proc, mode, context_info):
    domain, root, unit_table = context_info
    table = root
    # この試験のpoolは32KiB。IOVA 0x200000の経路以外は上位表も空であることを確認する。
    for level in range(4 if mode == "wide" else 3, 1, -1):
        entries = physical(proc, table, 512)
        link = entries.pop(1 if level == 2 else 0)
        flags = (3 << 61) | ((level - 1) << 9) | 1 if mode in amd else 3
        if link & ~address_mask != flags or any(entries):
            raise RuntimeError("Unexpected intermediate IOMMU entry")
        table = link & address_mask
    leaves = physical(proc, table, 512)
    pages = [entry & address_mask for entry in leaves if entry]
    permissions = [(entry >> 61 if mode in amd else entry) & 3 for entry in leaves if entry]
    if any(leaves[len(pages):]) or 0 in pages or len(pages) != len(set(pages)):
        raise RuntimeError("Unexpected DMA alias or hole")
    return dict(domain=domain, root=root, unit_table=unit_table, pages=pages, permissions=permissions)


def inspect_dma(proc, mode, snapshots):
    # 装置の転送待ち中に観測する。カーネルやドライバには観測専用の経路を設けない。
    if mode in amd and "untouched" not in snapshots:
        # DMA停止後のMSI試験で、旧IOVAと同じ数値の物理番地も変更されないことを照合する。
        snapshots["untouched"] = physical(proc, 0x202fc0, 16)
    pair = "direction" in snapshots
    sid = 0x40 if pair else 0x28
    if (pair and (mode not in dual or "pair" in snapshots)) or not context(proc, mode, sid):
        return
    command(proc, "stop")
    try:
        first = context(proc, mode, 0x28)
        second = context(proc, mode, 0x40)
        if not first or (pair and not second):
            return
        if context(proc, mode, 0x30):
            raise RuntimeError("NIC unexpectedly has a DMA context")
        a = walk_dma(proc, mode, first)
        if pair:
            b = walk_dma(proc, mode, second)
            if (a["permissions"] != [3, 3] or b["permissions"] != [3, 3] or
                    a["domain"] == b["domain"] or a["root"] == b["root"] or
                    set(a["pages"]) & set(b["pages"])):
                raise RuntimeError("Overlapping DMA domains")
            snapshots["pair"] = [a, b]
        elif a["permissions"] == [1, 1, 2, 2] and not second:
            snapshots["direction"] = a
    finally:
        command(proc, "cont")


def inspect_amd_interrupts(proc, snapshots):
    if physical(proc, 0x202fc0, 16) != snapshots["untouched"]:
        raise RuntimeError("DMA reached the physical address of a revoked IOVA")
    base = physical(proc, 0xfed80000)[0] & address_mask
    routes = {}
    for sid in (0x28, 0x30):
        entry = physical(proc, base + sid * 32 + 16)[0]
        if entry & ~address_mask != (2 << 60) | 23:
            raise RuntimeError("Missing per-device AMD-Vi interrupt table")
        table = entry & address_mask
        if not table or any(abs(table - other) < 8192 for other in routes):
            raise RuntimeError("Overlapping AMD-Vi interrupt tables")
        words = physical(proc, table, 1024)
        vector = words[0] >> 16
        if words[0] & 0xffff != 1 or not 0x50 <= vector < 0xd0 or any(words[1:]):
            raise RuntimeError("Unexpected AMD-Vi interrupt entry")
        routes[table] = vector
    if len(set(routes.values())) != 2:
        raise RuntimeError("Shared MSI destination vector")
    snapshots["vectors"] = list(routes.values())


def inspect_stopped(proc, devices, leaf, monitor):
    nx = 1 << 63
    if devices and devices != "legacy":
        # Q35のECAMは2MiB葉。MSI-Xの一時窓は操作終了時に撤去されている。
        if leaf(0xffff8000e0000000) & (nx | 0x000ffffffffff09b) != nx | 0xe000009b:
            raise RuntimeError("Invalid PCIe configuration mapping")
        if leaf(0xffffffff48000000):
            raise RuntimeError("MSI-X table still mapped")
    if devices in vtd:
        if leaf(0xffff8000fed90000) & (nx | 0x000ffffffffff09b) != nx | 0xfed9001b:
            raise RuntimeError("Invalid VT-d register mapping")
        status = int(monitor("xp /1wx 0xfed9001c").split()[-1], 16)
        root_addr = physical(proc, 0xfed90020)[0]
        if status & 0x86800000 != 0x86000000 or not root_addr or root_addr % 4096:
            raise RuntimeError("DMA protection or interrupt remapping disabled")
        if any(physical(proc, root_addr, 512)):
            raise RuntimeError("Unexpected DMA root entry")
        head, tail = physical(proc, 0xfed90080, 2)
        if head != tail:
            raise RuntimeError("Outstanding VT-d invalidations")
    if devices in amd:
        for mmio in range(0xfed80000, 0xfed84000, 4096):
            if leaf(0xffff800000000000 + mmio) & (nx | 0x000ffffffffff09b) != nx | mmio | 0x1b:
                raise RuntimeError("Invalid AMD-Vi register mapping")
        head, tail = physical(proc, 0xfed82000, 2)
        if (head != tail and (head, tail) != (4096, 0)) or physical(proc, 0xfed80018)[0] & 0x1001 != 0x1001:
            raise RuntimeError("AMD-Vi protection or command queue disabled")
        if any(context(proc, devices, sid) for sid in (0x20, 0x28, 0x30, 0x40, 0x100)):
            raise RuntimeError("AMD-Vi requester still enabled")


def inspect_transfers(log, data, mode, snapshots):
    expected = ["AMD-Vi" if mode in amd else "VT-d"] if mode in dma else []
    if re.findall(r"IOMMU: DMA isolation enabled \((\S+)\)", log) != expected:
        raise RuntimeError("Unexpected DMA support")
    pages = {}
    denied = []
    translations = r"(?:vtd_dmar_translate dev|amdvi_translation_result devid:) (\w\w:\w\w)\.0+ " \
                   r"(?:iova|gpa) (0x\w+) (?:-> gpa|hpa) (0x\w+)"
    for device, src, dst in re.findall(translations, data):
        iova, pa = int(src, 16) & address_mask, int(dst, 16) & address_mask
        # AMD-ViでTV=0のとき、QEMU 8.2は元の番地、11.1は0を出力する。
        # 撤去後のEDUの1転送だけを別集計し、物理番地の前後比較も必須とする。
        if mode in amd and device == "00:05" and pa in (0, iova) and 0x202fc0 <= int(src, 16) < 0x203040:
            denied.append(int(src, 16))
            continue
        if iova == pa or not pa:
            raise RuntimeError("Unexpected identity DMA translation")
        pages.setdefault((device, iova), set()).add(pa)
    if mode in amd and denied != list(range(0x202fc0, 0x203040, 4)):
        raise RuntimeError("Missing AMD-Vi denial after DMA teardown")
    if mode not in dma:
        if pages:
            raise RuntimeError("DMA translation without isolation")
        return
    if "direction" not in snapshots or (mode in dual and "pair" not in snapshots):
        raise RuntimeError("Missing active DMA page table")
    # 方向別の初回写像はQMPと照合する。再割当後も同じIOVAへの転送なので、
    # 物理番地の上位ビットを実際に使ったか調べるため両方の転送先を残す。
    transferred = set()
    for i, pa in enumerate(snapshots["direction"]["pages"]):
        observed = pages.get(("00:05", 0x200000 + i * 4096), set())
        if pa not in observed or (i >= 2 and len(observed) < 2):
            raise RuntimeError("Missing page crossing or stale translation after IOVA reuse")
        transferred.update(observed)
    snapshots["direction"]["transferred"] = sorted(transferred)
    for device, mapping in zip(("00:05", "00:08"), snapshots.get("pair", [])):
        for i, pa in enumerate(mapping["pages"]):
            if pa not in pages.get((device, 0x200000 + i * 4096), set()):
                raise RuntimeError("Missing simultaneous translation")
    if mode in nvme:
        sid = "01:00" if mode in downstream else "00:04"
        buffers = [pages.get((sid, iova), set()) for iova in (0x200000, 0x201000, 0x202000)]
        if any(len(b) != 1 for b in buffers) or len(set.union(*buffers)) != 3:
            raise RuntimeError("Missing NVMe submission, completion or Identify transfer")
    # MSIだけを残して撤去済みのIOVAに書いたときだけ、VT-dの変換失敗を期待する。
    faults = re.findall(r"vtd_dmar_fault sid (\S+) fault (\d+) addr (\S+) write (\d+)", data)
    if bool(faults) != (mode in vtd) or any(
            sid != "0x28" or cause != "1" or write != "1" or not 0x202fc0 <= int(addr, 16) < 0x203040
            for sid, cause, addr, write in faults):
        raise RuntimeError("Unexpected VT-d fault")
    if "amdvi_invalid_dte" in data:
        raise RuntimeError("Invalid AMD-Vi device entry")
    complete, invalidate = (("amdvi_completion_wait", "amdvi_pages_inval") if mode in amd else
                            ("vtd_inv_desc_wait_sw", "vtd_inv_desc_iotlb_global"))
    tokens = [int(n, 16) for n in re.findall(complete + r".* data (0x\w+)", data)]
    minimum = (6 if mode in amd else 10) + (184 if mode in dual else 0)
    if mode in amd and (data.count("amdvi_all_inval") != 1 or data.count("amdvi_devtab_inval") != len(tokens) - 1):
        raise RuntimeError("Unexpected AMD-Vi device invalidation")
    invalidations = data.count(invalidate)
    if mode in vtd:
        invalidations += data.count("vtd_inv_desc_iotlb_domain")
    if (len(tokens) <= minimum or tokens != list(range(1, len(tokens) + 1)) or
            invalidations != len(tokens) - int(mode in amd)):
        raise RuntimeError("Missing or out-of-order invalidation completion")


def inspect_devices(log, trace, mode, snapshots):
    if mode == "legacy":
        if not re.search(r"PCI: [1-9]\d* functions?, 0 ECAM windows, legacy interrupts", log):
            raise RuntimeError("Missing PCI configuration port enumeration")
        return
    remapped = mode in vtd or mode in amd
    if ("interrupt remapping enabled" in log) != remapped:
        raise RuntimeError("Unexpected interrupt remapping mode")
    # 起動時のドライバ終了値とは独立に、QEMUで装置が実際に生成した割込みを照合する。
    data = trace.read_text()
    inspect_transfers(log, data, mode, snapshots)
    if mode in {"nic", "bridge", "remap-bridge"}:
        # MSI-Xを使わない構成で、通常の取得とDMA権付きの取得を別々に数える。
        # 最初のCommand書込みは起動時にBARを調べた後のデコードの復元。
        probe = re.split(r"pci_cfg_write e1000e \S+ @0x10 <- ", data)
        writes = re.findall(r"pci_cfg_write e1000e \S+ @0x4 <- (0x\w+)", probe[-1])
        claims = int(mode != "nic")
        if len(probe) < 3 or len(writes) != 1 + 2 * claims or any(int(value, 16) & 4 for value in writes):
            raise RuntimeError("Unexpected NIC DMA claim or bus master activation")
        if mode == "nic":
            return
    assertions = data.count("ioapic_set_irq vector: 21 level: 1")
    if assertions < 8 and mode != "shared":
        raise RuntimeError("Missing INTx assertions")
    if assertions and mode == "shared":
        raise RuntimeError("Shared INTx line was delegated")
    if mode in downstream and not re.search(r"pci_cfg_write pcie-root-port 00:04\.0 @0x\w+ <- 0x1f\b", data):
        raise RuntimeError("Missing ACS enable")
    names = ["edu", "e1000e", "pci-testdev"]
    if mode in nvme:
        names.append("nvme")
    for name in names:
        commands = dict(re.findall(fr"pci_cfg_write {name} (\S+) @0x4 <- (0x\w+)", data))
        count = 2 if mode in dual and name == "edu" else 1
        if len(commands) != count or any(int(value, 16) & 0x407 != 0x400 for value in commands.values()):
            raise RuntimeError(f"{name} still owns resources")
        if mode in ("bridge", "remap-bridge", "acs") and name == "e1000e" and "01:00.0" not in commands:
            raise RuntimeError("PCIe secondary bus not exercised")
    if remapped:
        if mode in amd:
            values = [int(v, 16) for v in re.findall(r"amdvi_ir_irte_val data (0x\w+)", data)]
            for vector in snapshots["vectors"]:
                if values.count((vector << 16) | 1) < 4:
                    raise RuntimeError("Missing AMD-Vi interrupt translations")
        elif data.count("vtd_ir_remap_type MSI") < 8 or data.count("vtd_ir_remap_type IOAPIC") < 8:
            raise RuntimeError("Missing remapped interrupts")
        msix = data.count("e1000e_irq_msix_notify_vec MSI-X notify vector 0x1")
        if mode == "remap-bridge" and msix:
            raise RuntimeError("MSI-X exposed behind a bridge")
        if mode != "remap-bridge" and msix < 4:
            raise RuntimeError("Missing MSI-X delivery")
