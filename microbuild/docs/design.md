# microbuild: design

One build tool for every project of ours (microc, nwc, mega, sassy, microlibc, nvrm, microcuda, microrootfs): C23, built
by our own compiler mcc, one static binary of a few hundred KB, no runtime but libc and zstd. Like Bazel in shape
(declarative build files, content-addressed actions, a shared cache, remote execution), small in everything else.

Priorities, in order: correct and reproducible; fast (warm and no-op builds above all); small (tool, outputs, bytes moved
to pods); many targets (linux-x64, linux-arm64, darwin; GPU kernels for sm_120 / sm_100a / sm_103a and AMD).

## Build files
A `BUILD` file per directory, in a small declarative language: a subset of Starlark with no loops, no functions of
your own, no I/O. A file is a list of statements; each is an assignment or a rule call.

    CFLAGS = ["-std=c23", "-O2", "-g", "-Wall", "-Werror"]

    c_library(
        name = "nwc",
        srcs = glob(["src/*.c", "lib/*.c"], exclude = ["src/main.c", "**/*_test.c"]),
        copts = CFLAGS + select({"linux-x64": ["-march=native"], "default": []}),
        per_src_copts = {"lib/sfc.c": ["-Wno-error", "-w"]},
        deps = ["//third_party:volcomp"],
    )
    c_binary(name = "nwc_bin", out = "nwc", srcs = ["src/main.c"] + glob(["src/*_test.c"]), deps = [":nwc"])
    test(name = "quick", bin = ":nwc_bin", args = ["test", "--quick"], shards = 8)

- Values: strings, ints, bools, lists, dicts, `None`. Operators: `+` (lists, strings), `%` formatting.
- Built-ins: `glob(include, exclude)`, `select({platform: value})`, `env("NAME", default)` (an env var that becomes part
  of the key of every action that sees it), `lock("name")` (a pinned dependency's source root, below).
- Labels: `//dir:name`, `:name`, `@dep//dir:name` (a dependency from the lockfile).
- Evaluation is pure and cached: a BUILD file's parsed graph is cached by the hash of the file and of the directory
  listings its globs read. A no-op build stats files; it does not parse.

## Rules
A rule turns attributes into actions. The set is small and written in C inside the tool (no rule language):

| rule | what |
|---|---|
| `c_object` / `c_library` | one compile action per source (`-c`, `-MMD`), then `ar` |
| `c_binary` | compile plus link |
| `test` | runs a binary; cached by its key; shards |
| `gpu_kernel` | `.cu` / PTX to cubin (own SASS or ptxas) for a list of `arch`es; outputs are files like any other |
| `gen` | a declared command: `srcs`, `outs`, `tools`, `cmd` (the escape hatch; `cmd` runs under `sh` from the toolchain) |
| `filegroup`, `alias` | grouping |
| `rootfs_image` | a tree from labels, the lockfile and builder scripts, packed into a reproducible tar.zst (sorted, mtime 0, uid 0) plus an OCI manifest, keyed by the lock hash; no network inside; publishing (ghcr tags) is coordinator's |
| `install` | copies outputs into a tree (`desk-install`) |

Project-specific rules are `gen` macros in a `rules.mb` file (`def` is the one allowed function form: a template that
expands to rule calls; still no loops).

## Platforms and toolchains
- A **platform** is a name plus constraints: `linux-x64`, `linux-arm64`, `darwin-arm64`, `cuda-sm_120`, `cuda-sm_100a`,
  `cuda-sm_103a`, `amd-gfx...`. Every build has a host platform (where tools run) and a target platform; `--target`
  sets the latter and `select()` picks on it. A `gpu_kernel` fans out to its `arch` list as separate actions.
- A **toolchain** is a directory (an mcc install, `~/.local/mcc-<rev>`) plus how to call it. Its identity is a digest
  of the whole install tree, computed once and cached by path + inode + mtime (installs are never changed in place).
  Headers and libraries inside the toolchain are therefore covered by that one digest and are not hashed per action.
- `-march=native` is resolved: the key gets a digest of the host CPU's model and feature flags.
- mcc built by the host `cc` (microc stage 0) uses a `host_cc` toolchain, identified by `cc --version` and the binary's
  digest.

## Lockfile
microc pins sassy, microlibc, nvrm and microcuda in one file, `deps.lock` at its root (format agreed with their owners):

    # name    url                                        rev (40 hex)  path
    microcuda https://github.com/SuperOptimizer/microcuda 0123...abcd   cuda

- Rows are sorted by name; the path is required, and no path is inside another. Each dep is **vendored** at its path,
  exactly `git archive` of url@rev (bytes and exec bits): a plain clone of microc builds offline, on pods and gates.
  microc's `mkdeps.sh NAME REV` bumps a row and re-vendors; `mkdeps.sh --check` (and `microbuild lock check`) verify that
  the vendored tree equals the pin. microbuild never fetches a dep whose vendored tree is present.
- **Lock hash:** sha256 of the normalised file, identical in mkdeps.sh `--hash` and microbuild: strip from `#` to end of
  line, tabs to spaces, runs of spaces to one, trim, drop empty lines, each remaining line ended by one `\n`:
  `sed 's/#.*//' deps.lock | tr '\t' ' ' | tr -s ' ' | sed 's/^ //;s/ $//' | grep -v '^$' | sha256sum`.
  desk-install copies deps.lock beside mcc; nwc and mcuda key their caches on mcc's digest plus this hash, and it enters
  the key of every microbuild action that reads a dep.
- A gitignored `deps.local` (`name dir` lines) overrides a dep with a checkout, for microbuild only; such a build is
  dirty and never uploads, and `--check` and the gate refuse to run while one is present.

## Actions and hashing
An action is: argv, env (a whitelist plus declared `env()` values), cwd, input files, declared outputs. Its **key** is
SHA-256 over, in a fixed order: the format version, the toolchain digest, the host and target platform, argv, the env,
the cwd when the toolchain embeds it (below), and the sorted (path, digest) list of its inputs.

- **File digests:** SHA-256 of the contents, cached in a stat cache (path, size, mtime ns, ctime ns, inode). A file
  whose stat matches is not read. Files modified within the last 2 s of the stat are rehashed next time (the racy-git
  rule).
- **Discovered inputs (headers):** a compile's headers are known only after it runs (`-MMD`). Like ccache's manifest:
  the action's *pre-key* (from its declared inputs) maps to the header sets seen before; for each, the full key adds
  those headers' digests. A hit needs every header's digest to match. Headers under the toolchain are skipped
  (covered by the toolchain digest).
- **Paths:** mcc writes the compile directory into DWARF (`DW_AT_comp_dir`, with `-g`). Until mcc gets
  `-ffile-prefix-map` (a microc change, planned), the cwd is part of the key of an action of such a toolchain, so two
  checkouts don't share `-g` objects but every output is exactly what `make` would write there. With the flag, actions
  run in a fixed virtual root and checkouts share.
- **Outputs** are stored by digest; an action result lists (path, digest, mode) plus exit status and captured
  stdout/stderr (as digests).
- Actions run in the workspace with relative paths, as make does, with inputs checked rather than sandboxed: after an
  action, the files it read (its depfile) must all be declared or discovered inputs, else the build fails
  (`--sandbox` runs the action in a tree of hardlinks for rules without depfiles).

## Execution and the local cache
- The graph is built from the requested targets, then run by a work-stealing pool of `-j` workers (default: the CPUs;
  the laptop's config says 4 and nice 19). Every action first checks the cache; a hit materializes outputs by hardlink
  (or reflink, else copy) from the CAS.
- **Local cache** (`$MICROBUILD_CACHE`, default `~/.cache/microbuild`): `cas/xx/<digest>` (zstd-compressed blobs, level 3,
  long mode for large ones), `ac/xx/<key>` (action results), `stat.db` (the stat cache), `graph/` (parsed BUILD files).
  Writes are atomic (`rename`) and the cache is safe across processes and checkouts. `microbuild gc --max 20G` trims by
  access time.
- **No-op builds:** the stat cache plus a per-workspace `build/.mb-state` (the last build's targets, every input's stat
  and every output's digest) let a no-op build check stats only: a few ms for nwc's ~200 files, no hashing, no parsing.
- Output files are written where make writes them (`build/...`), so make-era scripts and CLAUDE.md commands keep working.

## Remote cache
The shared cache is coordinator's HF-backed cache (a private HF repo). microbuild talks to it through one command,
`MICROBUILD_REMOTE` (default `coord cache`), so it never links HTTP or TLS:

    coord cache has  < digests      # prints the ones present (a local index on the scheduler host)
    coord cache get  DIGEST [FILE|-]
    coord cache put  [FILE|-]       # prints the digest

- Blobs are content-addressed by the SHA-256 of their uncompressed bytes and stored zstd-compressed; action results are
  blobs too, named by their key, and are written last, so a reader never sees a result without its outputs.
- Reads are on by default, writes only from trusted builders (the site's warm builds, the gate, pods running for
  the gate): `--remote-upload`. A dirty build (`deps.local`, a modified toolchain) never uploads.
- Pods: `microbuild fetch //target` downloads only the final outputs a pod needs (not intermediates); with zstd that is
  the minimum download.

## Remote execution through coordinator
- `microbuild build --remote //...` groups runnable actions into batches (by toolchain and platform), uploads their
  missing inputs to the remote cache, and submits one coordinator job per batch:
  `coord submit --json -` with `cmd: ["microbuild", "exec", "<batch digest>"]`, the toolchain's lock revision in
  `vars`, and `dedupe` = the batch digest (the same batch twice runs once).
- On the instance, `microbuild exec` pulls the batch description and its inputs from the cache, runs each action,
  checks its outputs, and puts the results back. The client waits (`coord wait`), then fetches only results it needs.
- GPU kernels for archs no local machine has (sm_100a, sm_103a) compile anywhere (they need no GPU); tests tagged
  `gpu = "sm_103a"` become coordinator jobs with that GPU requirement.
- The microbuild binary reaches instances as a job `inputs` entry (url of a GitHub release asset, sha256, dest):
  the runner fetches and verifies it before the command. Each action's digest is its job's dedupe key (`-d`).

## Tests
- `microbuild test //nwc:quick` runs test targets; a test is an action whose output is its log and exit status, cached
  by its key (the binary's digest, args, env, data files). Tests with `cache = False` or `gpu` tags (GPU, timing,
  external data) always run.
- Sharding: a test with `shards = N` runs N actions with `MB_SHARD=i` and `MB_SHARDS=N` in the env (the test binary
  splits its cases; nwc's runner gets a `--shard i/N`). Shards run in parallel and on remote hosts.
- Output: one line per test, failures' logs printed at the end, `--json` for the gate.

## Query
`microbuild query deps(//nwc:nwc)`, `rdeps(...)`, `//...` (all targets), `--outputs`, `--actions` (argv of each),
`--why //x` (which input changed since the last build: the key diff).

## Command line
    microbuild [build] [TARGET...]    # default: the workspace's `default` targets
    microbuild test TARGET...  |  query EXPR  |  run TARGET -- ARGS  |  clean  |  gc  |  lock fetch|update|check
    -j N, --target PLATFORM, --remote, --remote-upload, --keep-going, -v (print argv), --explain

## Size and code
C23, a handful of files: parser (~1k lines), graph and rules (~1.5k), hashing/stat cache (~0.5k), executor (~0.5k),
cache and remote (~0.5k). SHA-256 in-tree; zstd from microc's ext libraries. Built by mcc with a 10-line Makefile (the
bootstrap) and then by itself.

## Migration
Each repo keeps `make` as a thin shim during the switch (`all: ; microbuild build //:default`, plus each target CLAUDE.md
and the gate call), so documented commands and the gate keep working; the shim goes once nothing calls it.

1. **nwc** first: `build/nwc`, `build/libnwc.a`, `build/examples/*` byte-identical to make's (verified by `cmp`), then
   the Makefile becomes the shim; tests through `microbuild test`. Lands through the gate.
2. **microc**: stage 0 mcc and `libc.a` byte-identical, then tools, x64, cuda, desk-install as rules (`gen` around the
   existing mk*.sh scripts first, rules replacing them one by one); `deps.lock` once sassy/microlibc/nvrm/microcuda are
   split out.
3. **mega**, then each split repo as it appears (sassy, microlibc, nvrm, microcuda, microrootfs), with their owners.
4. Remote cache once coordinator's cache command exists; remote execution after.

## Status (2026-12-11)
- **Done:**
  - the language (plus abspath, readfile, cksum);
  - the objects (obj_name), c_library, c_binary, c_binaries, gen (out_dirs: whole trees, nested, absent), test
    (cached, sharded, tools), copy, filegroup, gpu_kernel, rootfs_image (OCI layout), install rules;
  - keys with -MMD manifests, the stat cache, the zstd CAS/AC and early cutoff; parallel store and restore, -n, gc;
  - the remote cache over `coord cache` (live; records staged, one flush per build) and remote execution
    (remote_exec, `microbuild exec-spec`, `$MICROBUILD_EXEC`).
- **Migrated (outputs byte-identical to make's, make kept as a shim):** nwc (main), sassy, microlibc, nvrm, recon (main);
  microc stage 0 (a950's mcc bump), microc tools/x64/cuda and hostfs (wf/mbtools, next bump); mega (two branches with
  its owner). microcuda builds inside microc (:cuda). Dashboard: coordinator site/feeds/microbuild.json.
- **Next:** remote exec through a blocking `coord submit` (ad5a), uploads from gate/warm/tune at the gate cutover,
  microrootfs's :hostfs (vendored microc), microc desk-install as an install target, lockfile fetch.
- **Learned:**
  - GNU make's `$(wildcard)` sorts by the locale (glob(3) collates). The same tree linked mcc in another function
    order under en_US.UTF-8 than under C. microbuild sorts by bytes; microc's Makefile now uses `$(sort ...)`.
  - The same locale bug was in nvrm's, recon's and microbuild's own Makefiles (link order), and in mkcuda.sh's
    SASS stamp; all sorted / LC_ALL=C now.
  - mcc writes the cwd into -g objects until `-ffile-prefix-map` (microc, a950) is installed. Until then the cwd is
    in the key of such actions. With the map, the key drops it.

## Not doing
No Python/Java, no daemon (the stat cache makes a daemon unnecessary for our tree sizes), no general rule language,
no sandboxing by default (input checking instead), no network code in the tool.
