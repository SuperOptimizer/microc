# ufsm.sh: run inside the root file system after smoke.sh when rootfs/tests/hostfs.sh was given UFSM=dir (a clone of ufsm). The image has
# no CMake, so rootfs/tests/hostfs.sh builds ufsm's tests beforehand, on its own machine, with ufsm's `cmake --preset hostfs-verify`
# (cmake/hostfs.cmake: this image's mcc, C library and libraries from the unpacked rootfs, static); here they only run.
# /work/ufsm.tar is the clone's tests/ and src/ (what the tests read), /work/ufsm-bin.tar the static binaries (into /work/out).
mkdir -p /work/ufsm /work/out && tar -xf /work/ufsm.tar -C /work/ufsm && tar -xf /work/ufsm-bin.tar -C /work/out && cd /work/ufsm || exit 1
[ -n "$UFSM_TESTS" ] || UFSM_TESTS="test_fuse test_target_erode test_papyrus test_cover test_zcache test_crush test_votes test_wind test_phase_check"
for t in $UFSM_TESTS $UFSM_GPU_TESTS; do
    [ -x /work/out/$t ] || echo "FAIL ufsm-build ($t was not built)"
done
for t in $UFSM_TESTS; do
    if [ -x /work/out/$t ]; then
        if (TMPDIR=/tmp B=/work/out /work/out/$t > /work/$t.log 2>&1); then echo "ok ufsm-$t"; else
            echo "FAIL ufsm-$t (status $?)"; tail -3 /work/$t.log | cut -c1-300
        fi
    fi
done
echo "== ufsm done =="
