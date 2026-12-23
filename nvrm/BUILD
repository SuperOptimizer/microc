# nvrm for microbuild (github.com/SuperOptimizer/microbuild): the Makefile's commands, so the same bytes.
#   microbuild                       libnvrm.a, nvrmtool, mcuda-smi, ioctlspy.so, cubench, nvgsp (in build/)
#   microbuild test :t_cpu :t_gsp :t_own :t_share    the CPU-side tests
# MCC: the compiler (default: mcc on PATH); SASS: sassy's sources (default ../sassy).
MCC = env("MCC", "mcc")
SASS = env("SASS", "../sassy")   # (as the Makefile spells it: relative in -I and the sources, absolute in the macros)
SASSABS = abspath(SASS)
CFLAGS = words(env("CFLAGS", "-O2"))
NVCFLAGS = CFLAGS + ["-I.", "-I" + SASS, "-DNVRM_CUBIN_H=\"" + SASSABS + "/cubin.h\""]
# sassy's sources but its programs and hazard.c (which sched.c includes); headers as inputs (the Makefile lists none)
SASSSRC = glob([SASS + "/*.c"], exclude = [SASS + "/pxdiff.c", SASS + "/sasstool.c", SASS + "/pxreduce.c", SASS + "/pxtool.c",
                                           SASS + "/remark_tool.c", SASS + "/hazard.c"])
OWN = ["own.c", "share.c", "gsp.c", "gsp_mem.c", "gsp_chan.c", "gsp_vfio.c"]   # the card without a kernel driver
OWNH = ["own.h", "share.h", "gsp.h", "gsp_abi.h", "gsp_vadd.h", "ranges.h"]
HDRS = ["nvrm.h"] + OWNH + glob([SASS + "/*.h", SASS + "/*.def", SASS + "/hazard.c", SASS + "/remark.c"])

objects(name = "nvrm_o", cc = MCC, srcs = ["nvrm.c"] + OWN, inputs = HDRS, copts = NVCFLAGS, obj_dir = ".", flat = True,
        compile = ["$cc", "$copts", "-c", "-o", "$out", "$src"])
objects(name = "cubin_o", cc = MCC, srcs = [SASS + "/cubin.c"], inputs = HDRS, copts = CFLAGS + ["-I" + SASS], obj_dir = ".",
        flat = True, compile = ["$cc", "$copts", "-c", "-o", "$out", "$src"])
c_library(name = "libnvrm", out = "libnvrm.a", cc = MCC, objs = [":nvrm_o", ":cubin_o"], ar = ["ar", "rcs", "$out", "$objs"])
c_binary(name = "nvrmtool", cc = MCC, onestep = True, srcs = ["nvrmtool.c", "nvrm.c"] + OWN + SASSSRC, inputs = HDRS,
         copts = NVCFLAGS + ["-DNVRM_SASS_DIR=" + SASSABS], linkopts = ["-lm", "-lpthread"])
c_binary(name = "mcuda-smi", cc = MCC, onestep = True, srcs = ["smi.c"], copts = ["-static"] + CFLAGS)
c_binary(name = "ioctlspy", out = "ioctlspy.so", cc = MCC, onestep = True, srcs = ["ioctlspy.c"], copts = CFLAGS + ["-shared", "-fPIC"],
         linkopts = ["-ldl"])
c_binary(name = "cubench", cc = MCC, onestep = True, srcs = ["cubench.c"], copts = CFLAGS, linkopts = ["-ldl"])
c_binary(name = "nvgsp", cc = MCC, onestep = True, srcs = ["gsptool.c", "serve.c"] + OWN, inputs = OWNH,
         copts = ["-static"] + CFLAGS)
filegroup(name = "default", srcs = [":libnvrm", ":nvrmtool", ":mcuda-smi", ":ioctlspy", ":cubench", ":nvgsp"])

c_binary(name = "t_cpu_bin", out = "t_cpu", cc = MCC, onestep = True, srcs = ["tests/t_cpu.c"] + OWN + [SASS + "/cubin.c"], inputs = HDRS + ["nvrm.c"],
         copts = NVCFLAGS)
test(name = "t_cpu", cmd = [":t_cpu_bin"])
c_binary(name = "t_gsp_bin", out = "t_gsp", cc = MCC, onestep = True, srcs = ["tests/t_gsp.c", "tests/t_gsp_mem.c", "tests/t_gsp_chan.c", "tests/fakecard.c", "gsp.c", "gsp_mem.c", "gsp_chan.c"],
         inputs = ["gsp.h", "gsp_abi.h", "gsp_vadd.h", "ranges.h", "tests/fakecard.h", "tests/fakechan.h", "tests/fakefw.h"], copts = CFLAGS)
test(name = "t_gsp", cmd = [":t_gsp_bin"], data = ["tests/gsp_tinygrad.txt", "tests/gsp_golden.txt"])
c_binary(name = "t_own_bin", out = "t_own", cc = MCC, onestep = True,
         srcs = ["tests/t_own.c", "tests/fakevfio.c", "tests/fakecard.c", "nvrm.c", "own.c", "share.c", "gsp.c", "gsp_mem.c", "gsp_chan.c", SASS + "/cubin.c"],
         inputs = HDRS + ["tests/fakevfio.h", "tests/fakecard.h", "tests/fakechan.h", "tests/fakefw.h", "tests/vadd_cubin.h"], copts = NVCFLAGS, linkopts = ["-lpthread"])
test(name = "t_own", cmd = [":t_own_bin"])
c_binary(name = "t_share_bin", out = "t_share", cc = MCC, onestep = True,
         srcs = ["tests/t_share.c", "serve.c", "tests/fakevfio.c", "tests/fakecard.c", "nvrm.c", "own.c", "share.c", "gsp.c", "gsp_mem.c", "gsp_chan.c", SASS + "/cubin.c"],
         inputs = HDRS + ["tests/fakevfio.h", "tests/fakecard.h", "tests/fakechan.h", "tests/fakefw.h", "tests/vadd_cubin.h"], copts = NVCFLAGS, linkopts = ["-lpthread"])
test(name = "t_share", cmd = [":t_share_bin"])
test(name = "precommit", cmd = ["sh", "scripts/precommit.sh", "--all"], data = glob(["**"], exclude = ["build/**"]))
