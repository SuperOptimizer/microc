void say(const char *what);
int b_value(void);
int c_value(void);
static int ready;
__attribute__((constructor)) static void a_ctor(void) { ready = b_value() + c_value(); say("ctor a"); }
__attribute__((destructor)) static void a_dtor(void) { say("dtor a"); }
int a_value(void) { return ready; }
