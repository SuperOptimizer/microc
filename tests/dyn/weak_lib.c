extern int absent_fn(void) __attribute__((weak));
int present_fn(void) { return 99; }
int lib_absent_seen(void) { return absent_fn ? 1 : 0; }
