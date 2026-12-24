# microlibc

The C library of [mcc](https://github.com/SuperOptimizer/microc), a self-hosting C toolchain. It is written in C23 and
built only by mcc, in three flavours:

| flavour | built by | what it is |
|---|---|---|
| arm64 macOS | `mklibc.sh MCC DIR` | `DIR/lib/libc.a` over the kernel's system calls (`sys/*.s`), headers in `DIR/include` |
| Linux, aarch64 / x86-64 | `mklxlibc.sh MCC DIR [x86_64]` | `DIR/linux` or `DIR/linux-x64`: `libc.a`, `crt1.o`, and on x86-64 `libc.so`, which is also the loader of dynamically linked programs (`ld-mcc-x86_64.so.1`) |
| POSIX host | `mkhostlibc.sh MCC DIR` | what `mcc --hosted` links: the Linux x86-64 library on such a machine, otherwise the Darwin one in `DIR/host` |

mcc finds its C library next to itself, so DIR is the directory of the mcc that will use it.

## Layout

- `src/`: the portable part: stdio, stdlib, strings, formatting, strtod, the math library (IEEE by
  `#pragma float_control(precise, on)` whatever the build's flags), `_Float16` and 128-bit helpers, and the
  run-time support of `-fprofile-generate`, `-fsanitize=undefined` and `-fsanitize=address`.
- `include/`: the headers of the macOS flavour. `linux/include/`, `darwin/include/`: the others'.
  `glibc/include/`: the compiler's own headers for use with the GNU C library (`-mglibc`).
- `sys/`: arm64 macOS system calls and assembly. `linux/src/`, `linux/sys/`: Linux (threads, the dynamic loader,
  networking, `dlopen`); `linux/sys/x86_64/` the x86-64 parts.
- `ext/`: what third-party programs built against this library need (sources fetched and checked by `ext/fetch.sh`,
  configuration written ahead of time).

## In microc

microc vendors this repository at `libc/`, pinned in its `deps.lock` (`sh mkdeps.sh microlibc SHA`), and runs the
scripts from its root (`sh libc/mklxlibc.sh ...`). Each script works out its own directory, so the commands it runs,
and the objects they make, are the same in either place. Change the library here, then bump the pin in microc.

## Tests

    make test MCC=path/to/mcc        # or microbuild test :check-public :build_test

`tests/build.sh` builds every flavour into a scratch directory beside a copy of the mcc and, on x86-64 Linux, links
and runs a program against it both statically and dynamically. microc's own tests (its C, standard-library, thread and
dynamic-linking suites) exercise the library in depth.

## Contributing

This repository is public: `tools/check-public.sh` (run by `make test`, and as a pre-commit hook:
`ln -s ../../tools/pre-commit .git/hooks/pre-commit`) refuses IP addresses, home directories and e-mail addresses
other than no-reply ones, plus any pattern in the gitignored `.private-patterns`.

## Licence

MIT, see LICENSE.
