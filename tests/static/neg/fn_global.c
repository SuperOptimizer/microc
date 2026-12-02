/* error: call of 'layout' is not a constant expression */
/* note: a read of 'g_nsm', which is no constexpr object; in layout */
int g_nsm = 3;
constexpr int layout(int n) { return n * g_nsm; }
static_assert(layout(2) == 6);
