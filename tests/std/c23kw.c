bool b = true;
static_assert(1, "one");
alignas(16) int z;
int *p = nullptr;
thread_local int t;
int main(void) { return b == false || alignof(int) != 4 || p || t || z; }
