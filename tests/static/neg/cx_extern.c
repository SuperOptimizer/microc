/* error: the initializer of the constexpr object 'x' is not a constant expression */
extern int some;
constexpr int x = some;
