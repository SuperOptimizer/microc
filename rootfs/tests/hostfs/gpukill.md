# Processes killed from outside on RunPod hosts (2026-12-01): not a bug of ours

**Symptom.** On RunPod pods of the hostfs image (v4, v5; an RTX PRO 6000 MIG 1g.24gb slice in one datacenter and an
RTX PRO 4000 in EU-RO-1; driver 595.112), `gpuinfo -L` died with status 137 (SIGKILL) about 10 ms in, every time.
On the desk it ran. It made no `kill`/`tgkill` call and got no signal-delivery stop, the container's
`memory.events` showed no OOM kill, and renaming or copying the file changed nothing.

**What was found.** Something outside the container kills that exact executable file:
- `itrace.c` (here; build it in the image with `cc -O2 -o itrace itrace.c`, run `itrace OUT prog args`) logs every
  syscall. For each ioctl it logs the fd's path, the request and the argument bytes before the call, and the nested
  parameters of the RM control and alloc calls. With PTRACE_O_TRACEEXIT it records each thread's registers,
  `%fs` bytes and mappings at death, even for a SIGKILL. Both threads were blocked in the kernel when the kill came:
  the main one in an nvidiactl ioctl, the driver's in `ppoll`.
- The ioctl sequence and every argument byte matched, up to the kill, those of a build that ran. The kill landed
  at a different ioctl in each run.
- mcc is deterministic: gpuinfo.c compiled on the pod was byte-identical to the image's `/usr/bin/gpuinfo`
  (sha256 a50d353b...), and both were killed 3/3. The same file with one byte appended after its end ran 3/3. So did
  the same file with its last byte (unloaded string table) changed, same size. Any one-statement change to the
  source also ran.
- Tested and ruled out: the thread pointer block. libcuda.so.1 595 has no `%fs`-relative instruction and no PT_TLS;
  neither has libnvidia-ml.so.1.

**Observed:** the kill comes while the process makes no call that could cause it, and it depends only on the file's
bytes: any change, even one byte past the end, and the program runs.

**Also observed, on EPYC 7352 (Zen 2) hosts the same day** (RTX PRO 4000 pods; the MIG slices were on EPYC 9554 hosts):
- A single-threaded CPU-only program (a vector multiply-add loop, no GPU, no driver) was SIGKILLed about 0.2 s into every
  run longer than about 0.5 s, whatever its bytes or its path. There was no RLIMIT_CPU, and the cgroup quota was 10.2 CPUs.
- Vector float code there ran about 150x slower than on the desk (opt.c's 8x16 kernel: 710-820 ns per k against 4.8),
  although `mcc -march=native` defined `__AVX2__`/`__FMA__` and `/proc/cpuinfo` listed avx2 and fma.
- ultra's own CPU-heavy tests (minutes long) were not killed.

**Cause: not established.** A pod cannot see its host. Hypotheses, none confirmed: process control on the host by
executable identity (fits the gpuinfo observations, not the CPU loop); process control by behaviour; the host's
virtualisation trapping or emulating vector state (would fit the slowness). Nothing in microc was found wrong, and the
imitation layer was left as it was. The only remedy taken: `rootfs/mkhostfs.sh` compiles the tree's revision into gpuinfo
(`gpuinfo -V`, an ordinary version report), so each image's gpuinfo is its own file. `rootfs/tests/hostfs/smoke.sh` checks the
revision, and `rootfs/tests/hostfs/gpu.sh` checks that `gpuinfo -L` answers. ultra's `docs/POD.md` says to prefer the
EPYC 9554 (MIG) hosts. If a later gpuinfo is killed the same way, report it; do not work around it further.

**Reproduce.** On a pod of `ufsm-hostfs:v5` (gpuinfo a50d353b...): `gpuinfo -L; echo $?` gives 137;
`cp /usr/bin/gpuinfo /tmp/g && printf x >> /tmp/g && /tmp/g -L` lists the GPU.
