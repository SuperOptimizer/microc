// error: assignment to a const object
void f(int *const p, int *q) { *p = 1; p = q; }
