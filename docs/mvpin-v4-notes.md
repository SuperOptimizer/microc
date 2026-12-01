# mvpin-20261126: phi moves before a branch (parked 11-29)

Branch on the old ufsm pin 01873d0: v1 24aa19e, v2 603479b, v3 2f9203e. Parked by the lead 11-29: v4 waits on a SASS check, and
the user parked the SASS work. Not on main; main has none of v1-v4 (v2 was on main 92ce831 briefly, superseded).

## The bug
ptx.c `moves_early(live, b, s, t)` decides whether a block's phi moves go before its conditional branch. The test `s > b -> no`
uses block numbers. An unrolled loop's break exit is numbered below its copies, so its moves ran on both paths:
conv1_bwd_fused does 16 copies x 32 moves. The fix makes conv1 1.17x on sm_120 and beats nvcc on sm_86 (head bwd, Co 16:
21.0 / 15.7 / 17.9 ms).

## Variants
| v | rule | result |
|---|---|---|
| v1 | dominance only | f8s / s2_f4 regressed |
| v2 | number AND dominance | PTX of 1318 kernels changed; +300-370 MOV in f4r / f8s / s2_f4 |
| v3 (2f9203e) | dominance only when npreds >= MCC_MVJOIN (8) | 9 production kernels' SASS changed; conv_fwd_f4_k<2,4> / <4,2> +32, <2,2> +40, conv_bwd_w_f8_k<2,1,4> +40 instructions: blocked (lead: a kernel that only gains blocks the merge) |
| v4 | v3, and also >= MCC_MVPHI (16) used phis in the join | written, not committed; its tree (~/microc-jt) is lost |

v4 code (in moves_early, after `if (s > b || t == s || !sb->phis) return 0;`; and `opt_dom(f);` after `vec_find(f);` in the
emitter):

    static int mvjoin = -1, mvphi = -1;
    if (mvjoin < 0) {
        mvjoin = getenv("MCC_LATCHNUM") ? 1 << 30 : getenv("MCC_MVJOIN") ? atoi(getenv("MCC_MVJOIN")) : 8;
        mvphi = getenv("MCC_MVPHI") ? atoi(getenv("MCC_MVPHI")) : 16;
    }
    if (sb->npreds >= (u32)mvjoin && !opt_dominates(s, b)) {
        u32 np = 0, q;
        for (q = sb->phis; q; q = f->ins[q].next)
            np += used[q] != 0;
        if (np >= (u32)mvphi)
            return 0;
    }

## To finish v4
1. Rebuild it on current main. ptx.c has moved since 01873d0, so re-derive the thresholds with an MCC_MVJOIN / MCC_MVPHI sweep.
2. Run the full ufsm PTX scan (deskab/ptxall.sh) and then the SASS scan of every differing unit (sassall.sh, prodx.sh for the
   production kernels). It may merge only if conv1-type kernels alone change. Every kernel that v4 changes must have SASS
   byte-identical to v3's (the lead's rule for reusing v3's test pass); otherwise its GPU tests run again.
3. Run the R11e A/B (/vesuvius/ufsm/mcuda/prof/r11p.argv, P448, >= 3 runs per arm) before moving ufsm's pin.

Open from v3: the GPU tests in gt4.sh (test_ink_splat x3, test_mesh_phase) did not report. test_dcache_batch passed for pin and v3.
