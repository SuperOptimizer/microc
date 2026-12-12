# sassy's targets for microbuild (github.com/SuperOptimizer/microbuild); the same commands as the Makefile, so the same bytes
CC = env("CC", "cc")
CFLAGS = ["-std=c89", "-pedantic", "-Wall", "-Wextra", "-Werror", "-O2"]
LIB = ["sass.c", "sasstab.c", "cubin.c", "pass.c", "roles.c", "flow.c", "sched.c", "schedtab.c", "pxpass.c", "px_parse.c",
       "px_isel.c", "px_ra.c", "px_asm.c", "px_cc.c", "px_elf.c", "sasstab89.c", "schedtab89.c", "schedtab86.c", "px_sm8x.c",
       "px_super.c", "sasstab103.c", "schedtab103.c"]
HDRS = glob(["*.h", "remark.c", "hazard.c"])

# the library's sources compiled once, one action each (-MMD tracks the headers and the included remark.c / hazard.c), and
# linked into both tools in the Makefile's source order: the same binaries as its one-command builds
objects(name = "lib", cc = CC, srcs = ["remark_tool.c"] + LIB, inputs = HDRS, copts = CFLAGS + ["-MMD"])
c_binary(name = "sasstool", cc = CC, srcs = ["sasstool.c"], objs = [":lib"], inputs = HDRS, copts = CFLAGS + ["-MMD"])
c_binary(name = "pxtool", cc = CC, srcs = ["pxtool.c"], objs = [":lib"], inputs = HDRS, copts = CFLAGS + ["-MMD"], linkopts = ["-lm"])
c_binary(name = "pxreduce", cc = CC, srcs = ["pxreduce.c"], copts = CFLAGS, onestep = True)
c_binary(name = "pxdiff", cc = CC, srcs = ["pxdiff.c"], copts = CFLAGS, linkopts = ["-ldl"], onestep = True)
alias(name = "default", actual = ":sasstool")

# the CPU tests (each builds its own pxtool into $TMPDIR with $CC, as `make test` runs them)
DATA = glob(["*.c", "*.h", "*.def", "exp/px/*.ptx", "exp/px/ultra/*.ptx", "tests/**"])
test(name = "check-public", cmd = ["sh", "tools/check-public.sh"], data = glob(["**"], exclude = ["build/**"]))
test(name = "pxasm_test", cmd = ["sh", "tests/pxasm.sh"], data = DATA, env = {"CC": CC})
test(name = "pxreduce_test", cmd = ["sh", "tests/pxreduce.sh"], data = DATA, env = {"CC": CC})
test(name = "pxstale_test", cmd = ["sh", "tests/pxstale.sh"], data = DATA, env = {"CC": CC})
test(name = "pxhazard_test", cmd = ["sh", "tests/pxhazard.sh"], data = DATA, env = {"CC": CC})
test(name = "golden_test", cmd = ["sh", "tests/golden.sh"], data = DATA, env = {"CC": CC})
