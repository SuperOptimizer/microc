/* error: call of 'at' is not a constant expression */
/* note: a read outside an object (at byte 16 of it); in at */
constexpr int T[4] = {1, 2, 3, 4};
constexpr int at(int i) { return T[i]; }
int a[at(4)];
