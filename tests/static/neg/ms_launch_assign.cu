/* changes something */
typedef struct { int a, b; } row;
constexpr row TAB[2] = {{1, 32}, {2, 64}};
__global__ void k(const row s [[mcc::static]], int *d) { d[0] = s.a; }
int which(void);
void run(int *d, int j, int *q) { k<<<2, 32>>>(TAB[*q = j], d); }
