# Unfinished work, kept as patches

Not built. `sass-exp/` moved to sassy (github.com/SuperOptimizer/sassy, `exp/wip/`; vendored here at `sass/exp/wip/`) (branch sass-exp-wip-backup, 13cfadd): own-SASS scheduling and register-allocation experiments,
each behind an environment switch (PX_SCHEDM, PX_RAWHY, PX_RAPK, SASS_SCHED_HYB, SASS_SCHED_BARS; cl_order and BSYNC
open by default under SASS_SCHED_BSYNCCLOSE; PX_RALDW and ra_sinkst). They apply to sass/ as it was at ab9c4f6^, and conflict
in 11 places with sass/ since; `git am` them on that commit to read or rework them.
