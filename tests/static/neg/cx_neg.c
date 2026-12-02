/* error: the value of the initializer of the constexpr object 'u' does not fit its type */
constexpr int x = -1;
constexpr unsigned u = x;
