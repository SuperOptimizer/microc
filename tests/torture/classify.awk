# classify.awk: a first guess at the category of a failure from its message, for the lines "UPDATE=1 tests/torture.sh" prints
# (name, category, statuses, reason; tab separated). Categories: a mcc bug; b missing standard C; c missing GNU extension;
# d C library gap; e relies on undefined or implementation-defined behaviour or on GCC's own workings; f diagnostics only.
BEGIN { FS = OFS = "\t" }
$2 != "?" { print; next }
{
    m = $4; c = "?"
    if ($3 ~ /CCRASH|CTIMEOUT|RTIMEOUT/) c = "a"
    else if (m ~ /expected ';' before '\{'/) { c = "c"; $4 = "nested function" }
    else if (m ~ /__builtin_|__sync_|__atomic_/) { c = "c"; sub(/.*function '/, "", m); sub(/'.*/, "", m); $4 = "builtin " m }
    else if (m ~ /complex|__real|__imag|N\.Ni/) { c = "c"; $4 = "complex: " $4 }
    else if (m ~ /asm/) c = "c"
    else if (m ~ /link_error|link_failure|undefined symbol: (abort|undefined|bar|foo|unreachable)/) { c = "e"; $4 = "expects a call to be optimised away: " $4 }
    else if (m ~ /undefined symbol|duplicate symbol|cannot find include/) c = "d"
    else if (m ~ /implicit|K&R|old-style/) { c = "e"; $4 = "pre-C99 code under a C99+ -std: " $4 }
    print $1, c, $3, $4
}
