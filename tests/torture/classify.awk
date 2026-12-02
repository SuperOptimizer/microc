# classify.awk: a first guess at the category of a failure from the test's name and its message, for the lines
# "UPDATE=1 tests/torture.sh" prints (name, category, statuses, reason; tab separated). Lines that have a category are
# left alone. The input file is named after its suite (some rules are a suite's). Categories: a mcc bug; b missing standard C; c missing GNU extension; d C library gap; e relies on
# undefined or implementation-defined behaviour, on another target or on GCC's own workings; f diagnostics only.
# What is left with "?" is for a person to look at.
BEGIN { FS = OFS = "\t" }
$2 != "?" { print; next }
function is(c, why) { cat = c; if (why != "") $4 = why }
{
    n = $1; m = $4; cat = "?"
    # ---- by the test's name
    if (n ~ /hardbool/) is("c", "attribute hardbool")
    else if (n ~ /pr25967|pr68037/) is("c", "attribute interrupt (x86 interrupt handlers)")
    else if (n ~ /inf-compare|fp-[a-z0-9]*-convert|builtin-iseqsig|builtin-issignaling|pr91323|pr93133|pr52451|pr68264/)
        is("e", "needs the floating-point environment (exception flags, rounding modes, errno of the math functions): mcc compiles with fast math")
    else if (n ~ /bitfld-[35]\.c|pr32244-1|pr34971|20110718-1/) is("e", "GCC does the arithmetic of a bit-field wider than int in the field's own width")
    else if (n ~ /2023063[0-9]-|sso-|scalar-storage/) is("c", "attribute scalar_storage_order")
    else if (n ~ /arm-fp16|aarch64|\/arm-|mips|powerpc/) is("e", "for another target")
    else if (n ~ /bitint|BitInt/) is("b", "_BitInt (C23)")
    else if (n ~ /(float|bfloat)[0-9]+x?-|floatn/) is("b", "_FloatN types, their constants and functions (C23 Annex H)")
    else if (n ~ /dfp|decfloat|c23-floatcx|c23-float-1[01]/) is("b", "decimal floating point")
    else if (n ~ /execute\/(20020412-1|20040423-1|20041218-2|20070919-1|pr82210|align-3)\.c/) is("c", "a variable length array as a member of a structure; alignment of a function by attribute")
    else if (n ~ /20031003-1/) is("e", "a float converted to an int that cannot hold it: undefined")
    else if (n ~ /eeprof/) is("c", "-finstrument-functions")
    else if (n ~ /cdivchk/) is("d", "complex division without the scaling of C Annex G")
    else if (n ~ /builtin-types-compatible-p/) is("a", "two enumerated types are compatible: an enumeration is its integer type in mcc")
    else if (n ~ /-chk-1\.c|chk\.c/ && $3 !~ /@O0/) is("e", "expects GCC to replace the checking call by a simpler one (puts, putchar, fputs) when optimising")
    else if (n ~ /execute\/builtins\/u?abs-1\.c/) is("c", "-fno-builtin-abs: mcc has no way to turn the built-in handling of one library function off")
    else if (n ~ /execute\/builtins\/strncmp\.c/) is("e", "expects GCC to fold strncmp of length 0 without optimising: the suite's own strncmp returns what it never set")
    else if (n ~ /execute\/builtins\// && $3 ~ /RFAIL/ && $3 !~ /@O0/) is("e", "expects GCC's inline expansion of the library function: the suite's own definition of it aborts when main calls it while optimising")
    else if (n ~ /execute\/(990208-1|bcp-1)\.c/) is("e", "expects what GCC's optimiser does with label addresses and __builtin_constant_p")
    else if (n ~ /c99-complit-1/) is("e", "compares the addresses of compound literals of a loop body across iterations: their lifetime has ended")
    else if (n ~ /c90-digraph-1|c90-hexfloat-2/) is("e", "C90 before the 1994 amendment: digraphs and p+ are no tokens there")
    else if (n ~ /c99-func-3/) is("e", "expects __func__ and a string literal of the same text at different addresses")
    else if (n ~ /pr94988/) is("e", "a store through a short * into the pointer itself: against the aliasing rules")
    else if (n ~ /tst\/(cq|limits)\.c/) is("e", "lcc's reference output is that of a 32-bit x86")
    else if (n ~ /builtins\/uabs-1/) is("e", "expects uabs not to be taken for a builtin")
    else if (n ~ /991014-1/) is("e", "an object larger than half the address space")
    else if (n ~ /UnitTests\/Integer\/|SignlessTypes\/(cast-bug|ccc)/ && m !~ /bitwidthof|bit_/) is("e", "attribute bitwidth of the old llvm-gcc (no compiler has it today)")
    else if (n ~ /ms_struct/) is("c", "attribute ms_struct (Microsoft record layout)")
    else if (n ~ /Polybench.*(lu|ludcmp)\.c|Shootout\/(heapsort|lists)|Misc\/(lowercase|salsa20)|Vector\/build2/ && $3 ~ /RTIMEOUT/)
        is("e", "runs longer than the runner's 10 s of CPU (as with gcc)")
    else if (n ~ /Polybench.*(doitgen|heat-3d)/) is("e", "the test's own source does not compile with the flags its build gives")
    else if (n ~ /sse\.(expandfft|stepfft)/) is("e", "floating-point results differ in the last digits (compared exactly)")
    else if (FILENAME ~ /chibicc/ && n ~ /^test\/(alignof|pointer|variable|initializer|control|typedef|line|constexpr|commonsym|pragma-once|macro|generic|literal|sizeof|atomic|function|tls)\.c/)
        is("e", "chibicc's own choices (the order of locals on the stack, lvalues of comma expressions, a typedef and a variable of one name in one block, __BASE_FILE__, 100f as a constant, its own prototypes of library functions): " $4)
    else if (FILENAME ~ /8cc/ && n ~ /float|line/) is("e", "8cc's own values (long double of 80 bits, #line inside a macro call)")
    else if (FILENAME ~ /tcc-tests2/ && n ~ /101_cleanup|03_struct/) is("c", "attribute cleanup")
    else if (FILENAME ~ /tcc-tests2/ && n ~ /18_include/) is("c", "__has_include_next")
    else if (FILENAME ~ /tcc-tests2/ && n ~ /117_builtins|46_grep|70_floating|95_bitfields|102_alignas|149_|150_|60_errors|96_nodata|125_atomic|124_atomic|112_backtrace|113_btdll|114_bound|115_bound|116_bound|126_bound|132_bound|120_alias|122_vla_reuse|127_asm_goto|99_fastcall|98_al_ax|85_asm|78_vla_label/)
        is("e", "tcc's own output, diagnostics or features (bounds checking, backtraces, its record layouts and messages)")
    else if (FILENAME ~ /tcc-pp/) is("e", "the exact spacing and line markers of tcc's preprocessor output")
    # ---- by the message
    else if ($3 ~ /CCRASH|CTIMEOUT/) is("a", "")
    else if (m ~ /expected ';' before '\{'/) is("c", "nested function")
    else if (m ~ /__builtin_shuffle/) is("c", "builtin __builtin_shuffle")
    else if (m ~ /__builtin_|__sync_|__atomic_/) { sub(/.*function '/, "", m); sub(/'.*/, "", m); is("c", "builtin " m) }
    else if (m ~ /_mm[0-9]*_|x86gprintrin|_mm_/) is("d", "an x86 intrinsic that the headers do not have: " $4)
    else if (m ~ /bitwidthof|bit_/) is("e", "builtins of the old llvm-gcc")
    else if (m ~ /invalid complex type/) is("c", "_Complex of an integer type")
    else if (m ~ /complex|__real|__imag|[0-9]i'|[0-9]j'/) is("c", "complex: " $4)
    else if (m ~ /asm goto/) is("c", "asm goto")
    else if (m ~ /asm|assembler/) is("c", "inline assembly: " $4)
    else if (m ~ /bit integers/) is("b", "_BitInt (C23)")
    else if (m ~ /link_error|link_failure|undefined symbol: (abort|undefined|bar|foo|unreachable|keep|remove|fail|should_not|not_|do_not)/)
        is("e", "expects a call to be optimised away: " $4)
    else if (m ~ /goto \*/) is("c", "computed goto: " $4)
    else if (m ~ /undefined symbol|duplicate symbol|cannot find include|conflicting types for '(printf|memcpy|vsprintf|sendto|strlen|abs|exit|malloc)/) is("d", "")
    else if (m ~ /implicit|K&R|old-style|type specifier missing/) is("e", "pre-C99 code under a C99+ -std, or a type mcc does not have: " $4)
    else if (n ~ /c2y-/) is("b", "C2y: " $4)
    else if (n ~ /c23-/) is("b", "C23: " $4)
    else if (n ~ /gcc\.dg\/c(90|99|11|17)-/ && $3 ~ /CFAIL/) is("b", "")
    else if (m ~ /static assertion failed|no association matches/) is("b", "type rules (qualifiers of array parameters and of return types, _Generic): " $4)
    else if (m ~ /invalid cast|incompatible types in assignment|incompatible initializer|incompatible operands|scalar value required|subscripted value/) is("c", "GNU vectors (conversions, comparisons, vector with scalar, subscripts): " $4)
    else if (m ~ /redefinition of/) is("c", "GNU89 extern inline with a later definition, or a nested redefinition: " $4)
    else if (m ~ /overflow builtin|only the current frame|alias of|#import|#ident|invalid integer constant|invalid floating constant/) is("c", "")
    else if ($3 ~ /CFAIL/) is("c", "")
    print $1, cat, $3, $4
}
