# microbuild builds itself (the Makefile is the bootstrap)
MCC = env("MCC", env("HOME") + "/.local/mcc/mcc")
EXT = dir(MCC) + "linux-x64/ext"
CFLAGS = ["-static", "-std=c23", "-O2", "-Wall", "-Wextra", "-Werror", "-D_GNU_SOURCE", "-MMD", "-isystem", EXT + "/include"]

c_binary(
    name = "microbuild",
    out = "mb",
    cc = MCC,
    srcs = glob(["src/*.c"]),
    copts = CFLAGS,
    linkopts = ["-L" + EXT + "/lib", "-lzstd"],
)
filegroup(name = "default", srcs = [":microbuild"])
test(name = "selftest", cmd = ["sh", "tests/run.sh", ":microbuild"], data = glob(["tests/**"]))
