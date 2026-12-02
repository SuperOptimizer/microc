/* constexpr objects in a .cu unit (SPEC.md 1): the same named constants in a host function and in a kernel.
   tests/static.sh looks at the IR: f is "ret 264", k stores 264 and 8, neither reads NET. */
typedef struct { short ci, co, rows, lev; bool relu; } cvd;
constexpr cvd NET[3] = {{32, 32, 32, 0, false}, {256, 64, 64, 1, true}, {64, 64, 64, 1, true}};
static_assert(NET[1].ci == 8 * NET[0].co, "the table");
int a[NET[1].co / 32];
int f(void) { return NET[1].ci / 32 + (512 >> NET[2].lev); }
__global__ void k(int *out)
{
    constexpr int LOC[2] = {NET[2].rows, 3};
    out[0] = NET[1].ci / 32 + (512 >> NET[2].lev);
    out[1] = sizeof a + LOC[1] - 3;
}
