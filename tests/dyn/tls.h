extern __thread int lib_tls;
int lib_get_tls(void);
int *lib_tls_addr(void);
void lib_bump_static(void);
int lib_get_static(void);
