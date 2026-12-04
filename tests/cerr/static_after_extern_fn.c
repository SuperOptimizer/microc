// error: static declaration of 'g' follows a non-static declaration
int g(void);
static int g(void) { return 0; }
