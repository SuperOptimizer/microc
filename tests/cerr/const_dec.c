// error: decrement of a const object
void f(void) { const int a[3] = {1, 2, 3}; --a[1]; }
