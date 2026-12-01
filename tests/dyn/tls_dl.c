__thread int dl_tls = 4000;
static __thread __attribute__((aligned(32))) int dl_other[8] = {1, 2, 3};
int dl_bump(int by) { dl_tls += by; dl_other[7] += by; return dl_tls + dl_other[7] + dl_other[2] + (int)((unsigned long)dl_other % 32); }
int *dl_addr(void) { static __thread int last; last = dl_tls + dl_other[7] + dl_other[2]; return &last; }
int *dl_tls_addr(void) { return &dl_tls; }
