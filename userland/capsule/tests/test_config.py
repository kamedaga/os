"""不正な設定はLinux側でsessiondへの要求を作る前に拒否する。"""
from pathlib import Path
import subprocess
import tempfile
import unittest


class CapsuleConfig(unittest.TestCase):
    def test_rejected_settings(self):
        cases = [
            ("services: {filed: sandbox}", "missing sandbox policy"),
            ("services: {filed: {mode: sandbox, policy: {read_only: false}}}", "expected read_only: true"),
            ("services: {termd: {mode: sandbox, policy: {max_ptys: 0}}}", "invalid limit"),
            ("services: {termd: {mode: sandbox, policy: {max_ptys: 1, other: yes}}}", "unknown YAML key"),
            ("services: {filed: none, filed: direct}", "duplicate YAML key"),
            ("name: foo\n---\nname: bar", "expected a single document"),
            ("resources: {memory: 30KB}", "invalid unit"),
        ]
        for policy, error in [
            ("root: {bind: /, tmpfs: true}", "choose one mount type"),
            ("root: {bind: /../etc}", "invalid mount component"),
            ("root: {tmpfs: true}, mounts: {rel: {bind: /}}", "expected an absolute mount path"),
            ("root: {bind: /}, mounts: {/: {bind: /lib}}", "use root for /"),
            ("root: {bind: /, size: 1MiB}", "invalid mount size"),
            ("root: {overlay: /}, mounts: {/tmp: {tmpfs: false}}", "expected tmpfs: true"),
        ]:
            cases.append(("services: {filed: {mode: sandbox, policy: {" + policy + "}}}", error))
        with tempfile.TemporaryDirectory() as tmp:
            cli = Path(tmp) / "capsule"
            config = Path(tmp) / "test.yaml"
            build = Path(__file__).resolve().parents[1] / "build.sh"
            subprocess.run(["bash", build, cli], check=True)
            for source, error in cases:
                with self.subTest(source=source):
                    config.write_text(source)
                    result = subprocess.run([cli, "create", "-c", config], capture_output=True, text=True)
                    self.assertEqual(result.returncode, 2)
                    self.assertEqual(result.stderr.strip(), f"capsule: {error}")


if __name__ == "__main__":
    unittest.main()
