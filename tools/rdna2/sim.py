"""RDNA 2 simulator: one Wave32 wave or a workgroup."""
import math, random, struct

from .asm import Scoreboard, _src_keys, bits_f32, f16_to_f32, f32_bits, f32_to_f16


def sim_wave32(words, mem, user_sgprs, tgid_x=None, tgid_y=None, tgid_z=None, max_steps=500000, arch="gfx10"):
    """Bit-exact functional simulator for one gfx1030 or gfx1103 Wave32 workgroup of one wave.
    Raises WaitcntError when the shader uses a load result that no s_waitcnt covers."""
    for _ in _wave_run(words, mem, user_sgprs, tgid_x, tgid_y, tgid_z, max_steps, bytearray(65536), 0, arch=arch):
        pass

def sim_workgroup(words, mem, user_sgprs, n_waves, tgid_x=None, tgid_y=None, tgid_z=None, lds_bytes=512,
                  order_seed=0, max_steps=500000, arch="gfx10"):
    """Simulate one workgroup of n_waves Wave32 waves (local_x = 32 * n_waves) sharing lds_bytes of LDS.
    Each wave runs until its next s_barrier; the waves run in a random order (order_seed) in every
    phase, so a result that depends on the order of waves between two barriers is exposed."""
    lds = bytearray(lds_bytes)
    gens = [_wave_run(words, mem, user_sgprs, tgid_x, tgid_y, tgid_z, max_steps, lds, w * 32, arch=arch) for w in range(n_waves)]
    rng = random.Random(order_seed)
    alive = list(range(n_waves))
    while alive:
        order = list(alive)
        rng.shuffle(order)
        at_barrier = []
        for w in order:
            try:
                next(gens[w])
                at_barrier.append(w)
            except StopIteration:
                pass
        assert not at_barrier or len(at_barrier) == len(alive), "s_barrier: not every wave reached the barrier"
        alive = sorted(at_barrier)

def _wave_run(words, mem, user_sgprs, tgid_x, tgid_y, tgid_z, max_steps, lds, local_base, arch="gfx10"):
    """Generator: executes one wave and yields at every s_barrier. VGPR0 = local thread id x."""
    is_g11 = (arch == "gfx11")
    board = Scoreboard()
    sgpr = [0] * 106
    for i, v in enumerate(user_sgprs):
        sgpr[i] = v & 0xFFFFFFFF
    nxt = len(user_sgprs)
    if tgid_x is not None:
        sgpr[nxt] = tgid_x & 0xFFFFFFFF
        nxt += 1
    if tgid_y is not None:
        sgpr[nxt] = tgid_y & 0xFFFFFFFF
        nxt += 1
    if tgid_z is not None:
        sgpr[nxt] = tgid_z & 0xFFFFFFFF
        nxt += 1
    vgpr = [[0] * 32 for _ in range(64)]
    for lane in range(32):
        vgpr[0][lane] = local_base + lane
    scc = 0
    vcc = 0
    exec_lo = 0xFFFFFFFF

    def rd_src9(code, lane, lit_val):
        if code < 106: return sgpr[code]
        if code == 106: return vcc & 0xFFFFFFFF
        if code == 126: return exec_lo & 0xFFFFFFFF
        if 128 <= code <= 192: return code - 128
        if 193 <= code <= 208: return (-(code - 192)) & 0xFFFFFFFF
        if code == 255: return lit_val
        if 256 <= code < 512: return vgpr[code - 256][lane]
        raise ValueError(f"unsupported src9: {code}")

    def rd_ssrc(code, lit_val):
        if code < 106: return sgpr[code]
        if code == 106: return vcc & 0xFFFFFFFF
        if code == 126: return exec_lo & 0xFFFFFFFF
        if 128 <= code <= 192: return code - 128
        if 193 <= code <= 208: return (-(code - 192)) & 0xFFFFFFFF
        if code == 255: return lit_val
        raise ValueError(f"unsupported ssrc: {code}")

    def wr_sdst(sdst, val):
        nonlocal vcc, exec_lo
        val &= 0xFFFFFFFF
        if sdst < 106: sgpr[sdst] = val
        elif sdst == 106: vcc = val
        elif sdst == 126: exec_lo = val
        else: raise ValueError(f"unsupported sdst: {sdst}")

    def rd_mem_u32(addr):
        return struct.unpack_from('<I', mem, addr)[0]

    def wr_mem_u32(addr, val):
        struct.pack_into('<I', mem, addr, val & 0xFFFFFFFF)

    pc = 0
    steps = 0
    while pc < len(words):
        steps += 1
        assert steps < max_steps, f"infinite loop at pc={pc}"
        w = words[pc]
        ipc = pc
        pc += 1

        # SOPP
        if (w >> 23) == 0x17F:
            op = (w >> 16) & 0x7F
            simm = w & 0xFFFF
            if op == (0x09 if is_g11 else 0x0C):   # s_waitcnt
                board.waitcnt(simm, arch=arch)
                continue
            if not is_g11 and op == 0x0A:          # s_barrier
                board.barrier(ipc)
                yield
                continue
            if simm >= 0x8000: simm -= 0x10000
            if op == (0x30 if is_g11 else 0x01): return          # s_endpgm
            if op == (0x20 if is_g11 else 0x02): pc += simm; continue
            if op == (0x21 if is_g11 else 0x04):
                if scc == 0: pc += simm
                continue
            if op == (0x22 if is_g11 else 0x05):
                if scc == 1: pc += simm
                continue
            if op == (0x25 if is_g11 else 0x08):                 # s_cbranch_execz
                if exec_lo == 0: pc += simm
                continue
            raise ValueError(f"SOPP op 0x{op:x} ({arch})")

        # SOPC
        if (w >> 23) == 0x17E:
            op = (w >> 16) & 0x7F
            a = w & 0xFF
            b = (w >> 8) & 0xFF
            lit = words[pc] if (a == 255 or b == 255) else 0
            if a == 255 or b == 255: pc += 1
            board.read(ipc, _src_keys(a) + _src_keys(b))
            va, vb = rd_ssrc(a, lit), rd_ssrc(b, lit)
            if op == 0x06: scc = 1 if va == vb else 0
            elif op == 0x08: scc = 1 if va > vb else 0
            elif op == 0x0A: scc = 1 if va < vb else 0
            elif op == 0x0B: scc = 1 if va <= vb else 0
            else: raise ValueError(f"SOPC op 0x{op:x}")
            continue

        # SOP1
        if (w >> 23) == 0x17D:
            sdst = (w >> 16) & 0x7F
            op = (w >> 8) & 0xFF
            a = w & 0xFF
            lit = words[pc] if a == 255 else 0
            if a == 255: pc += 1
            board.read(ipc, _src_keys(a))
            if sdst < 106: board.write(ipc, (sdst,))
            if op == (0x00 if is_g11 else 0x03): wr_sdst(sdst, rd_ssrc(a, lit))
            else: raise ValueError(f"SOP1 op 0x{op:x} ({arch})")
            continue

        # SOP2
        if (w >> 30) == 2:
            op = (w >> 23) & 0x7F
            sdst = (w >> 16) & 0x7F
            b = (w >> 8) & 0xFF
            a = w & 0xFF
            lit = words[pc] if (a == 255 or b == 255) else 0
            if a == 255 or b == 255: pc += 1
            board.read(ipc, _src_keys(a) + _src_keys(b))
            if sdst < 106: board.write(ipc, (sdst,))
            va, vb = rd_ssrc(a, lit), rd_ssrc(b, lit)
            if op == 0x00:
                r = va + vb
                wr_sdst(sdst, r)
                scc = 1 if r >= (1 << 32) else 0
            elif op == 0x01:
                r = va - vb
                wr_sdst(sdst, r)
                scc = 1 if r < 0 else 0
            elif op == 0x04:
                r = va + vb + scc
                wr_sdst(sdst, r)
                scc = 1 if r >= (1 << 32) else 0
            elif op == (0x16 if is_g11 else 0x0E):
                r = va & vb
                wr_sdst(sdst, r)
                scc = 1 if r != 0 else 0
            elif op == (0x08 if is_g11 else 0x1E):
                r = (va << (vb & 31)) & 0xFFFFFFFF
                wr_sdst(sdst, r)
                scc = 1 if r != 0 else 0
            elif op == (0x0A if is_g11 else 0x20):
                r = (va >> (vb & 31)) & 0xFFFFFFFF
                wr_sdst(sdst, r)
                scc = 1 if r != 0 else 0
            elif op == (0x2C if is_g11 else 0x26):
                wr_sdst(sdst, va * vb)
            else:
                raise ValueError(f"SOP2 op 0x{op:x} ({arch})")
            continue

        # DS
        if (w >> 26) == 0x36:
            w1 = words[pc]; pc += 1
            op = (w >> 18) & 0xFF
            off = w & 0xFFFF
            addr = w1 & 0xFF
            vdst = (w1 >> 24) & 0xFF
            data0 = (w1 >> 8) & 0xFF
            if op == 0x0D:                 # ds_write_b32
                board.read(ipc, (256 + addr, 256 + data0))
                board.lds_write(ipc)
                for lane in range(32):
                    la = vgpr[addr][lane] + off
                    assert 0 <= la and la + 4 <= len(lds), f"pc={ipc}: LDS write out of range ({la})"
                    struct.pack_into('<I', lds, la, vgpr[data0][lane])
                continue
            if op == 0x35 or op == 0x36:
                board.read(ipc, (256 + addr,))
            elif op == 0xB3:
                board.read(ipc, (256 + addr, 256 + data0))
            board.load(ipc, "lds", (256 + vdst,))
            if op == 0x36:                 # ds_read_b32
                for lane in range(32):
                    la = vgpr[addr][lane] + off
                    assert 0 <= la and la + 4 <= len(lds), f"pc={ipc}: LDS read out of range ({la})"
                    vgpr[vdst][lane] = struct.unpack_from('<I', lds, la)[0]
                continue
            if op == 0x35:
                assert (off & 0x8000) == 0
                and_m = off & 0x1F
                or_m  = (off >> 5) & 0x1F
                xor_m = (off >> 10) & 0x1F
                src_vals = list(vgpr[addr])
                for lane in range(32):
                    sl = ((lane & and_m) | or_m) ^ xor_m
                    vgpr[vdst][lane] = src_vals[sl]
                continue
            if op == 0xB3:
                data0 = (w1 >> 8) & 0xFF
                src_vals = list(vgpr[data0])
                addr_vals = list(vgpr[addr])
                for lane in range(32):
                    sl = ((addr_vals[lane] + off) >> 2) & 0x1F
                    vgpr[vdst][lane] = src_vals[sl]
                continue
            raise ValueError(f"DS op 0x{op:x}")

        # FLAT / GLOBAL
        if (w >> 26) == 0x37:
            w1 = words[pc]; pc += 1
            op = (w >> 18) & 0x7F
            if is_g11:
                seg = (w >> 16) & 3
                assert seg == 2, f"expected GLOBAL seg=2 at pc={ipc}, got {seg}"
                off = w & 0x1FFF
                if off >= 0x1000: off -= 0x2000
                op_map = {0x14: ("ld", 1), 0x15: ("ld", 2), 0x17: ("ld", 4),
                          0x1A: ("st", 1), 0x1B: ("st", 2), 0x1D: ("st", 4)}
            else:
                off = w & 0xFFF
                if off >= 0x800: off -= 0x1000
                op_map = {0x0C: ("ld", 1), 0x0D: ("ld", 2), 0x0E: ("ld", 4),
                          0x1C: ("st", 1), 0x1D: ("st", 2), 0x1E: ("st", 4)}
            if op not in op_map:
                raise ValueError(f"GLOBAL op 0x{op:x} ({arch})")
            kind, ndw = op_map[op]
            vaddr = w1 & 0xFF
            vdata = (w1 >> 8) & 0xFF
            saddr = (w1 >> 16) & 0x7F
            vdst  = (w1 >> 24) & 0xFF
            board.read(ipc, (256 + vaddr, saddr, saddr + 1))
            if kind == "st":
                board.read(ipc, tuple(256 + vdata + k for k in range(ndw)))
            else:
                board.load(ipc, "vmcnt", tuple(256 + vdst + k for k in range(ndw)))
            base = sgpr[saddr] | (sgpr[saddr + 1] << 32)
            for lane in range(32):
                if not ((exec_lo >> lane) & 1):
                    continue
                a = base + vgpr[vaddr][lane] + off
                if kind == "ld":
                    for k in range(ndw): vgpr[vdst + k][lane] = rd_mem_u32(a + k * 4)
                else:
                    for k in range(ndw): wr_mem_u32(a + k * 4, vgpr[vdata + k][lane])
            continue

        # SMEM
        if (w >> 26) == 0x3D:
            w1 = words[pc]; pc += 1
            op = (w >> 18) & 0xFF
            sdst = (w >> 6) & 0x7F
            sbase = (w & 0x3F) << 1
            soff = (w1 >> 25) & 0x7F
            off = w1 & 0x1FFFFF
            board.read(ipc, (sbase, sbase + 1) + (_src_keys(soff) if soff < 106 else ()))
            if op in (0x00, 0x01, 0x02, 0x03, 0x04):
                cnt = 1 << op
                board.load(ipc, "smem", tuple(range(sdst, sdst + cnt)))
                base = sgpr[sbase] | (sgpr[sbase + 1] << 32)
                addr = base + (sgpr[soff] if soff < 106 else 0) + off
                for k in range(cnt):
                    sgpr[sdst + k] = rd_mem_u32(addr + k * 4)
                continue
            raise ValueError(f"SMEM op 0x{op:x}")

        # VOP1
        if (w >> 25) == 0x3F:
            vdst = (w >> 17) & 0xFF
            op = (w >> 9) & 0xFF
            src0 = w & 0x1FF
            lit = words[pc] if src0 == 255 else 0
            if src0 == 255: pc += 1
            board.read(ipc, _src_keys(src0))
            board.write(ipc, (256 + vdst,))
            for lane in range(32):
                if not ((exec_lo >> lane) & 1):
                    continue
                v = rd_src9(src0, lane, lit)
                if op == 0x01: vgpr[vdst][lane] = v
                elif op == 0x05:
                    iv = v - (1 << 32) if v >= (1 << 31) else v
                    vgpr[vdst][lane] = f32_bits(float(iv))
                elif op == 0x06:
                    vgpr[vdst][lane] = f32_bits(float(v))
                elif op == 0x08:           # v_cvt_i32_f32 (saturating truncate to signed int32)
                    f = bits_f32(v)
                    if math.isnan(f): iv = 0
                    elif f >= 2147483647.0: iv = 2147483647
                    elif f <= -2147483648.0: iv = -2147483648
                    else: iv = int(f)
                    vgpr[vdst][lane] = iv & 0xFFFFFFFF
                elif op == 0x0A:           # v_cvt_f16_f32 (GFX10 16-bit dst preserves upper 16 bits!)
                    vgpr[vdst][lane] = (vgpr[vdst][lane] & 0xFFFF0000) | f32_to_f16(bits_f32(v))
                elif op == 0x0B:
                    vgpr[vdst][lane] = f32_bits(f16_to_f32(v & 0xFFFF))
                elif op == 0x23:           # v_rndne_f32 (IEEE round-to-nearest-even)
                    f = bits_f32(v)
                    vgpr[vdst][lane] = f32_bits(round(f) if math.isfinite(f) else f)
                elif op == 0x25:
                    f = bits_f32(v)
                    vgpr[vdst][lane] = f32_bits(0.0 if f < -126.0 else math.pow(2.0, f))
                elif op == 0x27:
                    vgpr[vdst][lane] = f32_bits(math.log2(bits_f32(v)))
                elif op == 0x2A:
                    f = bits_f32(v)
                    vgpr[vdst][lane] = f32_bits(math.copysign(math.inf, f) if f == 0.0 else (1.0 / f))
                elif op == 0x2E:
                    vgpr[vdst][lane] = f32_bits(1.0 / math.sqrt(bits_f32(v)))
                else:
                    raise ValueError(f"VOP1 op 0x{op:x}")
            continue

        # VOPC
        if (w >> 25) == 0x3E:
            op = (w >> 17) & 0xFF
            vsrc1 = (w >> 9) & 0xFF
            src0 = w & 0x1FF
            lit = words[pc] if src0 == 255 else 0
            if src0 == 255: pc += 1
            board.read(ipc, _src_keys(src0) + (256 + vsrc1,))
            vcc = 0
            for lane in range(32):
                if not ((exec_lo >> lane) & 1):
                    continue
                a = rd_src9(src0, lane, lit)
                b = vgpr[vsrc1][lane]
                if op == (0x14 if is_g11 else 0x04):
                    cond = bits_f32(a) > bits_f32(b)
                elif op == (0x49 if is_g11 else 0xC1):
                    cond = a < b
                elif op == (0x4A if is_g11 else 0xC2):
                    cond = a == b
                else:
                    raise ValueError(f"VOPC op 0x{op:x} ({arch})")
                if cond: vcc |= (1 << lane)
            continue

        # VOP3 (GFX10: 1101_01 [op:10] ... )
        if (w >> 26) == 0x35:
            w1 = words[pc]; pc += 1
            op = (w >> 16) & 0x3FF
            vdst = w & 0xFF
            src0 = w1 & 0x1FF
            src1 = (w1 >> 9) & 0x1FF
            src2 = (w1 >> 18) & 0x1FF
            lit = words[pc] if (src0 == 255 or src1 == 255 or src2 == 255) else 0
            if src0 == 255 or src1 == 255 or src2 == 255: pc += 1
            board.read(ipc, _src_keys(src0) + _src_keys(src1) + _src_keys(src2))
            board.write(ipc, (256 + vdst,))
            for lane in range(32):
                if not ((exec_lo >> lane) & 1):
                    continue
                a = rd_src9(src0, lane, lit)
                b = rd_src9(src1, lane, lit)
                c = rd_src9(src2, lane, lit)
                if op == 0x148:            # v_bfe_u32
                    off, wid = b & 31, c & 31
                    vgpr[vdst][lane] = 0 if wid == 0 else ((a >> off) & ((1 << wid) - 1))
                elif op == 0x149:          # v_bfe_i32
                    off, wid = b & 31, c & 31
                    if wid == 0:
                        vgpr[vdst][lane] = 0
                    else:
                        v = (a >> off) & ((1 << wid) - 1)
                        if v & (1 << (wid - 1)): v -= (1 << wid)
                        vgpr[vdst][lane] = v & 0xFFFFFFFF
                elif op == 0x36F:          # v_lshl_or_b32
                    vgpr[vdst][lane] = (((a << (b & 31)) & 0xFFFFFFFF) | c) & 0xFFFFFFFF
                else:
                    raise ValueError(f"VOP3 op 0x{op:x}")
            continue

        # VOP2
        if (w >> 31) == 0:
            op = (w >> 25) & 0x3F
            vdst = (w >> 17) & 0xFF
            vsrc1 = (w >> 9) & 0xFF
            src0 = w & 0x1FF
            lit = words[pc] if src0 == 255 else 0
            if src0 == 255: pc += 1
            board.read(ipc, _src_keys(src0) + (256 + vsrc1,) + ((256 + vdst,) if op in (0x02, 0x0D, 0x2B) else ()))
            board.write(ipc, (256 + vdst,))
            for lane in range(32):
                if not ((exec_lo >> lane) & 1):
                    continue
                a = rd_src9(src0, lane, lit)
                b = vgpr[vsrc1][lane]
                if op == 0x01:
                    vgpr[vdst][lane] = b if ((vcc >> lane) & 1) else a
                elif op == 0x02:           # v_dot2c_f32_f16
                    a0, a1 = f16_to_f32(a & 0xFFFF), f16_to_f32((a >> 16) & 0xFFFF)
                    b0, b1 = f16_to_f32(b & 0xFFFF), f16_to_f32((b >> 16) & 0xFFFF)
                    vgpr[vdst][lane] = f32_bits(bits_f32(vgpr[vdst][lane]) + a0 * b0 + a1 * b1)
                elif op == 0x03:
                    vgpr[vdst][lane] = f32_bits(bits_f32(a) + bits_f32(b))
                elif op == 0x04:
                    vgpr[vdst][lane] = f32_bits(bits_f32(a) - bits_f32(b))
                elif op == 0x05:
                    vgpr[vdst][lane] = f32_bits(bits_f32(b) - bits_f32(a))
                elif op == 0x08:
                    vgpr[vdst][lane] = f32_bits(bits_f32(a) * bits_f32(b))
                elif op == 0x0B:
                    vgpr[vdst][lane] = ((a & 0xFFFFFF) * (b & 0xFFFFFF)) & 0xFFFFFFFF
                elif op == 0x0D:           # v_dot4c_i32_i8
                    acc = vgpr[vdst][lane]
                    if acc >= 0x80000000: acc -= (1 << 32)
                    for k in range(4):
                        ba = (a >> (k * 8)) & 0xFF
                        if ba >= 128: ba -= 256
                        bb = (b >> (k * 8)) & 0xFF
                        if bb >= 128: bb -= 256
                        acc += ba * bb
                    vgpr[vdst][lane] = acc & 0xFFFFFFFF
                elif op == 0x10:
                    vgpr[vdst][lane] = f32_bits(max(bits_f32(a), bits_f32(b)))
                elif op == 0x13:
                    vgpr[vdst][lane] = a if a < b else b
                elif op == 0x14:
                    vgpr[vdst][lane] = a if a > b else b
                elif op == (0x19 if is_g11 else 0x16):
                    vgpr[vdst][lane] = (b >> (a & 31)) & 0xFFFFFFFF
                elif op == (0x1A if is_g11 else 0x18):
                    sb = b - (1 << 32) if b >= (1 << 31) else b
                    vgpr[vdst][lane] = (sb >> (a & 31)) & 0xFFFFFFFF
                elif op == (0x18 if is_g11 else 0x1A):
                    vgpr[vdst][lane] = (b << (a & 31)) & 0xFFFFFFFF
                elif op == 0x1B:
                    vgpr[vdst][lane] = a & b
                elif op == 0x1C:
                    vgpr[vdst][lane] = a | b
                elif op == 0x25:
                    vgpr[vdst][lane] = (a + b) & 0xFFFFFFFF
                elif op == 0x26:
                    vgpr[vdst][lane] = (a - b) & 0xFFFFFFFF
                elif op == 0x27:
                    vgpr[vdst][lane] = (b - a) & 0xFFFFFFFF
                elif op == 0x2B:
                    vgpr[vdst][lane] = f32_bits(bits_f32(vgpr[vdst][lane]) + bits_f32(a) * bits_f32(b))
                elif op == 0x2F:           # v_cvt_pkrtz_f16_f32
                    vgpr[vdst][lane] = f32_to_f16(bits_f32(a)) | (f32_to_f16(bits_f32(b)) << 16)
                else:
                    raise ValueError(f"VOP2 op 0x{op:x}")
            continue

        raise ValueError(f"unknown word 0x{w:08x} at pc={pc-1}")
