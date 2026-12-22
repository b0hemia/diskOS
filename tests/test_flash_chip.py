# SPDX-License-Identifier: GPL-3.0-or-later
"""The flash chip decides what a page's status means (flash/nand_chip.h, issue #76): the writer, the probe and the gate
build of flash/my_write6.c on the host against tests/nand_writer_sim.h with a GD5F2GM7 (C8 92), an XT26G02C (0B 12) and a
chip nobody knows.

A block of an XT26G02C whose pages always need 2, 6 or 10 corrected bits is a good block for FiiO's kernel. The writer
before this rule stopped there with F103; test_break_it puts its rule back and shows that."""
import hashlib
import os
import random
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))
from diskos_installer import basegate, bundle, flasher, flashresult  # noqa: E402
from diskos_installer.errors import DEVICE_RESULT_CODES  # noqa: E402

PAGE, RAW, NLOG, START = 2048, 2112, 6, 80
BLOCK = 64 * PAGE
OK, F103 = 0x600DF10C, 0xDEAD0003
MAIN = r"""
#include "my_write6.c"
static unsigned char *loadf(const char *p){ FILE *f=fopen(p,"rb"); long n; unsigned char *b; if(!f) exit(3);
 fseek(f,0,SEEK_END); n=ftell(f); rewind(f); b=malloc(n+1); if(fread(b,1,n,f)!=(size_t)n) exit(3); fclose(f); return b; }
static u32 dbgbuf[256];
int main(int c,char **v){ FILE *o; if(c!=6) return 3; sim_load(v[1]); sim_out=v[2]; sim_init();
 sim_dbg=dbgbuf; sim_blob=(const volatile u32*)loadf(v[3]); sim_src=loadf(v[4]); my_write(); sim_save();
 o=fopen(v[5],"wb"); fwrite(dbgbuf,1,1024,o); fclose(o); printf("OPS %d A0 %u B0 %u\n",sim_ops,sim_a0,sim_b0); return 0; }
"""


def compile_writer(out, source_dir, flags, nlog=NLOG, sanitize=True):
    main = Path(str(out) + '.c')
    main.write_text(MAIN)
    subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu11', '-O1' if sanitize else '-O2', '-g', '-w',
                    *(['-fsanitize=address,undefined', '-fno-sanitize-recover=all'] if sanitize else []),
                    '-DHOST_SIM="nand_writer_sim.h"', '-DNLOGBLOCKS=%d' % nlog, *flags, '-I', str(source_dir),
                    '-I', str(ROOT / 'flash'), '-I', str(ROOT / 'tests'), str(main), '-o', str(out)], check=True)


def sim_base(rnd):
    """(pages, catalogue entry) of three small base partitions."""
    body = rnd.randbytes(3000)
    squash = bytearray(rnd.randbytes(8192))
    squash[0:4], squash[40:48] = b'hsqs', struct.pack('<Q', 8000)
    parts = {'main_kernel': struct.pack('>IIII', 0x27051956, 0, 0, len(body)) + bytes(48) + body,
             'recovery_kernel': struct.pack('>IIII', 0x27051956, 0, 0, len(body)) + bytes(48) + body[::-1],
             'recovery_rootfs': bytes(squash)}
    pages = {}
    for part, data in parts.items():
        first = basegate.PART_BLOCKS[part][0] * 64
        for i in range(0, len(data), PAGE):
            pages[first + i // PAGE] = data[i:i + PAGE].ljust(RAW, b'\xff')
    return pages, dict({k: (len(d), hashlib.sha256(d).hexdigest()) for k, d in parts.items()}, id='sim', name='SIM')


def write_array(path, nand):
    with open(path, 'wb') as f:
        for p, d in nand.items():
            f.write(struct.pack('<I', p) + d)


def read_array(path):
    d = Path(path).read_bytes()
    return {struct.unpack_from('<I', d, i)[0]: d[i + 4:i + 4 + RAW] for i in range(0, len(d), 4 + RAW)}


class Writer:
    """The real writer source on the host: one directory, the made-up base, the image and the built programs."""
    def __init__(self, test):
        self.tmp = tempfile.TemporaryDirectory(prefix='chip-')
        test.addClassCleanup(self.tmp.cleanup)
        self.dir = Path(self.tmp.name)
        rnd = random.Random(76)
        self.image = rnd.randbytes(NLOG * BLOCK)
        (self.dir / 'image').write_bytes(self.image)
        self.base, entry = sim_base(rnd)
        old = rnd.randbytes(PAGE)
        for p in range(START * 64, (START + 12) * 64):
            self.base[p] = old + b'\xff' * 64
        with mock.patch.dict(basegate.CATALOGUE, {'sim': entry}):
            self.plan = basegate.build_plan('sim', self.dir / 'image')
        compile_writer(self.dir / 'normal', ROOT / 'flash', [])

    def nand(self, marked=()):
        n = dict(self.base)
        n.update({b * 64 + p: bytes(RAW) for b in marked for p in range(64)})
        return n

    def run_writer(self, nand, faults, which, plan=None, cut=''):
        """The debug words, or None when the power went (cut = the number of the erase or program)."""
        write_array(self.dir / 'in', nand)
        (self.dir / 'plan').write_bytes(self.plan if plan is None else plan)
        r = subprocess.run([str(self.dir / which)] + [str(self.dir / x) for x in ('in', 'out', 'plan', 'image', 'dbg')],
                           capture_output=True, text=True, timeout=120, env=dict(os.environ, SIM_FAULTS=faults, SIM_CUT=str(cut)))
        if r.returncode != (0 if cut == '' else 9):
            raise AssertionError(r.stderr[-2000:])
        self.after = read_array(self.dir / 'out')
        if cut != '':
            return None
        self.raw = (self.dir / 'dbg').read_bytes()
        self.ops, self.a0, self.b0 = (int(r.stdout.split()[i]) for i in (1, 3, 5))
        return struct.unpack('<256I', self.raw)

    def written(self):
        """The rootfs area as the stock kernel reads it: the blocks without a mark, in order."""
        blank = b'\xff' * RAW
        good = [b for b in range(START, START + 70) if self.after.get(b * 64, blank)[2048] == 0xFF][:NLOG]
        return b''.join(self.after.get(b * 64 + p, blank)[:PAGE] for b in good for p in range(64))


GM7, XT26, NOBODY = 'c8927f7f', '0b120012', 'efaa2100'
CHIP = {GM7: 1, XT26: 2, NOBODY: 0}
UNREADABLE, SURVEY, GATE_OK, PROBED = 0xDEAD000B, 0xDEAD0013, 0x6A7E0000, 0x9A7E0B5E
KERNEL_PAGE, RECOVERY_PAGE = 16 * 64 + 1, 1168 * 64 + 2


def refused(chip, nibble):
    """The rule in this test's own words."""
    if chip == XT26:
        return nibble == 15
    return nibble & 3 == 2


class FlashChip(unittest.TestCase):
    maxDiff = None

    @classmethod
    def setUpClass(cls):
        cls.t = Writer(cls)
        cls.dir = cls.t.dir
        for name, flag in (('gate', '-DGATE_ONLY'), ('probe', '-DPROBE_ONLY')):
            compile_writer(cls.dir / name, ROOT / 'flash', [flag])

    def run_writer(self, chip, faults, which='normal', id2=None, **kw):
        env = {'SIM_ID': chip, **({} if id2 is None else {'SIM_ID2': id2})}
        nand = kw.pop('nand', None) or self.t.nand()
        os.environ.update(env)
        try:
            w = self.t.run_writer(nand, faults, which, **kw)
        finally:
            for k in env:
                del os.environ[k]
        self.raw = self.t.raw
        return w

    def is_image(self):
        return self.t.written() == self.t.image

    def text(self):
        out = flashresult.chip_lines(self.raw) + flashresult.try_lines(self.raw)
        '\n'.join(out).encode('ascii')
        return '\n'.join(out)

    # ---- the rule, for every chip and every value
    def test_every_value_in_the_normal_writer(self):
        for chip in CHIP:
            for n in range(16):
                with self.subTest(chip=chip, n=n):
                    w = self.run_writer(chip, 'nib%x:84:9:-1' % n)
                    self.assertEqual((w[122], w[123]), (struct.unpack('<I', bytes.fromhex(chip))[0], 0x100 | CHIP[chip]))
                    if refused(chip, n):
                        self.assertEqual((w[16], w[17], w[18], w[32], w[33]), (F103, 84, 4, 6, 84))
                        self.assertEqual(w[104:122], (0x51000009, n << 4 | 1 << 24 | 3 << 26, 0) * 6)
                        self.assertIn('last of 6 tries: verify page 9: uncorrectable page, all its bytes are right (status 0x%X0'
                                      % n, flashresult.block_failure(self.raw))
                    else:
                        self.assertEqual((w[16], w[17], w[32], w[104:122]), (OK, 0, 0, (0,) * 18))
                        self.assertTrue(self.is_image())
                        self.assertTrue(flashresult.classify_readback(self.raw, NLOG)['ok'])
                        self.assertEqual(flashresult.block_failure(self.raw), '')
                        self.assertEqual(w[124:126], (n | 1 << 8, n > 8) if chip == XT26 and n else (0, 0))

    def test_every_value_in_the_base_check(self):
        """The three base partitions: a kernel page that cannot be read refuses, one of the recovery system is surveyed."""
        for which, good in (('gate', GATE_OK), ('probe', PROBED), ('normal', OK)):
            for chip in CHIP:
                for n in range(16):
                    for page, bad in ((KERNEL_PAGE, UNREADABLE), (RECOVERY_PAGE, PROBED if which == 'probe' else SURVEY)):
                        with self.subTest(which=which, chip=chip, n=n, page=page):
                            w = self.run_writer(chip, 'nib%x:%d:%d:-1' % (n, page // 64, page % 64), which)
                            self.assertEqual(hex(w[16]), hex(bad if refused(chip, n) else good))
                            self.assertEqual(w[224], int(refused(chip, n) and page == RECOVERY_PAGE))
                            self.assertEqual(w[161], int(not refused(chip, n) and (n if chip == XT26 else n & 3) > 0))
                            self.assertEqual(w[123], 0x100 | CHIP[chip])
                            if which != 'normal' or refused(chip, n):
                                self.assertEqual((self.t.ops, self.t.after), (0, self.t.nand()))
                                self.assertEqual((self.t.a0, self.t.b0), (0x38, 0x10))

    # ---- issue #76
    def test_a_block_that_always_needs_two_bits(self):
        for n in (2, 6, 10):
            w = self.run_writer(XT26, 'nib%x:83:-1:-1' % n)
            self.assertEqual((w[16], w[17], w[124], w[125]), (OK, 0, n | 64 << 8, 64 if n > 8 else 0))
            self.assertTrue(self.is_image())
            w = self.run_writer(GM7, 'nib%x:83:-1:-1' % n)
            self.assertEqual((w[16], w[17], w[18]), (F103, 83, 3))
        self.run_writer(XT26, 'nib2:83:-1:-1')
        self.assertEqual(self.text(), 'flash chip: ID 0B 12, XT26G02C\nmost corrected bits in one page: 2, in 64 page read(s)')
        self.run_writer(XT26, 'nib3:83:-1:-1,nib8:84:1:-1,nib8:85:1:-1,nib1:85:2:-1')
        self.assertIn('most corrected bits in one page: 8, in 2 page read(s)', self.text())
        self.run_writer(XT26, 'nibb:84:1:-1')
        self.assertIn('most corrected bits in one page: correction status 11, not described by the maker', self.text())
        self.assertIn('1 page read(s) had a correction status from 9 to 14', self.text())

    def test_not_correctable_and_wrong_bytes_still_fail(self):
        for faults, detail, flags, words in (
                ('nibf:84:3:-1', 1, 3, 'uncorrectable page, all its bytes are right (status 0xF0: not correctable)'),
                ('nibf:84:3:-1,flip:84:3:-1', 1, 1, 'uncorrectable page, bytes wrong from byte 100 ('),
                ('weak:84:3:-1', 1, 1, 'uncorrectable page, bytes wrong from byte 0 ('),
                ('flip:84:3:-1', 3, 1, 'wrong data at byte 100 ('),
                ('nib0:84:3:-1,flip:84:3:-1', 3, 1, '(status 0x00: no bit errors)'),
                ('nib1:84:3:-1,flip:84:3:-1', 3, 1, '(status 0x10: 1 bit corrected)'),
                ('nib2:84:3:-1,flip:84:3:-1', 3, 1, '(status 0x20: 2 bits corrected)'),
                ('nib9:84:3:-1,flip:84:3:-1', 3, 1, "(status 0x90: correction status 9, not described by the maker, accepted")):
            with self.subTest(faults=faults):
                w = self.run_writer(XT26, faults)
                self.assertEqual((w[16], w[17], w[32]), (F103, 84, 6))
                self.assertEqual((w[104] >> 24, w[104] & 255, w[105] >> 26 & 3), (0x50 | detail, 3, flags))
                self.assertIn(words, flashresult.block_failure(self.raw))
                self.assertTrue(flashresult.block_failure(self.raw).startswith('flash chip 0B 12, XT26G02C; block 84, '))
                self.assertIn('  try 6: verify page 3: ', self.text())
        w = self.run_writer(XT26, 'nibf:84:3:2')                                # passes on the third try, as before
        self.assertEqual((w[16], w[17], w[18], w[32]), (OK, 1, 3, 2))
        for fault, step, words in (('efail:84:-1:-1', 0x33, 'erase: erase failed (status 0x04)'),
                                   ('pfail:84:7:-1', 0x44, 'program page 7: program failed (status 0x08)'),
                                   ('terase:84:-1:-1', 0x31, 'erase: erase command completion unknown (status unknown)'),
                                   ('tload:84:-1:-1', 0x41, 'program page 0: data transfer failed (status unknown)'),
                                   ('tstat:84:2:-1', 0x45, 'program page 2: status not read (status unknown)')):
            with self.subTest(fault=fault):
                w = self.run_writer(XT26, fault)
                self.assertEqual((w[16], w[17], w[104] >> 24), (F103, 84, step))
                self.assertTrue(flashresult.block_failure(self.raw).endswith('last of 6 tries: ' + words),
                                flashresult.block_failure(self.raw))

    def test_marked_blocks_and_power_cuts(self):
        """Two marked blocks move the image as before; after a power cut anywhere a second run completes it."""
        marked, size = (81, 84), NLOG * 65
        for chip, faults in ((XT26, 'nib2:83:-1:-1,nib6:85:-1:-1'), (GM7, 'nib1:83:-1:-1')):
            w = self.run_writer(chip, faults, nand=self.t.nand(marked))
            self.assertEqual((w[16], w[10], w[20], w[40:42], self.t.ops), (OK, 2, 2, marked, size))
            self.assertTrue(self.is_image())
            for cut in (0, 1, 64, 65, 66, 130, 200, size - 66, size - 65, size - 1):
                with self.subTest(chip=chip, cut=cut):
                    self.assertIsNone(self.run_writer(chip, faults, nand=self.t.nand(marked), cut=cut))
                    self.assertFalse(self.is_image())
                    w = self.run_writer(chip, faults, nand=self.t.after)
                    self.assertEqual((w[16], w[10], self.t.ops), (OK, 2, size))
                    self.assertTrue(self.is_image())
                    self.assertEqual({p: d for p, d in self.t.after.items() if p // 64 in marked},
                                     {p: bytes(RAW) for b in marked for p in range(b * 64, b * 64 + 64)})

    # ---- the ID
    def test_the_id_answers(self):
        for first in ('ffffffff', '00000000', 'fail', GM7, NOBODY):               # a bad first pair: asked again
            w = self.run_writer(first + '/' + XT26, 'nib2:83:-1:-1')
            self.assertEqual((w[16], w[123]), (OK, 0x102), first)
        for other, shown in ((NOBODY, 'EF AA'), ('120b0012', '12 0B'), ('ff0b1200', 'FF 0B'), ('c8210000', 'C8 21')):
            w = self.run_writer(other, 'nib2:83:-1:-1')
            self.assertEqual((w[16], w[123]), (F103, 0x100))                     # today's behaviour, and named
            self.assertIn('flash chip: ID %s, not known to this installer; its page status was read by the rule for C8 92, as in '
                          'earlier versions (all four bytes: %s)' % (shown, other), self.text())
            self.assertIn('flash chip %s, not known to this installer; block 83' % shown, flashresult.block_failure(self.raw))
        # a readback without these words (another writer, or a refusal before the chip was asked) says nothing
        w = self.run_writer(XT26, '', plan=b'\0' * 272)
        self.assertEqual((w[122:126], self.text()), ((0,) * 4, ''))
        raw = bytearray(self.raw)
        struct.pack_into('<2I', raw, 122 * 4, 0x1200120B, 0x101)                 # words that contradict each other
        self.assertEqual(flashresult.chip_lines(bytes(raw)), [])
        self.assertEqual(flashresult.chip_lines(b''), [])

    def test_no_usable_id_is_refused_before_the_unlock(self):
        """Neither form of READ ID gives two equal answers that say something: nothing is unlocked, erased or written."""
        differ = '/'.join('0b%02x0012' % n for n in range(0x12, 0x19))
        differ2 = '/'.join('c8%02x7f7f' % n for n in range(0x92, 0x99))
        for ids, ids2 in (('ffffffff', None), ('00000000', None), ('fail', None), (differ, differ2),
                          ('/'.join([XT26, GM7] * 4), '/'.join([GM7, XT26] * 4)), ('fail/ffffffff/00000000/fail/' + XT26 + '/fail', 'fail'),
                          ('ffffffff', '00000000')):
            for which in ('normal', 'gate', 'probe'):
                with self.subTest(ids=ids, which=which):
                    w = self.run_writer(ids, 'nibf:83:-1:-1', which, id2=ids2)
                    self.assertEqual((hex(w[16]), hex(w[128]), w[123], w[172]), ('0xdead0015', '0xdead0015', 0x200, 0))
                    self.assertEqual((self.t.ops, self.t.after, self.t.a0, self.t.b0), (0, self.t.nand(), 0x38, 0x10))
                    self.assertEqual(w[131:161], (0,) * 30)                     # no page of the base was judged
                    self.assertEqual(self.text(), 'flash chip: ID unreadable or inconsistent; stopped before unlock')
                    self.assertEqual(flashresult.classify_readback(self.raw, NLOG)['kind'], 'E320')

    def test_only_the_two_id_bytes_have_to_repeat(self):
        """The maker and device bytes name the chip. What the chip sends after them may differ from read to read."""
        for code, status in (('0b12', 'nib2:83:-1:-1'), ('c892', '')):
            with self.subTest(code=code):
                w = self.run_writer('/'.join('%s%02x%02x' % (code, n, 255 - n) for n in range(7)), status, id2='fail')
                self.assertEqual((hex(w[16]), w[123] >> 8), (hex(OK), 1))
                self.assertIn({'0b12': 'XT26G02C', 'c892': 'GD5F2GM7'}[code], self.text())
        for ids in ('ffff0012/ffff0013', '00000012/00000013'):                   # no answer in the two bytes that count
            with self.subTest(ids=ids):
                w = self.run_writer('/'.join([ids] * 4), '', id2='/'.join([ids] * 4))
                self.assertEqual((hex(w[16]), self.t.ops), ('0xdead0015', 0))

    def test_the_stock_kernels_way_is_the_second_way(self):
        """A chip that answers only READ ID with an address byte, as FiiO's kernels send it, installs as before."""
        for bad in ('ffffffff', '00000000', 'fail', '/'.join('0b%02x0012' % n for n in range(0x12, 0x19))):
            for chip, nib2 in ((GM7, F103), (XT26, OK), (NOBODY, F103)):
                with self.subTest(bad=bad, chip=chip):
                    for faults, want in (('', OK), ('nib2:83:-1:-1', nib2)):
                        w = self.run_writer(bad, faults, id2=chip)
                        self.assertEqual((w[16], w[122], w[123]),
                                         (want, struct.unpack('<I', bytes.fromhex(chip))[0], 0x100 | CHIP[chip]))
                    self.assertEqual(self.is_image(), nib2 == OK)
        w = self.run_writer('ffffffff', '', id2='fail/fail/' + GM7)
        self.assertEqual((w[16], w[123]), (OK, 0x101))

    def test_break_it(self):
        text = (ROOT / 'flash' / 'nand_chip.h').read_text()
        writer = (ROOT / 'flash' / 'my_write6.c').read_text()
        rule = 'if(g_chip != CHIP_XT26) return n & 3u;'
        last = 'return n == 0u ? ECC_CLEAN : n == 15u ? ECC_LOST : ECC_CORRECTED;'
        same = 'if(r >= 0 && i == PAGE_SZ) continue;'
        cases = {
            'the rule for every chip that shipped until now': ('h', rule, 'return n & 3u;', XT26, 'nib2:83:-1:-1', OK, F103),
            'a rule that never fails': ('h', last, 'return n != 0u;', XT26, 'nibf:83:3:-1', F103, OK),
            'C8 92 by the other rule': ('h', rule, '', GM7, 'nib2:83:3:-1', F103, OK),
            'an ID with its bytes the wrong way round': ('h', '0x120Bu', '0x0B12u', XT26, 'nib2:83:3:-1', OK, F103),
            'the refusal without an ID': ('c', 'if(i == 6u){ dbg[K_CHIP]', 'if(0){ dbg[K_CHIP]', 'ffffffff', 'nibf:83:3:-1',
                                          0xDEAD0015, OK),
            'the second way': ('c', 'i < 3u ? 12u : 2u', '12u', 'ffffffff+' + GM7, '', OK, 0xDEAD0015),
            'the comparison of the bytes': ('c', same, 'if(r >= 0) continue;', XT26, 'flip:84:3:-1', F103, OK),
            'the bytes decide alone': ('c', same, 'if(i == PAGE_SZ) continue;', XT26, 'nibf:84:3:-1', F103, OK),
        }
        for i, (name, (where, a, b, chip, faults, want, broken)) in enumerate(cases.items()):
            with self.subTest(name=name):
                d = self.dir / ('chip%d' % i)
                d.mkdir()
                for file, content in (('h', text), ('c', writer)):
                    if file == where:
                        self.assertIn(content.count(a), (1, 2), a)
                        content = content.replace(a, b)
                    (d / ('nand_chip.h' if file == 'h' else 'my_write6.c')).write_text(content)
                compile_writer(self.dir / ('c%d' % i), d, [])
                ids = dict(zip(('chip', 'id2'), chip.split('+')))
                self.assertEqual(self.run_writer(faults=faults, **ids)[16], want)
                self.assertEqual(self.run_writer(faults=faults, which='c%d' % i, **ids)[16], broken)

    def test_the_message_and_the_log(self):
        """flasher.flash on the readback of a failed and of a good run."""
        def flash(raw):
            def start(cmd, **_):
                Path(cmd[-1]).write_bytes(raw)
                return mock.Mock(spec=['wait'], wait=lambda timeout: 0)
            rep = mock.Mock(debug=False)
            image = self.dir / 'flash.img'
            image.write_bytes(b'hsqs' + bytes(4092))
            with mock.patch.object(flasher, 'preflight'), mock.patch.object(flasher, '_start_child', side_effect=start), \
                    mock.patch.object(bundle, 'native_env', return_value={}), \
                    mock.patch.object(bundle, 'native', side_effect=lambda n: str(ROOT / 'flash' / n)), \
                    mock.patch.object(flasher, '_sleep_inhibited'):
                try:
                    flasher.flash(str(image), '257', log_path=str(self.dir / 'last.log'), rep=rep)
                    e = None
                except flasher.FlashError as error:
                    e = error
            log = '\n'.join(c.args[0] for c in rep.log.call_args_list)
            return e, log, (self.dir / 'last.log').read_text()

        def full(raw):                                                       # the real writer has 768 blocks, this one 6
            return raw[:24] + struct.pack('<I', 768) + raw[28:]
        self.run_writer(XT26, 'nib2:84:1:-1')
        e, log, kept = flash(full(self.raw))
        self.assertIsNone(e)
        for text in (log, kept):
            self.assertIn('flash chip: ID 0B 12, XT26G02C\nmost corrected bits in one page: 2, in 1 page read(s)', text)
            self.assertNotIn('failed tries', text)
        self.run_writer(GM7, 'nib2:84:1:-1')
        e, log, kept = flash(full(self.raw))
        self.assertEqual(e.code, 'E310')
        self.assertIn('device result [F103] ', str(e))
        self.assertIn('done=0x55555555); flash chip C8 92, GD5F2GM7; block 84, last of 6 tries: verify page 1: uncorrectable '
                      'page, all its bytes are right (status 0x20: not correctable) - ', str(e))
        for text in (log, kept):
            self.assertIn('failed tries at physical block 84:\n  try 1: verify page 1: uncorrectable page, ', text)
        self.run_writer('ffffffff', '')
        e, log, kept = flash(full(self.raw))
        self.assertEqual((e.code, e.verdict['result'], DEVICE_RESULT_CODES[0xDEAD0015][0]), ('E320', 0xDEAD0015, 'F213'))
        self.assertIn("Nothing was written. The Disc's flash chip did not identify itself. Unplug the Disc, turn it fully off, "
                      "enter boot mode again and retry.", str(e))
        for text in (log, kept):
            self.assertIn('flash chip: ID unreadable or inconsistent; stopped before unlock', text)
            self.assertIn('base gate: 0xDEAD0015 (the flash chip did not identify itself)', text)
        # an answer without these words, as writer a41b4f05 gives it: the message is as it was
        self.run_writer(GM7, 'nib2:84:1:-1')
        e, log, _ = flash(full(self.raw[:128] + bytes(8) + self.raw[136:416] + bytes(88) + self.raw[504:]))
        self.assertIn('done=0x55555555) - ', str(e))
        self.assertNotIn('flash chip', log)

    def test_only_this_writer_is_started(self):
        """The host takes the writer by its SHA-256: an old host refuses this file, this host refuses an old file."""
        path = ROOT / 'flash' / 'my_write6_dram.bin'
        data = path.read_bytes()
        self.assertEqual(hashlib.sha256(data).hexdigest(), flasher.WRITER_SHA256)
        self.assertEqual((ROOT / 'vendor/linux-x86_64/my_write6_dram.bin').read_bytes(), data)
        self.assertIsNotNone(flasher._writer_descriptor(str(path)))
        (self.dir / 'other.bin').write_bytes(data[:-1] + bytes([data[-1] ^ 1]))
        self.assertIsNone(flasher._writer_descriptor(str(self.dir / 'other.bin')))
        with mock.patch.object(flasher, 'WRITER_SHA256', 'a41b4f058cb29f1a46f7510a3292483a5b540cc03d8b9779249d39850a0bfb37'):
            self.assertIsNone(flasher._writer_descriptor(str(path)))

    def test_the_host_table_is_the_same(self):
        src = (ROOT / 'flash' / 'nand_chip.h').read_text()
        for number, (code, name) in flashresult.CHIPS.items():
            self.assertIn('0x%02X%02Xu ? CHIP_%s' % (code[1], code[0], {1: 'GM7', 2: 'XT26'}[number]), src)
            self.assertIn('ID %02X %02X, %s' % (*code, name), src)
        for chip in (0, 1, 2):
            for n in range(16):
                flashresult._status_text(chip, n << 4).encode('ascii')


if __name__ == '__main__':
    unittest.main()
