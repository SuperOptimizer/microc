# microrootfs

microrootfs is the root file system of [microc](https://github.com/SuperOptimizer/microc)'s Linux container image, and the
scripts that build its programs with microc's `mcc`:

| path | what |
|---|---|
| `box/`, `mkbox.sh` | mbox: the shell and the POSIX tools in one program (`bin/` of an mcc install) |
| `desk/`, `mkdesk.sh` | mdesk |
| `mkulibs.sh` | the third-party libraries (zlib, ...) as `linux-x64/ext` |
| `mkssh.sh`, `mkbash.sh`, `mkcurl.sh`, `mkgit.sh` | Dropbear, bash, curl and git, built by mcc from their sources (not ours) |
| `mkhostfs.sh` | the image's root file system (`make hostfs` in microc: a tar, then an OCI image) |
| `mkinstall.sh` | an mcc install in a directory of its own (`make desk-install`) |
| `tests/` | mbox's tests (`tests/box.sh`) and the image's (`tests/hostfs.sh`) |

microc vendors microrootfs at `rootfs/`, pinned in its `deps.lock` (`mkdeps.sh`), beside `cuda/` (microcuda), `sass/`
(sassy), `nvrm/` and `libc/` (microlibc). The scripts run from microc's root, with its paths (`rootfs/box/...`,
`libc/...`, `cuda/...`); microc's `make` targets call them.

Site settings stay out of this public repo. `scripts/precommit.sh` (`git config core.hooksPath .githooks`) refuses
host names, addresses, keys and home paths; words to refuse beyond its patterns go in `.precommit.local`, which git
ignores.

License: MIT.
