# microbuild

The build tool of our projects (microc, nwc, mega, sassy, microlibc, nvrm, microcuda, microrootfs). It builds from declarative
`BUILD` files. Actions are content-addressed and cached in a zstd store shared across checkouts. It is a single static C23
binary built by mcc. The design is in [docs/design.md](docs/design.md).

    make MCC=~/.local/mcc-<rev>/mcc       # the bootstrap: build/microbuild
    microbuild                            # the root BUILD's `default` target (else all of its non-test targets)
    microbuild :examples //sub:lib        # targets
    microbuild test [:quick]              # tests (default: every test of the root BUILD)
    microbuild build/libnwc.a             # an output path: only what that file needs
    microbuild query [--outputs|--actions] [TARGET...]
    microbuild gc                         # trim the cache to MICROBUILD_CACHE_MAX (default 20G; also hourly by itself)
    microbuild lock hash [deps.lock]      # the lockfile's hash, byte for byte mkdeps.sh --hash's
    options: -j N (MICROBUILD_JOBS), -k, -n (print what would run, as make -n), -s (quiet), -v (print commands),
             --nice N (MICROBUILD_NICE), --platform P, -C DIR

- **Workspace:** the top of the git checkout, or `$MICROBUILD_ROOT`. Every action runs there, with relative paths, as make does.
- **Outputs:** they go to `build/<package>/...`, where make put them.
- **Cache:** `$MICROBUILD_CACHE`, default `~/.cache/microbuild`. One cache serves every checkout and every process.
- **Remote cache:** `MICROBUILD_REMOTE="coord cache"` (coordinator's HF-backed store; `tests/fakeremote.sh` is a stand-in).
  It is read after a local miss. With `MICROBUILD_REMOTE_UPLOAD=1` (trusted builders only) outputs and records are uploaded:
  records staged (`COORD_CACHE_DEFER=1`) and committed by one `flush` at the build's end.
- **Remote execution:** a `gen` or `test` with `remote_exec = True` that misses both caches is run by
  `$MICROBUILD_EXEC KEY` (e.g. `coord submit --wait -k exec -w vast -- microbuild exec-spec`, a GPU test on a
  pod). The action's spec (argv, declared env, inputs by digest, outputs) and its input blobs go to the remote cache; the
  worker fetches them into a scratch directory, runs it, and puts its result under the same key, so the client gets an
  ordinary, verified remote hit; the worker recomputes the key from the spec and refuses a mismatch (a spec is a request), and with no result the action runs here. A failing remote test prints the worker's log. Inputs outside the workspace (a
  toolchain) must be on the worker with the same digest. Clients need `MICROBUILD_REMOTE_REQUEST=1` (blobs and specs only); workers `MICROBUILD_REMOTE_UPLOAD=1` (results).
- **Environment:** actions see only PATH, HOME and TMPDIR plus what a rule declares in `env`. Declared variables enter the
  key, so an `MCC_*` knob changes the key instead of silently changing the output.

## BUILD files
A subset of Starlark with no loops and no functions of your own:
- **Statements:** `NAME = expr` and rule calls.
- **Values:** strings, ints, `True`/`False`/`None`, lists and dicts. `+` concatenates; `"%s-%d" % [a, b]` formats; `a if c else b`.
- **Built-ins:**
  - `glob([patterns], exclude=[...])`: `*` and `?` match within a segment, `**` matches any depth. Each pattern's matches are
    sorted and appended in pattern order, like make's `$(wildcard)`.
  - `select({"linux-x64": v, "default": w})`: picks on the target platform (`--platform`; the default is the host:
    `linux-x64`, `linux-arm64`, `darwin-arm64`).
  - `env("NAME", default)`, `dir(path)` (make's `$(dir)`), `exists(path)` and `words(string)` (split on whitespace).
  - `abspath(p)`: make's `$(abspath)`: p from the workspace root, made absolute lexically.
  - `readfile(path, default)`: make's `$(shell cat F)`: the file's contents, trailing whitespace trimmed (an mcc install's VERSION).
  - `cksum([files])`: POSIX cksum of the files' concatenation, as a string.
  - `x[i]` and `x[a:b]` index and slice lists and strings.
- **Labels:** `:name` in the same BUILD, `//dir:name` in another. Source paths are relative to the BUILD file's directory.

### Rules
The C rules expand command templates so they reproduce a Makefile's command lines exactly (and so its bytes).
Template words: `$cc $copts $src $srcs $out $objs $libs $linkopts`; any other word is taken literally.

| rule | attributes |
|---|---|
| `objects` | `cc` (a path: its install directory is the toolchain; or a label: a compiler built here), `srcs`, `copts`, `per_src_copts` ({src: [flags appended]}), `inputs` (extra inputs of every compile), `per_src_inputs` ({src: [files]}: `#embed`s and the like), `obj_dir`, `flat` (objects by basename), `obj_name` (the object's name, `%s` the source's stem: `"%s.cu.o"`, `"ultra_%s.o"`), `compile` (default `["$cc","$copts","-c","$src","-o","$out"]`), `compile_s` (for `.s`; default `["$cc","as","-o","$out","$src"]`). Objects go to `build/<pkg>/<obj_dir>/<src>.o`. `-MMD` in the flags: the `.d` is an output and its headers become inputs. |
| `c_library` | as `objects`, plus `out` (default `lib<name>.a`) and `ar` (default `["$cc","ar","$out","$objs"]`) |
| `c_binary` | as `objects`, plus `out` (default the name), `objs` (labels whose objects are linked), `deps` (labels whose outputs, e.g. archives, are `$libs`), `linkopts`, `link` (default `["$cc","$copts","-o","$out","$objs","$libs","$linkopts"]`), `onestep = True` (compile and link in one command: `$srcs` in place of `$objs`) |
| `c_binaries` | one `onestep` `c_binary` per source: `build/<pkg>/<out_dir>/<src without .c>` |
| `gen` | `cmd` (a list: argv; or a string: `/bin/sh -c`, with `$(SRCS) $(OUTS) $(OUT) $(OUT_DIR)`), `srcs`, `outs`, `out_dirs` (directories written whole: removed before the command, stored file by file with modes and links, restored whole; an input under or holding one depends on it), `tools`, `env`, `cache` |
| `test` | `cmd` (argv; a label is replaced by its outputs), `data`, `tools` (files outside the workspace it runs, an mcc: keyed by content), `env`, `shards` (N actions with `MB_SHARD`, `MB_SHARDS`), `cache` (default True: a passing test with the same key does not rerun). Logs: `build/.mb/test/...` |
| `copy` | `srcs` to `build/<pkg>/<out_dir>/` |
| `rootfs_image` | `cmd` (a `/bin/sh` command that writes `$(TAR)`: a root file system as a tar, deterministic: `SOURCE_DATE_EPOCH` is `epoch`, default 0), `srcs`, `tools`, `env`, `lock` (the lockfile: an input, its hash in the manifest as `org.superoptimizer.lock`), `arch` (default amd64). Outputs `<name>.tar` and `<name>.oci/`: an OCI image layout (oci-layout, index.json, blobs/sha256/: config, manifest, the tar as a zstd layer at level 19) and `<name>.tar.zst`, a link to the layer. The same tar gives the same digests anywhere; the layout step is `microbuild oci`, keyed by the microbuild binary. Publishing is outside the rule. |
| `gpu_kernel` | `srcs` (`.cu`), `cc` (an mcc), `copts`, `archs` (mcc's `--cuda-arch`: `1200a`, `1000a`, `1030a`, ...; default `1200a`), `sass` (`own`: `pxtool elf`, sassy's own SASS, `SASS_SM` from the arch; or `ptxas`, NVIDIA's, as a reference), `pxtool` / `ptxas` (a path or a label), `inputs`. Per source and arch: `<stem>.<arch>.o` and `.ptx` (mcc `--ptx-out`), then `<stem>.<arch>.cubin`, each step its own action. |
| `install` | `srcs` (outputs: files, links, whole `out_dirs` trees), `dest` (a directory outside the workspace, e.g. `env("DEST", "")`), `strip_prefix` (default `build/<pkg>`). Never cached; files already identical in `dest` are left alone. Output: `build/.mb/install/<pkg>/<name>.list`. |
| `filegroup` / `alias` | `srcs` / `actual` |

### Example
A library, tools and tests (sassy's shape):

    CC = env("CC", "cc")
    CFLAGS = ["-std=c89", "-pedantic", "-Wall", "-Wextra", "-Werror", "-O2"]
    c_library(name = "sass", cc = CC, srcs = glob(["sass.c", "sasstab*.c", "cubin.c"]), copts = CFLAGS)
    c_binary(name = "pxtool", cc = CC, srcs = ["pxtool.c"], deps = [":sass"], copts = CFLAGS)
    c_binary(name = "pxdiff", cc = CC, srcs = ["pxdiff.c"], deps = [":sass"], copts = CFLAGS, linkopts = ["-ldl"])
    test(name = "px", cmd = ["sh", "tests/run.sh", ":pxtool"], data = glob(["tests/*.sh"]))

Make keeps working during a migration as a thin shim over `microbuild`.

## Public repository
Run `git config core.hooksPath hooks`: the hooks scan every commit for secrets and site specifics (`tools/secretscan.py`,
with the site's own patterns in the gitignored `.secret-patterns`).

## Licence

MIT, see LICENSE.
