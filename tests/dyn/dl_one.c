extern int events;
int main_fn(void);
int one_state = 7;
__attribute__((visibility("hidden"))) int one_hidden(void) { return 1; }
__attribute__((constructor)) static void one_ctor(void) { events += 1; one_state += 1; }
__attribute__((destructor)) static void one_dtor(void) { events += 100; }
int one_value(void) { return one_state * 2 + one_hidden(); }
int one_calls_main(void) { return main_fn() + 1; }
int shadowed(void) { return 2; }
