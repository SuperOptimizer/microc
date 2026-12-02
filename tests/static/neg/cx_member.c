/* error: the value of the initializer of the constexpr object 's' does not fit its type */
struct s { int a; short b[2]; };
constexpr struct s s = {1, {2, 70000}};
