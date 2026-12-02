/* error: the initializer of the constexpr pointer 'p' is not null */
int g;
constexpr int *p = &g;
