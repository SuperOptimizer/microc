/* Each attribute has its own effect and no other's: may_alias is not hidden, hidden is not may_alias (they were one bit). */
typedef int __attribute__((may_alias)) ai;
ai g_alias = 1;
int use_alias(ai *a, float *b) { *a = 1; *b = 2; return *a; }
__attribute__((visibility("hidden"))) int hid(int *a, float *b) { *a = 1; *b = 2; return *a; }
__attribute__((visibility("hidden"))) int g_hid = 2;
int plain(int *a, float *b) { *a = 1; *b = 2; return *a; }
