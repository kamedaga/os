"""既存のGEMビルドからVirtIO GPU用のPCIパッケージを作る。"""
import hashlib
import json
from pathlib import Path
import subprocess
import tempfile

repo = Path(__file__).resolve().parents[3]


def package(output, runtime, modules):
    manifest = repo / "kobox2/linux-sandbox/kobox/manifest/build_pci_package.py"
    inputs = json.loads((modules / "gem-module-inputs.json").read_text())
    core = runtime / "linux-boot-runtime.so"
    if hashlib.sha256(core.read_bytes()).hexdigest() != inputs["core_sha256"]:
        raise ValueError("GPU runtime and modules do not match")
    items = {Path(m["path"]).stem.replace("-", "_"): m for m in inputs["modules"]}
    order, edges, visiting = [], [], set()

    def include(name):
        item = items[name]
        path = item["path"]
        if path in order:
            return
        if name in visiting:
            raise ValueError(f"cyclic module dependency at {name}")
        visiting.add(name)
        source = modules / path
        if hashlib.sha256(source.read_bytes()).hexdigest() != item["sha256"]:
            raise ValueError(f"GPU module digest mismatch at {path}")
        deps = subprocess.check_output(["modinfo", "-F", "depends", source], text=True)
        for dep in filter(None, deps.strip().replace("-", "_").split(",")):
            include(dep)
            edges.append(dict(consumer=path, provider=items[dep]["path"]))
        visiting.remove(name)
        order.append(path)

    roots = ["virtio_pci", "virtio_gpu", "drm_mapping"]
    for name in roots:
        include(name)
    with tempfile.TemporaryDirectory() as directory:
        stage = Path(directory)
        (stage / "modules").symlink_to(modules.resolve(), target_is_directory=True)
        (stage / core.name).symlink_to(core.resolve())
        inventory = stage / "inventory.json"
        inventory.write_text(json.dumps(dict(profile="virtio-gpu", load_order=order,
            modules=[dict(path=p) for p in order], dependencies=edges,
            roots=[items[name]["path"] for name in roots])))
        subprocess.run(["python3", manifest, "--profile", "virtio-gpu", "--inventory", inventory,
                        "--runtime-dir", stage, "--output-dir", output, "--generator-dir", stage,
                        "--protocol-dir", repo / "kobox2/protocol"], check=True)
