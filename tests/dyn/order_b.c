void say(const char *what);
int c_value(void);
static int ready;
__attribute__((constructor)) static void b_ctor(void) { ready = 10 + c_value(); say("ctor b"); }
__attribute__((destructor)) static void b_dtor(void) { say("dtor b"); }
int b_value(void) { return ready; }
