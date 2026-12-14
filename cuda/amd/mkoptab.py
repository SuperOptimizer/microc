#!/usr/bin/env python3
# mkoptab.py OPS.txt > gcn_optab.h: the opcode of each instruction of OPS.txt on each target, read back from an
# assembler that knows AMDGPU (LLVM_MC, default llvm-mc): a check of the numbers the ISA manuals give, kept as
# data in the source (nothing needs an assembler to build). Also the mnemonic each target spells it with.
import os, re, subprocess, sys

MC = os.environ.get('LLVM_MC', 'llvm-mc')
TARGETS = [('gfx10', 'gfx1030'), ('gfx11', 'gfx1100'), ('gfx12', 'gfx1200'), ('gfx942', 'gfx942')]

# where the opcode is in the first dword, by target family and format: (shift, bits)
FIELDS = {
    'gfx10': dict(SOP2=(23, 7), SOPK=(23, 5), SOP1=(8, 8), SOPC=(16, 7), SOPP=(16, 7), SMEM=(18, 8), VOP2=(25, 6),
                  VOP1=(9, 8), VOPC=(17, 8), VOP3=(16, 10), VOP3B=(16, 10), VOP3P=(16, 7), DS=(18, 8), GLOBAL=(18, 7), FLAT=(18, 7), MUBUF=(18, 7)),
    'gfx942': dict(SOP2=(23, 7), SOPK=(23, 5), SOP1=(8, 8), SOPC=(16, 7), SOPP=(16, 7), SMEM=(18, 8), VOP2=(25, 6),
                   VOP1=(9, 8), VOPC=(17, 8), VOP3=(16, 10), VOP3B=(16, 10), VOP3P=(16, 7), DS=(17, 8), GLOBAL=(18, 7), FLAT=(18, 7), MUBUF=(18, 7)),
}
FIELDS['gfx11'] = dict(FIELDS['gfx10'])
FIELDS['gfx12'] = dict(FIELDS['gfx10'], SMEM=(13, 6), GLOBAL=(14, 8), FLAT=(14, 8))

RENAME11 = [
    (r'^s_load_dwordx16\b', 's_load_b512'), (r'^s_load_dwordx8\b', 's_load_b256'), (r'^s_load_dwordx4\b', 's_load_b128'),
    (r'^s_load_dwordx2\b', 's_load_b64'), (r'^s_load_dword\b', 's_load_b32'),
    (r'^global_load_dwordx4\b', 'global_load_b128'), (r'^global_load_dwordx3\b', 'global_load_b96'),
    (r'^global_load_dwordx2\b', 'global_load_b64'), (r'^global_load_dword\b', 'global_load_b32'),
    (r'^global_load_ubyte\b', 'global_load_u8'), (r'^global_load_sbyte\b', 'global_load_i8'),
    (r'^global_load_ushort\b', 'global_load_u16'), (r'^global_load_sshort\b', 'global_load_i16'),
    (r'^global_store_dwordx4\b', 'global_store_b128'), (r'^global_store_dwordx3\b', 'global_store_b96'),
    (r'^global_store_dwordx2\b', 'global_store_b64'), (r'^global_store_dword\b', 'global_store_b32'),
    (r'^global_store_byte\b', 'global_store_b8'), (r'^global_store_short\b', 'global_store_b16'),
    (r'^global_atomic_cmpswap_x2\b', 'global_atomic_cmpswap_b64'), (r'^global_atomic_cmpswap\b', 'global_atomic_cmpswap_b32'),
    (r'^global_atomic_swap_x2\b', 'global_atomic_swap_b64'), (r'^global_atomic_swap\b', 'global_atomic_swap_b32'),
    (r'^global_atomic_add_x2\b', 'global_atomic_add_u64'), (r'^global_atomic_sub_x2\b', 'global_atomic_sub_u64'),
    (r'^global_atomic_smin_x2\b', 'global_atomic_min_i64'), (r'^global_atomic_umin_x2\b', 'global_atomic_min_u64'),
    (r'^global_atomic_smax_x2\b', 'global_atomic_max_i64'), (r'^global_atomic_umax_x2\b', 'global_atomic_max_u64'),
    (r'^global_atomic_and_x2\b', 'global_atomic_and_b64'), (r'^global_atomic_or_x2\b', 'global_atomic_or_b64'),
    (r'^global_atomic_xor_x2\b', 'global_atomic_xor_b64'), (r'^global_atomic_fmin_x2\b', 'global_atomic_min_f64'),
    (r'^global_atomic_fmax_x2\b', 'global_atomic_max_f64'),
    (r'^global_atomic_add_f32\b', 'global_atomic_add_f32'),
    (r'^global_atomic_add\b', 'global_atomic_add_u32'), (r'^global_atomic_sub\b', 'global_atomic_sub_u32'),
    (r'^global_atomic_smin\b', 'global_atomic_min_i32'), (r'^global_atomic_umin\b', 'global_atomic_min_u32'),
    (r'^global_atomic_smax\b', 'global_atomic_max_i32'), (r'^global_atomic_umax\b', 'global_atomic_max_u32'),
    (r'^global_atomic_and\b', 'global_atomic_and_b32'), (r'^global_atomic_or\b', 'global_atomic_or_b32'),
    (r'^global_atomic_xor\b', 'global_atomic_xor_b32'), (r'^global_atomic_inc\b', 'global_atomic_inc_u32'),
    (r'^global_atomic_dec\b', 'global_atomic_dec_u32'), (r'^global_atomic_fmin\b', 'global_atomic_min_f32'),
    (r'^global_atomic_fmax\b', 'global_atomic_max_f32'),
    (r'^ds_read2_b32\b', 'ds_load_2addr_b32'), (r'^ds_read2_b64\b', 'ds_load_2addr_b64'),
    (r'^ds_write2_b32\b', 'ds_store_2addr_b32'), (r'^ds_write2_b64\b', 'ds_store_2addr_b64'),
    (r'^ds_read_', 'ds_load_'), (r'^ds_write_', 'ds_store_'),
    (r'^ds_wrxchg_rtn_', 'ds_storexchg_rtn_'), (r'^ds_cmpst_rtn_', 'ds_cmpstore_rtn_'),
    (r'^s_andn2_saveexec_', 's_and_not1_saveexec_'), (r'^s_andn2_', 's_and_not1_'), (r'^s_orn2_', 's_or_not1_'),
    (r'^s_flbit_i32_b32\b', 's_clz_i32_u32'), (r'^s_flbit_i32\b', 's_cls_i32'), (r'^s_ff1_i32_b32\b', 's_ctz_i32_b32'),
    (r'^s_ff1_i32_b64\b', 's_ctz_i32_b64'), (r'^s_bcnt1_', 's_bcnt1_'),
    (r'^v_ffbh_u32\b', 'v_clz_i32_u32'), (r'^v_ffbl_b32\b', 'v_ctz_i32_b32'), (r'^v_ffbh_i32\b', 'v_cls_i32'),
    (r'^v_cvt_pkrtz_f16_f32\b', 'v_cvt_pk_rtz_f16_f32'), (r'^s_waitcnt_vscnt\b', 's_waitcnt_vscnt'),
]
# gfx12 on top of gfx11's names
RENAME12 = [(r'^s_waitcnt_vscnt\b', 's_wait_storecnt'), (r'^s_waitcnt_lgkmcnt\b', 's_wait_kmcnt'),
            (r'^s_waitcnt_vmcnt\b', 's_wait_loadcnt'), (r'^s_load_b', 's_load_b'),
            (r'\bglc\b', 'th:TH_ATOMIC_RETURN'), (r'^v_cvt_rpi_i32_f32\b', 'v_cvt_nearest_i32_f32'),
            (r'^v_cvt_flr_i32_f32\b', 'v_cvt_floor_i32_f32'), (r'^v_max_f32\b', 'v_max_num_f32'), (r'^v_min_f32\b', 'v_min_num_f32'),
            (r'^v_max_f16\b', 'v_max_num_f16'), (r'^v_min_f16\b', 'v_min_num_f16'), (r'^v_max_f64\b', 'v_max_num_f64'),
            (r'^v_min_f64\b', 'v_min_num_f64'), (r'^v_max3_f32\b', 'v_max3_num_f32'), (r'^v_min3_f32\b', 'v_min3_num_f32'),
            (r'^v_med3_f32\b', 'v_med3_num_f32'), (r'^global_atomic_min_f32\b', 'global_atomic_min_num_f32'),
            (r'^global_atomic_max_f32\b', 'global_atomic_max_num_f32'), (r'^ds_min_f32\b', 'ds_min_num_f32'),
            (r'^ds_max_f32\b', 'ds_max_num_f32'), (r'^ds_min_rtn_f32\b', 'ds_min_num_rtn_f32'), (r'^ds_max_rtn_f32\b', 'ds_max_num_rtn_f32'),
            (r'^s_memtime\b', 's_getreg_b32'), (r'^s_memrealtime\b', 's_getreg_b32')]
RENAME942 = [(r'\bvcc_lo\b', 'vcc'), (r'^v_add_nc_u32\b', 'v_add_u32'), (r'^v_sub_nc_u32\b', 'v_sub_u32'),
             (r'^v_subrev_nc_u32\b', 'v_subrev_u32'), (r'^v_add_co_ci_u32\b', 'v_addc_co_u32'),
             (r'^v_sub_co_ci_u32\b', 'v_subb_co_u32'), (r'^v_subrev_co_ci_u32\b', 'v_subbrev_co_u32'),
             (r'_saveexec_b32 s0, s1', '_saveexec_b64 s[0:1], s[2:3]'), (r'\bglc\b', 'sc0'),
             (r'^v_cvt_pkrtz_f16_f32\b', 'v_cvt_pkrtz_f16_f32'), (r'^v_fmac_f16\b', 'v_fmac_f16'),
             (r'^v_mad_u32_u24\b', 'v_mad_u32_u24'), (r'^v_add_f16\b', 'v_add_f16')]

def asm(mcpu, text):
    p = subprocess.run([MC, '-arch=amdgcn', '-mcpu=' + mcpu, '-show-encoding'], input=text + '\n',
                       capture_output=True, text=True)
    m = re.search(r'encoding: \[([^\]]*)\]', p.stdout)
    if p.returncode or not m:
        return None, None
    b = [int(x, 16) for x in m.group(1).split(',')]
    mn = p.stdout.strip().split('\n')[-1].split()[0]
    return b, mn

def variants(fam, text):
    out = [text]
    t = text
    if fam in ('gfx11', 'gfx12'):
        fl = t.startswith('flat_')
        if fl:
            t = 'global_' + t[5:]
        for a, b in RENAME11:
            t = re.sub(a, b, t)
        if fl:
            t = 'flat_' + t[7:]
        out.append(t)
    if fam == 'gfx12':
        for a, b in RENAME12:
            t = re.sub(a, b, t)
        out.append(t)
    if fam == 'gfx942':
        for a, b in RENAME942:
            t = re.sub(a, b, t)
        out.append(t)
    return out

def main():
    rows = []
    for line in open(sys.argv[1]):
        line = line.strip()
        if not line or line[0] == '#':
            continue
        fmt, sample = line.split(None, 1)
        name = sample.split()[0]
        ops, names = [], []
        for fam, mcpu in TARGETS:
            op, nm = -1, ''
            for v in variants(fam, sample):
                b, mn = asm(mcpu, v)
                if b:
                    w = b[0] | b[1] << 8 | b[2] << 16 | b[3] << 24
                    f = fmt
                    # (a VOP1/2/C sample may come back as VOP3 on a target that has no short form: -2, see below)
                    if fmt in ('VOP1', 'VOP2', 'VOPC') and len(b) == 8 and fam != 'gfx942' and (w >> 26) == 0x35:
                        op, nm = -2, mn
                        break
                    sh, bits = FIELDS[fam][f]
                    op, nm = (w >> sh) & ((1 << bits) - 1), mn
                    break
            ops.append(op)
            names.append(nm.replace('_e32', '').replace('_e64', '') if nm else '')
        rows.append((fmt, name, ops, names))
        bad = [TARGETS[i][0] for i in range(len(TARGETS)) if ops[i] < 0]
        if bad:
            sys.stderr.write('%s: none on %s\n' % (name, ' '.join(bad)))
    print('/* gcn_optab.h: made by cuda/amd/mkoptab.py from cuda/amd/gcn_ops.txt. G(FORMAT, ENUM, gfx10, gfx11, gfx12, gfx942,')
    print('   and the names on gfx10, gfx11, gfx12, gfx942); -1: the target has none. */')
    for fmt, name, ops, names in rows:
        print('G(%s, %s, %s, %s)' % (fmt, name.upper(), ', '.join('%d' % o for o in ops),
                                     ', '.join('"%s"' % n for n in names)))

main()
