/* error: call of 'whole' is not a constant expression */
/* note: a conversion of a floating value that the integer type cannot hold; in whole */
constexpr int whole(double x) { return (int)x; }
static_assert(whole(1e10));
