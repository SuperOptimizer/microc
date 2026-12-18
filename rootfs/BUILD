# microrootfs for microbuild (github.com/SuperOptimizer/microbuild). microc vendors this repository at rootfs/ and runs its
# scripts from its root: the image (microc's BUILD :hostfs, a rootfs_image; `make hostfs`), the tools (:tools) and an
# install (`make desk-install`) are built there, from microc's tree and its pinned dependencies. Here, what this checkout
# builds alone with an mcc install, and its tests:
#   microbuild                       build/mbox and build/bin: the image's shell and tools (mkhostfs.sh's mbox.static commands)
#   microbuild test :box :precommit  mbox's tests (tests/box.sh); the public-repo check
# MCC: an mcc install (default ~/.local/mcc/mcc: x86-64 Linux's C library beside it).
MCC = env("MCC", env("HOME") + "/.local/mcc/mcc")
SRC = glob(["**"], exclude = ["build/**", ".git/**"])
FP = {"FPFLAGS": env("FPFLAGS", "-ffast-math")}

gen(name = "mbox", srcs = glob(["box/**"]) + ["scripts/stage.sh"], tools = [MCC], outs = ["mbox"], out_dirs = ["bin"],
    cmd = "sh scripts/stage.sh " + MCC + " build", env = FP)
filegroup(name = "default", srcs = [":mbox"])

test(name = "box", cmd = ["sh", "scripts/stage.sh", MCC, "build", "test"], data = SRC + [":mbox"], tools = [MCC])
test(name = "precommit", cmd = ["sh", "scripts/precommit.sh", "--all"], data = SRC)
