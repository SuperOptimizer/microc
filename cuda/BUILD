# microcuda for microbuild (github.com/SuperOptimizer/microbuild). microc vendors this repository at cuda/ and builds it
# from its root (its BUILD's :cuda, cuda/mkcuda.sh): that is where the run time of an mcc install comes from. Here, the
# same script on this checkout, in a microc-shaped tree of copies (scripts/stage.sh), and the tests that need no GPU.
#   microbuild                   build/cudahw: mcudahw (lib64/libcudart.a and the headers), the run time on NVIDIA's driver
#   microbuild test :precommit
# MCC: the mcc (default ~/.local/mcc/mcc); SASS, NVRM, LIBC: checkouts of sassy, nvrm and microlibc (default ../sassy,
# ../nvrm, ../microlibc), at the revisions microc's deps.lock pins for the same bytes as an install's.
MCC = env("MCC", env("HOME") + "/.local/mcc/mcc")
SASS = env("SASS", "../sassy")
NVRM = env("NVRM", "../nvrm")
LIBC = env("LIBC", "../microlibc")
SRC = glob(["**"], exclude = ["build/**", ".git/**"])
DEPS = glob([SASS + "/**", NVRM + "/**", LIBC + "/**"], exclude = [SASS + "/build/**", NVRM + "/build/**", LIBC + "/build/**",
                                                                   SASS + "/.git/**", NVRM + "/.git/**", LIBC + "/.git/**"])

gen(
    name = "mcudahw",
    srcs = SRC + DEPS,
    tools = [MCC],
    out_dirs = ["cudahw"],
    cmd = "sh scripts/stage.sh " + MCC + " build " + SASS + " " + NVRM + " " + LIBC,
    env = {"FPFLAGS": env("FPFLAGS", "-ffast-math")},
)
filegroup(name = "default", srcs = [":mcudahw"])

test(name = "precommit", cmd = ["sh", "scripts/precommit.sh", "--all"], data = SRC)
