// vadd.s: c[i] = a[i] + b[i] for i < n; kernel arguments a, b, c (8 bytes each), n (4); blocks of 64, wave32
s_load_dwordx4 s[4:7], s[0:1], 0x0
s_load_dwordx2 s[8:9], s[0:1], 0x10
s_load_dword s10, s[0:1], 0x18
s_waitcnt lgkmcnt(0)
s_lshl_b32 s11, s2, 6
v_add_nc_u32 v0, s11, v0
v_cmp_gt_u32 vcc_lo, s10, v0
s_and_saveexec_b32 s12, vcc_lo
s_cbranch_execz END
v_lshlrev_b32 v1, 2, v0
global_load_dword v2, v1, s[4:5]
global_load_dword v3, v1, s[6:7]
s_waitcnt vmcnt(0)
v_add_f32 v2, v2, v3
global_store_dword v1, v2, s[8:9]
END:
s_endpgm
