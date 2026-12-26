import sys
import tempfile
import unittest
from pathlib import Path

tests = Path(__file__).resolve().parent
sys.path.insert(0, str(tests.parent))
from compile import parse, validate_elf


class Profiles(unittest.TestCase):
    def profile(self, body):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "config.toml"
            path.with_name("test.c").touch()
            path.write_text('[service.a]\nimage="test.c"\n' + body)
            return parse(path)

    def test_virtio_input_owner(self):
        owner = 'virtio_input=true\n'
        self.profile(owner + 'provides=[{name="events",fd=5,capacity=8,rights=["RECV","WAIT"]}]')
        for invalid in ('virtio_input=1', owner + 'self=["SPAWN"]', owner + 'gpu=true',
                        owner + '[service.b]\nimage="test.c"\n' + owner,
                        *(owner + f'provides=[{{name="events",fd={fd},capacity=8,rights=["RECV"]}}]'
                          for fd in (13, 14))):
            with self.subTest(invalid=invalid), self.assertRaises(ValueError):
                self.profile(invalid)

    def test_gpu_owner(self):
        owner = 'self=["SPAWN"]\ngpu=true\n'
        self.profile(owner + '[service.net]\nimage="test.c"\nself=["SPAWN"]\nnetwork=true')
        for invalid in ('gpu=true', 'gpu=1', owner + 'storage=true', owner + 'network=true',
                        owner + '[service.b]\nimage="test.c"\n' + owner,
                        owner + 'provides=[{name="drm",fd=12,capacity=4,rights=["RECV"]}]'):
            with self.subTest(invalid=invalid), self.assertRaises(ValueError):
                self.profile(invalid)

    def test_order(self):
        plan = self.profile('after=["z"]\n[service.z]\nimage="test.c"')
        self.assertEqual(list(plan.order), ["z", "a"])
        self.assertEqual(len(set(plan.images.values())), 1)

    def test_session_manager(self):
        config = ('self=["SPAWN"]\nsessions={bytes=1024,pages=4}\n'
                  'provides=[{name="control",fd=7,capacity=4,rights=["RECV","WAIT"]}]')
        self.profile(config)
        for invalid in (config.replace("fd=7", "fd=6"), "storage=true\n" + config,
                        config.split("\n", 1)[1], config.replace("pages=4", "pages=0"),
                        config.replace(',"WAIT"', ''), config + '\n[service.b]\nimage="test.c"\n'
                        'uses=[{from="a.control",fd=5,rights=["SEND"]}]'):
            with self.subTest(invalid=invalid), self.assertRaises(ValueError):
                self.profile(invalid)

    def test_session_delegation(self):
        config = (
            'self=["SPAWN"]\nsessions={bytes=1024,pages=4}\n'
            'provides=[{name="control",fd=7,capacity=4,rights=["RECV","WAIT"]}]\n'
            'uses=[{from="b.ptmx",fd=8,rights=["TRANSFER","CALL"]}]\n'
            '[service.b]\nimage="test.c"\n'
            'provides=[{name="ptmx",fd=5,capacity=4,rights=["RECV","WAIT"]}]')
        self.profile(config)
        client = '\n[service.c]\nimage="test.c"\nuses=[{from="a.control",fd=5,rights=["CALL","TRANSFER"]}]'
        for invalid in (config.replace('"TRANSFER","CALL"', '"SEND","TRANSFER"'), config + client):
            with self.assertRaises(ValueError):
                self.profile(invalid)

    def test_storage(self):
        owner = 'storage=true\nself=["SPAWN"]\n'
        port = 'provides=[{name="files",fd=7,rights=["RECV","WAIT"],capacity=8}]'
        app = '\n[service.app]\nimage="/sbin/app.elf"\nloader="a.files"'
        plan = self.profile(owner + port + app)
        self.assertEqual(list(plan.order), ["a", "app"])
        self.assertNotIn("app", plan.images)
        for fd in (9, 10):
            with self.assertRaises(ValueError):
                self.profile(owner + port.replace("fd=7", f"fd={fd}"))
        for body in ("storage=true", owner + port.replace("fd=7", "fd=5"),
                     owner + app, owner + '[service.b]\nimage="test.c"\n' + owner):
            with self.subTest(body=body), self.assertRaises(ValueError):
                self.profile(body)

    def test_file_manager(self):
        owner = 'storage=true\nself=["SPAWN"]\n'
        port = 'provides=[{name="files",file_manager=true,fd=7,rights=["RECV","WAIT"],capacity=8}]'
        client = '\n[service.app]\nimage="test.c"\nuses=[{from="a.files",fd=5,rights=["CALL"]}]'
        self.assertEqual(list(self.profile(owner + port + client).order), ["a", "app"])
        extra = client.replace('fd=5', 'fd=9,file_rights=["GETDENTS","REMOVE","SETATTR","RENAME"]')
        self.profile(owner + port + extra)
        delegated = client.replace('"CALL"', '"CALL","TRANSFER"')
        self.profile(owner + port + delegated)
        with self.assertRaises(ValueError):
            self.profile(owner + port.replace("file_manager=true,", "") + delegated)
        duplicate = client.replace('}]', '},{from="a.files",fd=6,rights=["CALL"]}]')
        for body in (owner + port + duplicate, owner + port + extra.replace("REMOVE", "SPAWN"),
                     owner + port.replace("file_manager=true,", "") + extra,
                     port, owner + port.replace("fd=7", "fd=8"),
                     owner + port.replace(',"WAIT"', ''),
                     owner + port.replace('["RECV","WAIT"]', '1'),
                     owner + port + client.replace('"CALL"', '"CALL","SEND"')):
            with self.subTest(body=body), self.assertRaises(ValueError):
                self.profile(body)

    def test_policy_endpoint(self):
        config = (
            'storage=true\nself=["SPAWN"]\n'
            'provides=[{name="files",file_manager=true,fd=7,rights=["RECV","WAIT"],capacity=8}]\n'
            '[service.manager]\nimage="test.c"\n'
            'uses=[{from="a.files",fd=9,rights=["CALL"],file_rights=["IDENTITY"]},'
            '{from="a.files",fd=12,rights=["CALL","TRANSFER"],file_rights=["POLICY"]}]'
        )
        self.profile(config)
        for invalid in (config.replace('"POLICY"', '"POLICY","SELINUX"'),
                        config.replace('"POLICY"', '"POLICY","IDENTITY"'),
                        config.replace('"IDENTITY"', '"POLICY"')):
            with self.subTest(invalid=invalid), self.assertRaises(ValueError):
                self.profile(invalid)

    def test_invalid(self):
        for body in ('after=["a"]', 'after=["absent"]', 'cpu=true', 'self=["MAP"]',
                     'other=1', 'restart={attempts=1}', 'ready_timeout_ms=0',
                     'uses=[{from="a.missing",fd=5,rights=["CALL"]}]',
                     'provides=[{name="p",fd=4,rights=["RECV"],capacity=1}]',
                     'provides=[{name="p",fd=5,rights=["SEND"],capacity=1}]'):
            with self.subTest(body=body), self.assertRaises(ValueError):
                self.profile(body)

    def test_fd_budget(self):
        ports = ['{name="p%d",fd=%d,rights=["RECV"],capacity=1}' % (i, 5+i)
                 for i in range(12)]
        self.profile("provides=[" + ",".join(ports[:11]) + "]")
        with self.assertRaisesRegex(ValueError, "FD limit"):
            self.profile("provides=[" + ",".join(ports) + "]")
        with self.assertRaisesRegex(ValueError, "duplicate FD"):
            self.profile("provides=[" + ",".join([ports[0]] * 2) + "]")

    def test_elf(self):
        with self.assertRaises(ValueError):
            validate_elf(tests / "fixture.c")


if __name__ == "__main__":
    unittest.main()
