import unittest
from unittest.mock import patch
from check_kernel_scalar_codegen import audit, INLINE_BOUNDARIES, read_inline_chains

class ScalarGate(unittest.TestCase):
    def check(self, opcode, args='', name='indirect.callback'):
        return audit({16:[(16,opcode,args)]},{name:16}, roots=())[0]
    def test_scalar(self):
        self.assertEqual(self.check('mov','%rax,%r12'), [])
    def test_all_simd_families(self):
        for op,args in [('movaps','%xmm0,%xmm1'),('pxor','%mm0,%mm0'),
                        ('vmovdqa','%ymm0,%ymm1'),('kmovq','%k0,%rax'),
                        ('fld1',''),('vzeroupper',''),('ldmxcsr','(%rax)')]:
            with self.subTest(op=op): self.assertTrue(self.check(op,args))
    def test_boundary_is_instruction_not_body_exemption(self):
        self.assertFalse(self.check('xsave64','(%rax)','saveCurrentThreadXState'))
        self.assertTrue(self.check('pxor','%xmm0,%xmm0','saveCurrentThreadXState'))
        self.assertTrue(self.check('xrstor64','(%rax)','saveCurrentThreadXState'))
    def test_unreviewed_state_boundary(self):
        self.assertTrue(self.check('xsave64','(%rax)'))
    def test_missing_roots(self):
        self.assertTrue(audit({}, {})[0])
    def test_inlined_boundary_requires_exact_owner_opcode_and_chain(self):
        for (owner, opcode), chain in INLINE_BOUNDARIES.items():
            with self.subTest(owner=owner):
                bodies = {16: [(16, opcode, '(%rsi)')]}
                names = {owner: 16}
                self.assertFalse(audit(bodies, names, roots=(), inline_chains={16: chain})[0])
                for bad in ({}, {16: chain[:-1]}, {16: ('??',)},
                            {16: tuple(reversed(chain))}, {20: chain}):
                    self.assertTrue(audit(bodies, names, roots=(), inline_chains=bad)[0])
                self.assertTrue(audit(bodies, {'unreviewed.owner': 16}, roots=(),
                                      inline_chains={16: chain})[0])
                self.assertTrue(audit({16: [(16, 'fxrstor64', '(%rsi)')]}, names,
                                      roots=(), inline_chains={16: chain})[0])
                bodies[16].append((20, 'pxor', '%xmm0,%xmm0'))
                self.assertTrue(audit(bodies, names, roots=(), inline_chains={16: chain})[0])
    def test_inline_metadata_preserves_address_and_complete_call_order(self):
        text = '0x0000000000000010\ninner\na.zig:1\nouter\nb.zig:2\n0x0000000000000020\n??\n??:0\n'
        with patch('check_kernel_scalar_codegen.subprocess.check_output', return_value=text):
            self.assertEqual(read_inline_chains('fixture.elf', {16, 32}),
                             {16: ('inner', 'outer'), 32: ('??',)})
if __name__ == '__main__': unittest.main()
