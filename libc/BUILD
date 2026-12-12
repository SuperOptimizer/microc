# microlibc, for microbuild (github.com/SuperOptimizer/microbuild). The library is built by an mcc, through the scripts
# (mklibc.sh, mklxlibc.sh, mkhostlibc.sh): microc runs them from its root on its vendored copy (libc/), so the
# objects are the same bytes as before the split. Here: the tests.
#   microbuild test :check-public :build_test      (MCC: the mcc to build with; default mcc on PATH)
DATA = glob(["**"], exclude = ["build/**"])

test(name = "check-public", cmd = ["sh", "tools/check-public.sh"], data = DATA)
test(name = "build_test", cmd = ["sh", "tests/build.sh", env("MCC", "")], data = DATA, env = {"TMPDIR": env("TMPDIR", "/tmp")})
