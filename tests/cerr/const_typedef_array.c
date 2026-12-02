// error: assignment to a const object
typedef int A[3];
void f(void) { const A a = {1, 2, 3}; a[0] = 4; }
