int hook(void) { return 2; }
__attribute__((weak)) int weak_fn(void) { return 20; }
__attribute__((visibility("hidden"))) int hid(void) { return 30; }
__attribute__((visibility("protected"))) int prot(void) { return 50; }
int pre_value(void) { return 7; }
int call_hook(void) { return hook(); }
int call_weak(void) { return weak_fn(); }
int call_hidden(void) { return hid(); }
int call_protected(void) { return prot(); }
int call_pre(void) { return pre_value(); }
