"""RDNA 2 assembler: operands, number formats, instructions, wait counters."""
import struct


# ----------------------------------------------------------------- Operand helpers

def S(n): return n                     # SGPR s0..s105
def V(n): return 256 + n               # VGPR v0..v255 in 9-bit src0 fields
def IMM(n):
    if 0 <= n <= 64: return 128 + n    # inline int 0..64
    if -16 <= n <= -1: return 192 + (-n)
    raise ValueError(f"not an inline int: {n}")

LIT = 255                              # 32-bit literal constant follows instruction
VCC_LO = 106                           # GFX10 Wave32 VCC_LO (0x6A)
EXEC_LO = 126                          # GFX10 Wave32 EXEC_LO (0x7E)

def f32_bits(f): return struct.unpack('<I', struct.pack('<f', float(f)))[0]
def bits_f32(u): return struct.unpack('<f', struct.pack('<I', u & 0xFFFFFFFF))[0]
def f32_to_bf16(f):
    u = f32_bits(f)
    u = (u + 0x7FFF + ((u >> 16) & 1)) & 0xFFFFFFFF
    return (u >> 16) & 0xFFFF
def bf16_to_f32(h): return bits_f32((h & 0xFFFF) << 16)
def f32_to_f16(f):
    x = float(f)
    if x > 65504.0: x = 65504.0
    elif x < -65504.0: x = -65504.0
    return struct.unpack('<H', struct.pack('<e', x))[0]
def f16_to_f32(h):
    return float(struct.unpack('<e', struct.pack('<H', h & 0xFFFF))[0])

def waitcnt_imm(vmcnt=63, lgkmcnt=63, expcnt=7, arch="gfx10"):
    """SOPP S_WAITCNT simm16 for GFX10.3 or GFX11 (verified against Mesa ACO)."""
    if arch == "gfx11":
        return ((vmcnt & 0x3F) << 10) | ((lgkmcnt & 0x3F) << 4) | (expcnt & 7)
    return (((vmcnt >> 4) & 3) << 14) | ((lgkmcnt & 0x3F) << 8) | ((expcnt & 7) << 4) | (vmcnt & 0xF)

# ----------------------------------------------------------------- Assembler

class Asm:
    def __init__(self, arch="gfx10"):
        if arch not in ("gfx10", "gfx11"):
            raise ValueError(f"unsupported arch: {arch}")
        self.arch = arch
        self.words = []
        self.labels = {}
        self.fixups = []               # (word_idx, label)

    def label(self, name):
        self.labels[name] = len(self.words)

    def emit(self, *ws):
        for w in ws:
            self.words.append(w & 0xFFFFFFFF)

    def resolve(self):
        for idx, name in self.fixups:
            target = self.labels[name]
            rel = target - (idx + 1)
            assert -32768 <= rel <= 32767, f"branch out of range: {rel}"
            self.words[idx] = (self.words[idx] & 0xFFFF0000) | (rel & 0xFFFF)
        return list(self.words)

    # --- SOPP (1011_1111_1 [op:7] [simm16:16]) ---
    def _sopp(self, op10, op11, simm=0):
        op = op11 if self.arch == "gfx11" else op10
        self.emit(0xBF800000 | (op << 16) | (simm & 0xFFFF))
    def s_endpgm(self):            self._sopp(0x01, 0x30)
    def s_barrier(self):
        assert self.arch == "gfx10", "s_barrier not encoded for gfx11"
        self.emit(0xBF8A0000)  # SOPP op 0x0A (LLVM SOPInstructions.td)
    def s_waitcnt(self, v=0):      self._sopp(0x0C, 0x09, v)
    def s_branch(self, lbl):       self.fixups.append((len(self.words), lbl)); self._sopp(0x02, 0x20)
    def s_cbranch_scc0(self, lbl): self.fixups.append((len(self.words), lbl)); self._sopp(0x04, 0x21)
    def s_cbranch_scc1(self, lbl): self.fixups.append((len(self.words), lbl)); self._sopp(0x05, 0x22)
    def s_cbranch_execz(self, lbl): self.fixups.append((len(self.words), lbl)); self._sopp(0x08, 0x25)

    # --- SOPC (1011_1111_0 [op:7] [ssrc1:8] [ssrc0:8]) ---
    def _sopc(self, op, a, b, lit=None):
        self.emit(0xBF000000 | (op << 16) | ((b & 0xFF) << 8) | (a & 0xFF))
        if lit is not None: self.emit(lit)
    def s_cmp_eq_u32(self, a, b, lit=None): self._sopc(0x06, a, b, lit)
    def s_cmp_gt_u32(self, a, b, lit=None): self._sopc(0x08, a, b, lit)
    def s_cmp_lt_u32(self, a, b, lit=None): self._sopc(0x0A, a, b, lit)
    def s_cmp_le_u32(self, a, b, lit=None): self._sopc(0x0B, a, b, lit)

    # --- SOP1 (1011_1110_1 [sdst:7] [op:8] [ssrc0:8]) ---
    def s_mov_b32(self, d, a, lit=None):
        op = 0x00 if self.arch == "gfx11" else 0x03
        self.emit(0xBE800000 | ((d & 0x7F) << 16) | (op << 8) | (a & 0xFF))
        if lit is not None: self.emit(lit)

    # --- SOP2 (10 [op:7] [sdst:7] [ssrc1:8] [ssrc0:8]) ---
    def _sop2(self, op, d, a, b, lit=None):
        self.emit(0x80000000 | (op << 23) | ((d & 0x7F) << 16) | ((b & 0xFF) << 8) | (a & 0xFF))
        if lit is not None: self.emit(lit)
    def s_add_u32(self, d, a, b, lit=None):  self._sop2(0x00, d, a, b, lit)
    def s_sub_u32(self, d, a, b, lit=None):  self._sop2(0x01, d, a, b, lit)
    def s_addc_u32(self, d, a, b, lit=None): self._sop2(0x04, d, a, b, lit)
    def s_and_b32(self, d, a, b, lit=None):  self._sop2(0x16 if self.arch == "gfx11" else 0x0E, d, a, b, lit)
    def s_lshl_b32(self, d, a, b, lit=None): self._sop2(0x08 if self.arch == "gfx11" else 0x1E, d, a, b, lit)
    def s_lshr_b32(self, d, a, b, lit=None): self._sop2(0x0A if self.arch == "gfx11" else 0x20, d, a, b, lit)
    def s_mul_i32(self, d, a, b, lit=None):  self._sop2(0x2C if self.arch == "gfx11" else 0x26, d, a, b, lit)

    # --- VOP1 (0111_111 [vdst:8] [op:8] [src0:9]) ---
    def _vop1(self, op, d, a, lit=None):
        self.emit(0x7E000000 | ((d & 0xFF) << 17) | ((op & 0xFF) << 9) | (a & 0x1FF))
        if lit is not None: self.emit(lit)
    def v_mov_b32(self, d, a, lit=None):     self._vop1(0x01, d, a, lit)
    def v_cvt_f32_i32(self, d, a, lit=None): self._vop1(0x05, d, a, lit)
    def v_cvt_f32_u32(self, d, a, lit=None): self._vop1(0x06, d, a, lit)
    def v_cvt_i32_f32(self, d, a, lit=None): self._vop1(0x08, d, a, lit)
    def v_cvt_f16_f32(self, d, a, lit=None): self._vop1(0x0A, d, a, lit)
    def v_cvt_f32_f16(self, d, a, lit=None): self._vop1(0x0B, d, a, lit)
    def v_rndne_f32(self, d, a, lit=None):   self._vop1(0x23, d, a, lit)
    def v_exp_f32(self, d, a, lit=None):     self._vop1(0x25, d, a, lit)
    def v_log_f32(self, d, a, lit=None):     self._vop1(0x27, d, a, lit)
    def v_rcp_f32(self, d, a, lit=None):     self._vop1(0x2A, d, a, lit)
    def v_rsq_f32(self, d, a, lit=None):     self._vop1(0x2E, d, a, lit)

    # --- VOP2 (0 [op:6] [vdst:8] [vsrc1:8] [src0:9]) ---
    def _vop2(self, op, d, src0, vsrc1, lit=None):
        self.emit((op << 25) | ((d & 0xFF) << 17) | ((vsrc1 & 0xFF) << 9) | (src0 & 0x1FF))
        if lit is not None: self.emit(lit)
    def v_cndmask_b32(self, d, src0, vsrc1, lit=None): self._vop2(0x01, d, src0, vsrc1, lit)
    def v_dot2c_f32_f16(self, d, src0, vsrc1, lit=None): self._vop2(0x02, d, src0, vsrc1, lit)
    def v_add_f32(self, d, src0, vsrc1, lit=None):     self._vop2(0x03, d, src0, vsrc1, lit)
    def v_sub_f32(self, d, src0, vsrc1, lit=None):     self._vop2(0x04, d, src0, vsrc1, lit)
    def v_subrev_f32(self, d, src0, vsrc1, lit=None):  self._vop2(0x05, d, src0, vsrc1, lit)
    def v_mul_f32(self, d, src0, vsrc1, lit=None):     self._vop2(0x08, d, src0, vsrc1, lit)
    def v_mul_u32_u24(self, d, src0, vsrc1, lit=None): self._vop2(0x0B, d, src0, vsrc1, lit)
    def v_dot4c_i32_i8(self, d, src0, vsrc1, lit=None): self._vop2(0x0D, d, src0, vsrc1, lit)
    def v_max_f32(self, d, src0, vsrc1, lit=None):     self._vop2(0x10, d, src0, vsrc1, lit)
    def v_min_u32(self, d, src0, vsrc1, lit=None):     self._vop2(0x13, d, src0, vsrc1, lit)
    def v_max_u32(self, d, src0, vsrc1, lit=None):     self._vop2(0x14, d, src0, vsrc1, lit)
    def v_lshrrev_b32(self, d, src0, vsrc1, lit=None): self._vop2(0x19 if self.arch == "gfx11" else 0x16, d, src0, vsrc1, lit)
    def v_ashrrev_i32(self, d, src0, vsrc1, lit=None): self._vop2(0x1A if self.arch == "gfx11" else 0x18, d, src0, vsrc1, lit)
    def v_lshlrev_b32(self, d, src0, vsrc1, lit=None): self._vop2(0x18 if self.arch == "gfx11" else 0x1A, d, src0, vsrc1, lit)
    def v_and_b32(self, d, src0, vsrc1, lit=None):     self._vop2(0x1B, d, src0, vsrc1, lit)
    def v_or_b32(self, d, src0, vsrc1, lit=None):      self._vop2(0x1C, d, src0, vsrc1, lit)
    def v_add_nc_u32(self, d, src0, vsrc1, lit=None):  self._vop2(0x25, d, src0, vsrc1, lit)
    def v_sub_nc_u32(self, d, src0, vsrc1, lit=None):  self._vop2(0x26, d, src0, vsrc1, lit)
    def v_subrev_nc_u32(self, d, src0, vsrc1, lit=None): self._vop2(0x27, d, src0, vsrc1, lit)
    def v_fmac_f32(self, d, src0, vsrc1, lit=None):    self._vop2(0x2B, d, src0, vsrc1, lit)
    def v_cvt_pkrtz_f16_f32(self, d, src0, vsrc1, lit=None): self._vop2(0x2F, d, src0, vsrc1, lit)

    # --- VOP3 (1101_01 [op:10] [clamp:1][opsel:4][abs:3][vdst:8], [neg:3][omod:2][src2:9][src1:9][src0:9]) ---
    def _vop3(self, op, d, src0, src1, src2=128):
        self.emit(0xD4000000 | ((op & 0x3FF) << 16) | (d & 0xFF),
                  ((src2 & 0x1FF) << 18) | ((src1 & 0x1FF) << 9) | (src0 & 0x1FF))
    def v_bfe_u32(self, d, src0, src1, src2):      self._vop3(0x148, d, src0, src1, src2)
    def v_bfe_i32(self, d, src0, src1, src2):      self._vop3(0x149, d, src0, src1, src2)
    def v_lshl_or_b32(self, d, src0, src1, src2):  self._vop3(0x36F, d, src0, src1, src2)

    # --- VOPC (0111_110 [op:8] [vsrc1:8] [src0:9], writes vcc_lo in wave32) ---
    def _vopc(self, op, src0, vsrc1, lit=None):
        self.emit(0x7C000000 | ((op & 0xFF) << 17) | ((vsrc1 & 0xFF) << 9) | (src0 & 0x1FF))
        if lit is not None: self.emit(lit)
    def v_cmp_gt_f32(self, src0, vsrc1, lit=None): self._vopc(0x14 if self.arch == "gfx11" else 0x04, src0, vsrc1, lit)
    def v_cmp_lt_u32(self, src0, vsrc1, lit=None): self._vopc(0x49 if self.arch == "gfx11" else 0xC1, src0, vsrc1, lit)
    def v_cmp_eq_u32(self, src0, vsrc1, lit=None): self._vopc(0x4A if self.arch == "gfx11" else 0xC2, src0, vsrc1, lit)

    # --- DS (1101_10 [op:8] 0 [gds=0] [off1:8] [off0:8], [vdst:8][d1:8][d0:8][addr:8]) ---
    def ds_swizzle_b32_xor(self, vdst, vsrc, xor_mask):
        off = ((xor_mask & 0x1F) << 10) | 0x1F  # BITMASK_PERM_ENC=0, and=0x1F, or=0
        self.emit(0xD8D40000 | off, ((vdst & 0xFF) << 24) | (vsrc & 0xFF))
    def ds_bpermute_b32(self, vdst, vaddr, vdata):
        # GFX10 DS_BPERMUTE_B32: op=0xB3 -> 0xD8000000 | (0xB3 << 18) = 0xDACC0000
        self.emit(0xDACC0000, ((vdst & 0xFF) << 24) | ((vdata & 0xFF) << 8) | (vaddr & 0xFF))
    def ds_write_b32(self, vaddr, vdata, off=0):
        # GFX10 DS_WRITE_B32: op=0x0D (LLVM DSInstructions.td), LDS[vaddr + off] = vdata
        self.emit(0xD8000000 | (0x0D << 18) | (off & 0xFFFF), ((vdata & 0xFF) << 8) | (vaddr & 0xFF))
    def ds_read_b32(self, vdst, vaddr, off=0):
        # GFX10 DS_READ_B32: op=0x36 (LLVM DSInstructions.td), vdst = LDS[vaddr + off]
        self.emit(0xD8000000 | (0x36 << 18) | (off & 0xFFFF), ((vdst & 0xFF) << 24) | (vaddr & 0xFF))

    # --- FLAT/GLOBAL (GFX10: seg=2@14, glc@16, off:12; GFX11: seg=2@16, glc@14, off:13) ---
    def _global(self, op10, op11, vdst, vaddr, vdata, saddr, off=0, glc=0):
        if self.arch == "gfx11":
            dw0 = 0xDC020000 | ((op11 & 0x7F) << 18) | ((glc & 1) << 14) | (off & 0x1FFF)
        else:
            dw0 = 0xDC008000 | ((op10 & 0x7F) << 18) | ((glc & 1) << 16) | (off & 0xFFF)
        dw1 = ((vdst & 0xFF) << 24) | ((saddr & 0x7F) << 16) | ((vdata & 0xFF) << 8) | (vaddr & 0xFF)
        self.emit(dw0, dw1)
    def global_load_dword(self, vdst, vaddr, saddr, off=0):
        self._global(0x0C, 0x14, vdst, vaddr, 0, saddr, off, 0)
    def global_load_dwordx2(self, vdst, vaddr, saddr, off=0):
        self._global(0x0D, 0x15, vdst, vaddr, 0, saddr, off, 0)
    def global_load_dwordx4(self, vdst, vaddr, saddr, off=0):
        self._global(0x0E, 0x17, vdst, vaddr, 0, saddr, off, 0)
    def global_store_dword(self, vaddr, vdata, saddr, off=0, glc=1):
        self._global(0x1C, 0x1A, 0, vaddr, vdata, saddr, off, glc)
    def global_store_dwordx2(self, vaddr, vdata, saddr, off=0, glc=1):
        self._global(0x1D, 0x1B, 0, vaddr, vdata, saddr, off, glc)
    def global_store_dwordx4(self, vaddr, vdata, saddr, off=0, glc=1):
        self._global(0x1E, 0x1D, 0, vaddr, vdata, saddr, off, glc)

    # --- SMEM ---
    def s_load_dword(self, sdst, sbase, soff, off=0):
        self.emit(0xF4000000 | ((sdst & 0x7F) << 6) | ((sbase >> 1) & 0x3F),
                  ((soff & 0x7F) << 25) | (off & 0x1FFFFF))
    def s_load_dwordx4(self, sdst, sbase, soff, off=0):
        self.emit(0xF4080000 | ((sdst & 0x7F) << 6) | ((sbase >> 1) & 0x3F),
                  ((soff & 0x7F) << 25) | (off & 0x1FFFFF))
    def s_load_dwordx8(self, sdst, sbase, soff, off=0):
        self.emit(0xF40C0000 | ((sdst & 0x7F) << 6) | ((sbase >> 1) & 0x3F),
                  ((soff & 0x7F) << 25) | (off & 0x1FFFFF))
    def s_load_dwordx16(self, sdst, sbase, soff, off=0):
        self.emit(0xF4100000 | ((sdst & 0x7F) << 6) | ((sbase >> 1) & 0x3F),
                  ((soff & 0x7F) << 25) | (off & 0x1FFFFF))

# ----------------------------------------------------------------- Memory wait scoreboard

class WaitcntError(AssertionError):
    """A register was used while a load that writes it was not covered by an s_waitcnt."""

class Scoreboard:
    """Outstanding-load model for GFX10.3 s_waitcnt, used by sim_wave32.

    The simulator executes every load at issue time. The scoreboard records which registers
    each load writes and rejects any later read or write of such a register before an
    s_waitcnt proves that the load returned. Counter rules (LLVM SIInsertWaitcnts.cpp,
    gfx1030 has FeatureVscnt):
      vmcnt   - VMEM loads (global_load_*). Loads return in issue order, so vmcnt(N)
                retires all but the N most recent loads.
      lgkmcnt - SMEM loads (s_load_*) and LDS operations (ds_*). SMEM loads can return out
                of order; while any SMEM load is outstanding only lgkmcnt(0) retires
                anything. With only LDS operations outstanding the counter is in order.
      vscnt   - VMEM stores. s_waitcnt does not wait for them, and no shader here reads
                a register written by a store, so stores are not tracked.
    Register keys: SGPR n -> n, VGPR n -> 256 + n."""

    def __init__(self):
        self.vm = []                   # outstanding VMEM loads, oldest first: (pc, keys)
        self.lgkm = []                 # outstanding SMEM/LDS ops, oldest first: (pc, kind, keys)
        self.busy = {}                 # reg key -> (pc, counter) of the newest load writing it

    @staticmethod
    def _name(key):
        return f"v{key - 256}" if key >= 256 else f"s{key}"

    def read(self, pc, keys):
        for k in keys:
            if k in self.busy:
                lpc, cnt = self.busy[k]
                raise WaitcntError(f"pc={pc}: reads {self._name(k)} before the {cnt} load issued at "
                                   f"pc={lpc} is covered by s_waitcnt")

    def write(self, pc, keys):
        for k in keys:
            if k in self.busy:
                lpc, cnt = self.busy[k]
                raise WaitcntError(f"pc={pc}: overwrites {self._name(k)} while the {cnt} load issued at "
                                   f"pc={lpc} is outstanding")

    def load(self, pc, counter, keys):
        """counter: 'vmcnt' (VMEM load), 'smem' or 'lds' (both on lgkmcnt)."""
        for k in keys:
            if k in self.busy:
                lpc, cnt = self.busy[k]
                if not (cnt == counter and counter in ("vmcnt", "lds")):
                    raise WaitcntError(f"pc={pc}: load into {self._name(k)} while the {cnt} load issued "
                                       f"at pc={lpc} is outstanding (completion order not guaranteed)")
        keys = tuple(keys)
        if counter == "vmcnt":
            self.vm.append((pc, keys))
        else:
            self.lgkm.append((pc, counter, keys))
        for k in keys:
            self.busy[k] = (pc, counter)

    def lds_write(self, pc):
        """ds_write_*: counted on lgkmcnt, writes no register."""
        self.lgkm.append((pc, "lds", ()))

    def barrier(self, pc):
        """s_barrier does not wait for memory on GFX10 (FeatureBackOffBarrier): LDS writes that other
        waves read after the barrier must be covered by lgkmcnt(0) before it."""
        for lpc, kind, keys in self.lgkm:
            if kind == "lds" and not keys:
                raise WaitcntError(f"pc={pc}: s_barrier while the LDS write issued at pc={lpc} is outstanding")

    def _retire(self, pc_keys_list):
        for entry in pc_keys_list:
            lpc, keys = entry[0], entry[-1]
            for k in keys:
                if self.busy.get(k, (None,))[0] == lpc:
                    del self.busy[k]

    def waitcnt(self, simm, arch="gfx10"):
        if arch == "gfx11":
            vmcnt = (simm >> 10) & 0x3F
            lgkmcnt = (simm >> 4) & 0x3F
        else:
            vmcnt = (simm & 0xF) | (((simm >> 14) & 3) << 4)
            lgkmcnt = (simm >> 8) & 0x3F
        if len(self.vm) > vmcnt:
            n = len(self.vm) - vmcnt
            self._retire(self.vm[:n])
            del self.vm[:n]
        if len(self.lgkm) > lgkmcnt:
            if lgkmcnt == 0:
                self._retire(self.lgkm)
                self.lgkm = []
            elif all(kind == "lds" for _, kind, _ in self.lgkm):
                n = len(self.lgkm) - lgkmcnt
                self._retire(self.lgkm[:n])
                del self.lgkm[:n]

# ----------------------------------------------------------------- Wave32 Functional Simulator

def _src_keys(code):
    """Register keys read by a 9-bit (VOP) or 8-bit (SOP) source operand field."""
    if code < 106: return (code,)
    if 256 <= code < 512: return (code,)
    return ()
