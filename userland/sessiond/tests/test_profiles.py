import runpy
import tempfile
import unittest
from pathlib import Path

parse = runpy.run_path(Path(__file__).resolve().parents[1] / "build.py")["parse"]


class Credentials(unittest.TestCase):
    def profile(self, *, login_bound=None, **fields):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "profiles.toml"
            path.with_name("init.c").touch()
            common = (
                'init = "init.c"\n'
                'supervisor_bytes = 1024\nsupervisor_pages = 1\n'
                'workload_bytes = 1024\nworkload_pages = 1\n'
            )
            catalog = "[profile.test]\n" + common
            catalog += "".join(f"{key} = {value}\n" for key, value in fields.items())
            if login_bound is not None:
                catalog += 'desktop = true\nprogram = "/bin/sh"\ndesktop_entry = "login"\n'
                catalog += "[profile.login]\n" + common
                catalog += 'uid = 0\nprogram = "/bin/login"\n'
                catalog += f"cap_bounding = {login_bound}\n"
            path.write_text(catalog)
            return parse(path)["test"]

    def test_input_grant_is_explicit(self):
        self.assertFalse(self.profile().get("input", False))
        self.assertFalse(self.profile(input="false")["input"])
        self.assertTrue(self.profile(input="true")["input"])
        for value in ("1", '"true"', "[]"):
            with self.subTest(value=value), self.assertRaises(ValueError):
                self.profile(input=value)

    def test_gpu_access(self):
        self.assertEqual(self.profile().get("gpu", "none"), "none")
        for level in ("none", "render", "primary"):
            self.assertEqual(self.profile(gpu=f'"{level}"')["gpu"], level)
        for value in ("true", "2", '"card0"'):
            with self.subTest(value=value), self.assertRaises(ValueError):
                self.profile(gpu=value)

    def test_defaults(self):
        user = self.profile()
        self.assertEqual(user["cap_bounding"], (1 << 41) - 1)
        self.assertEqual(user["cap_permitted"], 0)
        self.assertEqual(user["cap_effective"], 0)
        root = self.profile(uid=0, cap_bounding=0xc0)
        self.assertEqual(root["cap_permitted"], 0xc0)
        self.assertEqual(root["cap_effective"], 0xc0)

    def test_desktop_defaults_to_entry_bound_only(self):
        for bound in (0, 0xc0):
            with self.subTest(bound=bound):
                profile = self.profile(login_bound=bound)
                self.assertEqual(profile["cap_bounding"], bound)
                self.assertEqual(profile["cap_permitted"], 0)
                self.assertEqual(profile["cap_effective"], 0)

    def test_explicit_capsule_bound(self):
        for bound in (0, 0x40, 0x1c0):
            with self.subTest(bound=bound):
                profile = self.profile(login_bound=0xc0, cap_bounding=bound)
                self.assertEqual(profile["cap_bounding"], bound)

    def test_permitted_must_fit_inherited_bound(self):
        with self.assertRaises(ValueError):
            self.profile(login_bound=0x80, cap_permitted=0x40)

    def test_desktop_entry_requires_separate_profile(self):
        for entry in ("test", "missing"):
            with self.subTest(entry=entry), self.assertRaises(ValueError):
                self.profile(desktop="true", program='"/bin/sh"', desktop_entry=f'"{entry}"')

    def test_storage_contexts(self):
        context = "system_u:system_r:reader_t"
        self.assertEqual(self.profile(context=f'"{context}"')["context"], context)
        for field in ("context", "fscreate"):
            for value in ("invalid", "u::t", "u:r:t ", "u:r:" + "t" * 252):
                with self.subTest(field=field, value=value), self.assertRaises(ValueError):
                    self.profile(**{field: f'"{value}"'})

    def test_reject_invalid_sets(self):
        # ビット集合の包含を調べる。数値の大小だけでは判別できない。
        for fields in (dict(cap_bounding=0x80, cap_permitted=0x40),
                       dict(cap_permitted=0x80, cap_effective=0x40),
                       dict(cap_bounding=1 << 41), dict(cap_effective=-1)):
            with self.subTest(fields=fields), self.assertRaises(ValueError):
                self.profile(**fields)


if __name__ == "__main__":
    unittest.main()
