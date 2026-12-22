"""Builds the GameCube hook generator for the PC and runs the generated code on a small PowerPC interpreter.

It checks the generated instructions, not Dolphin's own translation of them.
Needs Windows, Visual Studio and the Python package capstone: python include/dolphin/tests/run.py
"""
import ctypes as C
import os
import random
import struct
import subprocess
import unittest
from pathlib import Path

import capstone

INCLUDES = Path(__file__).resolve().parents[2]
OUT = Path(os.environ.get('DOLPHIN_HOOKS_OUT', Path(os.environ['TEMP']) / 'dolphin-hooks'))
OK, INVALID, UNSUPPORTED, RANGE, MEMORY, CONFLICT = range(6)
M = 0xFFFFFFFF
STOP = 0x80700000       # the interpreter ends when it gets here


def signed(value, bits):
    value &= (1 << bits) - 1
    return value - (value >> bits - 1 << bits)


def build():
    OUT.mkdir(parents=True, exist_ok=True)
    vswhere = os.environ['ProgramFiles(x86)'] + r'\Microsoft Visual Studio\Installer\vswhere.exe'
    vs = subprocess.run([vswhere, '-latest', '-prerelease', '-property', 'installationPath'], capture_output=True, text=True).stdout.strip()
    dll = OUT / 'native.dll'
    command = f'call "{vs}\\VC\\Auxiliary\\Build\\vcvars64.bat" >nul && cl /nologo /std:c++20 /W4 /WX /EHsc /LD /I"{INCLUDES}" "{Path(__file__).with_name("native.cpp")}" /Fe:"{dll}" /Fo:"{OUT}\\\\"'
    subprocess.run(command, shell=True, check=True, stdout=subprocess.DEVNULL)
    return C.CDLL(str(dll))


class CPU:
    """The instructions the generator writes, and a few for the code it moves"""

    def __init__(self, seed=1):
        rng = random.Random(seed)
        self.mem = {}
        self.r = [rng.getrandbits(32) for _ in range(32)]
        self.r[1] = 0x80600000
        self.f = [(rng.uniform(-1e6, 1e6), struct.unpack('>f', struct.pack('>f', rng.uniform(-1e3, 1e3)))[0]) for _ in range(32)]
        self.lr, self.ctr, self.cr, self.xer = STOP, rng.getrandbits(32), rng.getrandbits(32), rng.getrandbits(32) & 0xE000007F
        self.fpscr, self.gqr0 = rng.getrandbits(32), 0x00070007
        self.calls = {}
        self.pc = 0
        self.trace = []

    def state(self):
        return list(self.r), list(self.f), self.lr, self.ctr, self.cr, self.xer, self.fpscr, self.gqr0

    def load(self, address):
        return self.mem.get(address, 0)

    def store(self, address, value):
        assert address % 4 == 0
        self.mem[address] = value & M

    def put(self, address, words):
        for i, word in enumerate(words):
            self.store(address + i * 4, word)

    def load_double(self, a):
        return struct.unpack('>d', struct.pack('>II', self.load(a), self.load(a + 4)))[0]

    def store_double(self, a, value):
        high, low = struct.unpack('>II', struct.pack('>d', value))
        self.store(a, high), self.store(a + 4, low)

    def run(self, pc, limit=2000):
        self.pc = pc
        while self.pc != STOP:
            limit -= 1
            assert limit, 'does not end'
            if self.pc in self.calls:
                self.trace.append(self.pc)
                self.calls[self.pc](self)
                self.pc = self.lr & ~3
                continue
            assert self.pc in self.mem, 'runs into nothing at %08X' % self.pc
            self.step(self.mem[self.pc])
        return self

    def condition(self, w):
        bo, bi = w >> 21 & 31, w >> 16 & 31
        if not bo & 4:
            self.ctr = self.ctr - 1 & M
        counted = bo & 4 or (self.ctr != 0) != bool(bo & 2)
        return bool(counted and (bo & 16 or (self.cr >> 31 - bi & 1) == bo >> 3 & 1))

    def step(self, w):
        op, d, a, b = w >> 26, w >> 21 & 31, w >> 16 & 31, w >> 11 & 31
        imm, base = signed(w, 16), self.r[a] if a else 0
        r, at, following = self.r, self.pc, self.pc + 4 & M
        if op == 14: r[d] = base + imm & M
        elif op == 15: r[d] = base + (imm << 16) & M
        elif op == 24: r[a] = r[d] | w & 0xFFFF
        elif op == 11:
            x = signed(r[a], 32); self.cr = self.cr & ~(0xF << 28 - 4 * (d >> 2)) | (8 if x < imm else 4 if x > imm else 2) << 28 - 4 * (d >> 2)
        elif op == 32: r[d] = self.load(base + imm & M)
        elif op == 36: self.store(base + imm & M, r[d])
        elif op == 37: self.store(r[a] + imm & M, r[d]); r[a] = r[a] + imm & M
        elif op == 46:
            for i in range(d, 32): r[i] = self.load(base + imm + (i - d) * 4 & M)
        elif op == 47:
            for i in range(d, 32): self.store(base + imm + (i - d) * 4 & M, r[i])
        elif op == 50: self.f[d] = (self.load_double(base + imm & M), self.f[d][1]); self.raw = self.load(base + imm + 4 & M)
        elif op == 54:
            if self.f[d][0] is None: self.store(base + imm + 4 & M, self.fpscr)
            else: self.store_double(base + imm & M, self.f[d][0])
        elif op in (56, 60):
            assert not w >> 12 & 15 and self.gqr0 & 0x00070007 == 0, 'converted by the wrong register'
            offset = base + signed(w, 12) & M
            if op == 60:
                first = 0.0 if self.f[d][0] is None else self.f[d][0]
                self.store(offset, struct.unpack('>I', struct.pack('>f', first))[0]); self.store(offset + 4, struct.unpack('>I', struct.pack('>f', self.f[d][1]))[0])
            else:
                self.f[d] = tuple(struct.unpack('>f', struct.pack('>I', self.load(offset + i)))[0] for i in (0, 4))
        elif op == 63 and w & 0x7FF == 0x48E: self.f[d] = (None, self.f[d][1])      # mffs
        elif w == 0xFDFE058E: self.fpscr = self.raw                                 # mtfsf 255, f0 after its lfd
        elif op == 18:
            if w & 1: self.lr = following
            following = (0 if w & 2 else at) + signed(w & 0x3FFFFFC, 26) & M
        elif op == 16:
            taken = self.condition(w)
            if w & 1: self.lr = following
            if taken: following = (0 if w & 2 else at) + signed(w & 0xFFFC, 16) & M
        elif op == 19 and (w >> 1 & 0x3FF) in (16, 528):
            target = self.lr if w >> 1 & 0x3FF == 16 else self.ctr
            taken = self.condition(w)
            if w & 1: self.lr = following
            if taken: following = target & ~3
        elif op == 31 and w >> 1 & 0x3FF == 339:
            spr = a | b << 5; r[d] = {1: self.xer, 8: self.lr, 9: self.ctr, 912: self.gqr0}[spr]
        elif op == 31 and w >> 1 & 0x3FF == 467:
            setattr(self, {1: 'xer', 8: 'lr', 9: 'ctr', 912: 'gqr0'}[a | b << 5], r[d])
        elif op == 31 and w >> 1 & 0x3FF == 19: r[d] = self.cr
        elif op == 31 and w >> 1 & 0x3FF == 144: assert w >> 12 & 0xFF == 0xFF; self.cr = r[d]
        elif op == 31 and w >> 1 & 0x3FF == 266: r[d] = r[a] + r[b] & M
        elif op == 31 and w >> 1 & 0x3FF == 444: r[a] = r[d] | r[b]
        else: raise AssertionError('unknown instruction %08X at %08X' % (w, at))
        self.pc = following


SITE, CODE, FAR = 0x80100000, 0x80F00000, 0x90000000


def swap(words):
    return [struct.unpack('<I', struct.pack('>I', w))[0] for w in words]


def generate(name, address, *arguments, words, site=SITE, capacity=256, extra=()):
    out, size = (C.c_uint32 * 256)(), C.c_uint32()
    data = (C.c_uint32 * len(words))(*swap(words))
    before = arguments
    status = getattr(NATIVE, name)(out, C.c_uint32(address), capacity, *before, data, C.c_uint32(site), len(words), *extra, C.byref(size))
    return status, swap(out[:size.value])


def branch(at, to, link=0):
    return 0x48000000 | to - at & 0x3FFFFFC | link


def bc(bo, bi, distance, link=0):
    return 0x40000000 | bo << 21 | bi << 16 | distance & 0xFFFC | link


def run_original(words, prepare, site=SITE, seed=1):
    cpu = CPU(seed); prepare(cpu); cpu.put(site, words); cpu.put(site + len(words) * 4, [branch(site + len(words) * 4, STOP)])
    return cpu.run(site)


class Hooks(unittest.TestCase):
    def same(self, a, b, lr=True):
        x, y = a.state(), b.state()
        for i, name in enumerate(('registers', 'floats', 'LR', 'CTR', 'CR', 'XER', 'FPSCR', 'GQR0')):
            if name != 'LR' or lr:
                self.assertEqual(x[i], y[i], name)

    def test_encoders(self):
        out = (C.c_uint32 * 128)(); count = NATIVE.Encoded(out)
        cs = capstone.Cs(capstone.CS_ARCH_PPC, capstone.CS_MODE_32 | capstone.CS_MODE_BIG_ENDIAN)
        got = []
        for w in swap(out[:count]):
            text = [i.mnemonic + ' ' + i.op_str for i in cs.disasm(struct.pack('>I', w), 0x1000)]
            got.append(text[0].strip() if text else '%08X' % w)
        expected = ['nop', 'blr', 'li r3, -5', 'add r3, r4, r5', 'addi r3, r4, -8', 'ori r12, r12, 0xbeef', 'lis r12, -0x7edd', 'mfcr r0', 'mtcrf 0xff, r7|mtcr r7',
                    'mflr r0', 'mtlr r31', 'mfctr r4', 'mtctr r12', 'mfxer r9', 'mtxer r10', 'mfspr r0, 0x390', 'mtspr 0x390, r5', 'bctr', 'bctrl',
                    'b 0x2000', 'bl 0', 'lwz r3, -4(r1)', 'stw r3, 0x20(r1)', 'stwu r1, -0x40(r1)', 'lmw r2, 0x18(r1)', 'stmw r2, 0x18(r1)',
                    'lfd f31, 0x198(r1)', 'stfd f14, 0x10(r1)', '', '', 'mffs f0', 'fadd f1, f2, f3', 'fsub f1, f2, f3',
                    'fmul f1, f2, f3', 'fdiv f1, f2, f3', 'fadds f1, f2, f3', 'fsubs f1, f2, f3', 'fmuls f1, f2, f3', 'fdivs f1, f2, f3', 'fmr f1, f2',
                    'subf r3, r4, r5', 'mr r3, r4', 'mullw r3, r4, r5', 'extsh r3, r4', 'divw r3, r4, r5', 'fmadds f1, f2, f3, f4']
        self.assertEqual(len(expected), len(got))
        for want, have in zip(expected, got):
            if want:
                self.assertIn(have, want.split('|'))
        self.assertEqual(swap(out[28:30]), [0xE1A100E8, 0xF3E10298])       # psq_l f13, 232(r1), 0, 0 / psq_st f31, 664(r1), 0, 0

    def test_branch_target(self):
        self.assertEqual(NATIVE.Target(branch(SITE, SITE - 0x1000, 1), SITE) & M, SITE - 0x1000)
        self.assertEqual(NATIVE.Target(bc(12, 2, -8), SITE) & M, SITE - 8)
        self.assertEqual(NATIVE.Target(0x48000102, SITE) & M, 0x100)
        self.assertEqual(NATIVE.Target(0x60000000, SITE), 0)

    def test_moved_conditions(self):
        # Every kind of condition, taken and not, near and far, forwards and backwards
        for bo in (0, 2, 4, 8, 10, 12, 16, 18, 20):
            for link in (0, 1):
                for distance in (0x40, -0x40):
                    for ctr in (1, 2):
                        for cr in (0, M):
                            for code in (CODE, FAR):
                                if code == FAR and not link:
                                    continue
                                words = [bc(bo, 2, distance, link)]

                                def prepare(cpu):
                                    cpu.ctr, cpu.cr = ctr, cr
                                    cpu.calls[SITE + distance & M] = lambda c: c.r.__setitem__(3, c.r[3] + 1 & M)
                                    if not link:
                                        cpu.lr = STOP
                                a = run_original(words, prepare)
                                status, moved = generate('Trampoline', code, words=words)
                                self.assertEqual(status, OK)
                                b = CPU(); prepare(b); b.put(code, moved); b.put(SITE + 4, [branch(SITE + 4, STOP)])
                                b.run(code)
                                if code == FAR:         # calls through r12 and CTR, which a function doesn't keep
                                    a.r[12] = b.r[12]; a.ctr = b.ctr
                                self.same(a, b, lr=not link)
                                self.assertEqual(a.trace, b.trace)

    def test_branches_between_moved_instructions(self):
        # li r3, 0 / addi r3, r3, 1 / bdnz -4 / bl +outside / beq +8 (over) / li r4, 7 / li r5, 9
        words = [0x38600000, 0x38630001, bc(16, 0, -4), branch(SITE + 12, SITE + 0x800, 1), bc(12, 2, 8), 0x38800007, 0x38A00009]
        for cr in (0, M):
            def prepare(cpu):
                cpu.ctr, cpu.cr = 5, cr
                cpu.calls[SITE + 0x800] = lambda c: c.r.__setitem__(6, 42)
            a = run_original(words, prepare)
            status, moved = generate('Trampoline', CODE, words=words)
            self.assertEqual(status, OK)
            b = CPU(); prepare(b); b.put(CODE, moved); b.put(SITE + 28, [branch(SITE + 28, STOP)]); b.run(CODE)
            self.same(a, b, lr=False)
            self.assertEqual(b.r[3], 5)

    def test_far_trampoline(self):
        # stwu r1, -32(r1): r12 and CTR are free at the start of a function
        status, moved = generate('Trampoline', FAR, words=[0x9421FFE0])
        self.assertEqual((status, len(moved)), (OK, 5))
        b = CPU(); b.put(FAR, moved); b.put(SITE + 4, [branch(SITE + 4, STOP)]); b.run(FAR)
        self.assertEqual(b.r[1], 0x80600000 - 32)
        # but not when the moved instruction sets them
        for word in (0x7D8903A6, 0x7C0903A6, 0x3D808000):
            self.assertEqual(generate('Trampoline', FAR, words=[word])[0], RANGE)

    def test_unsupported(self):
        for word in (0x44000002, 0x4C000064, 0x48000001):       # sc, rfi, a call of itself
            self.assertEqual(generate('Trampoline', CODE, words=[word])[0], UNSUPPORTED, hex(word))
        self.assertEqual(generate('Trampoline', CODE, words=[bc(20, 31, 4, 1), 0x7C6802A6])[0], UNSUPPORTED)
        self.assertEqual(generate('Trampoline', CODE, words=[0x60000000] * 17)[0], INVALID)
        self.assertEqual(generate('Trampoline', CODE, words=[0x60000000], site=SITE + 2)[0], INVALID)
        self.assertEqual(generate('Trampoline', CODE, words=[0x60000000] * 4, capacity=3)[0], MEMORY)

    def mid(self, words, code, floats, original, change=None, seed=1):
        callback = CODE + 0x100000
        def prepare(cpu):
            cpu.calls[SITE + 0x800] = lambda c: c.r.__setitem__(6, 42)
        def hook(cpu):
            self.assertEqual(cpu.r[1] % 16, 0)
            self.assertEqual(cpu.load(cpu.r[3] + 4), before.r[1])
            self.assertEqual([cpu.load(cpu.r[3] + 4 * i) for i in range(32)], before.r)
            self.assertEqual([cpu.load(cpu.r[3] + 128 + 4 * i) for i in range(4)], [before.lr, before.ctr, before.cr, before.xer])
            if floats:
                self.assertEqual([cpu.load_double(cpu.r[3] + 144 + 8 * i) for i in range(32)], [f[0] for f in before.f])
            if change:
                change(cpu, cpu.r[3])
            # everything a function may change, and with the floats saved all of them
            for i in (0, *range(3, 13)): cpu.r[i] = 0xDEAD0000 + i
            cpu.ctr, cpu.cr, cpu.xer = 1, 2, 3
            if floats:
                cpu.f = [(1.5, 2.5)] * 32; cpu.fpscr = 0x55; cpu.gqr0 = 0x12340000
        before = CPU(seed); prepare(before)
        status, code_words = generate('Mid', code, C.c_uint32(callback), words=words, extra=(floats, original))
        self.assertEqual(status, OK)
        cpu = CPU(seed); prepare(cpu); cpu.calls[callback] = hook
        cpu.put(code, code_words); end = SITE + len(words) * 4; cpu.put(end, [branch(end, STOP)])
        cpu.run(code)
        self.assertIn(callback, cpu.trace)
        return cpu, run_original(words if original else [], prepare, site=SITE, seed=seed) if original else before

    def test_mid_keeps_everything(self):
        for seed in range(1, 6):
            for floats in (0, 1):
                for words in ([0x38600007], [branch(SITE, SITE + 0x800, 1)], [bc(20, 0, 8), 0x38600001], [0x9421FFE0, 0x7C0802A6]):
                    cpu, original = self.mid(words, CODE, floats, 1, seed=seed)
                    self.same(original, cpu, lr=words[0] & 0xFC000003 != 0x48000001)

    def test_mid_replaces(self):
        cpu, before = self.mid([0x38600007], CODE, 1, 0)
        self.same(before, cpu)

    def test_mid_changes(self):
        def change(cpu, context):
            cpu.store(context + 4 * 30, 120); cpu.store(context, 11); cpu.store(context + 128, STOP); cpu.store(context + 132, 77)
            cpu.store(context + 136, 0x12345678); cpu.store_double(context + 144 + 8 * 31, 3.25)
        cpu, before = self.mid([0x60000000], CODE, 1, 1, change)
        self.assertEqual((cpu.r[30], cpu.r[0], cpu.ctr, cpu.cr, cpu.f[31][0]), (120, 11, 77, 0x12345678, 3.25))
        self.assertEqual(cpu.f[31][1], before.f[31][1])
        self.assertEqual(cpu.r[1], before.r[1])

    def test_mid_out_of_range(self):
        # Nothing is free in the middle of a function, so a far one is refused
        self.assertEqual(generate('Mid', FAR, C.c_uint32(FAR + 0x1000), words=[0x60000000], extra=(0, 1))[0], RANGE)


if __name__ == '__main__':
    NATIVE = build()
    unittest.main(verbosity=1)
