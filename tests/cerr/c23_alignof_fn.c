// error: _Alignof applied to a function type
int f(void) { return _Alignof(int(void)); }
