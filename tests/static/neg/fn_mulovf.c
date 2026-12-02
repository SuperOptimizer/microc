/* error: call of 'cube' is not a constant expression */
/* note: signed overflow in '*'; in cube */
constexpr long cube(long x) { return x * x * x; }
enum { E = cube(3000000) > 0 };
