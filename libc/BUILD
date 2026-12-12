# microlibc, for microbuild (github.com/SuperOptimizer/microbuild). The library is built by an mcc, through the scripts
# (mklibc.sh, mklxlibc.sh, mkhostlibc.sh): microc runs them from its root on its vendored copy (libc/), so the
# objects are the same bytes as before the split. Here: the tests.
#   microbuild test :check-public :build_test      (MCC: the mcc to build with; default ~/.local/mcc/mcc)
DATA = glob(["**"], exclude = ["build/**"])

test(name = "check-public", cmd = ["sh", "tools/check-public.sh"], data = DATA)
MCC = env("MCC", env("HOME") + "/.local/mcc/mcc")
# (the mcc is a tool: its bytes are in the test's key, so a new mcc reruns it and the same one does not)
test(name = "build_test", cmd = ["sh", "tests/build.sh", MCC], data = DATA, tools = [MCC], env = {"TMPDIR": env("TMPDIR", "/tmp")})
