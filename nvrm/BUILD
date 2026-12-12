# nvrm for microbuild (github.com/SuperOptimizer/microbuild): the Makefile's commands, so the same bytes.
#   microbuild                       libnvrm.a, nvrmtool, mcuda-smi, ioctlspy.so, cubench (in build/)
#   microbuild test :t_cpu           the CPU-side tests
# MCC: the compiler (default: mcc on PATH); SASS: sassy's sources (default ../sassy).
MCC = env("MCC", "mcc")
SASS = env("SASS", "../sassy")   # (as the Makefile spells it: relative in -I and the sources, absolute in the macros)
SASSABS = abspath(SASS)
CFLAGS = words(env("CFLAGS", "-O2"))
NVCFLAGS = CFLAGS + ["-I.", "-I" + SASS, "-DNVRM_CUBIN_H=\"" + SASSABS + "/cubin.h\""]
# sassy's sources but its programs and hazard.c (which sched.c includes); headers as inputs (the Makefile lists none)
SASSSRC = glob([SASS + "/*.c"], exclude = [SASS + "/pxdiff.c", SASS + "/sasstool.c", SASS + "/pxreduce.c", SASS + "/pxtool.c",
                                           SASS + "/remark_tool.c", SASS + "/hazard.c"])
HDRS = ["nvrm.h"] + glob([SASS + "/*.h", SASS + "/*.def", SASS + "/hazard.c", SASS + "/remark.c"])

objects(name = "nvrm_o", cc = MCC, srcs = ["nvrm.c"], inputs = HDRS, copts = NVCFLAGS, obj_dir = ".", flat = True,
        compile = ["$cc", "$copts", "-c", "-o", "$out", "$src"])
objects(name = "cubin_o", cc = MCC, srcs = [SASS + "/cubin.c"], inputs = HDRS, copts = CFLAGS + ["-I" + SASS], obj_dir = ".",
        flat = True, compile = ["$cc", "$copts", "-c", "-o", "$out", "$src"])
c_library(name = "libnvrm", out = "libnvrm.a", cc = MCC, objs = [":nvrm_o", ":cubin_o"], ar = ["ar", "rcs", "$out", "$objs"])
c_binary(name = "nvrmtool", cc = MCC, onestep = True, srcs = ["nvrmtool.c", "nvrm.c"] + SASSSRC, inputs = HDRS,
         copts = NVCFLAGS + ["-DNVRM_SASS_DIR=" + SASSABS], linkopts = ["-lm", "-lpthread"])
c_binary(name = "mcuda-smi", cc = MCC, onestep = True, srcs = ["smi.c"], copts = ["-static"] + CFLAGS)
c_binary(name = "ioctlspy", out = "ioctlspy.so", cc = MCC, onestep = True, srcs = ["ioctlspy.c"], copts = CFLAGS + ["-shared", "-fPIC"],
         linkopts = ["-ldl"])
c_binary(name = "cubench", cc = MCC, onestep = True, srcs = ["cubench.c"], copts = CFLAGS, linkopts = ["-ldl"])
filegroup(name = "default", srcs = [":libnvrm", ":nvrmtool", ":mcuda-smi", ":ioctlspy", ":cubench"])

c_binary(name = "t_cpu_bin", out = "t_cpu", cc = MCC, onestep = True, srcs = ["tests/t_cpu.c", SASS + "/cubin.c"], inputs = HDRS + ["nvrm.c"],
         copts = NVCFLAGS)
test(name = "t_cpu", cmd = [":t_cpu_bin"])
test(name = "precommit", cmd = ["sh", "scripts/precommit.sh", "--all"], data = glob(["**"], exclude = ["build/**"]))
