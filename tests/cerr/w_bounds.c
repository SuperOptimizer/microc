// warning: the index 4 is outside the array (of 4 elements) [-Warray-bounds]
int f(void) { int a[4] = {0}; return a[4]; }
