/* error: call of 'spin' is not a constant expression */
/* note: more than 67108864 steps (-fconstexpr-steps=N for more); in spin */
constexpr int spin(int x) { for (;;); return x; }
static_assert(spin(1));
