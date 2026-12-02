// ok
/* unwrap's case: a 2-d array member of a const struct is const double [3][4] and decays to const double (*)[4]; also through an
   argument, a return and a const-qualified array typedef */
typedef struct { double m[3][4]; } raff;
typedef double row4[4];
static double f(const double (*m)[4]) { return m[0][0]; }
static const double (*h(const raff *a))[4] { return a->m; }
double g(const raff *a, const row4 *r) { const double (*m)[4] = a->m; const double (*q)[4] = r; return m[1][1] + f(a->m) + h(a)[0][1] + q[0][0]; }
