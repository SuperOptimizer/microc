/* A later initializer for a whole array or record, a list in braces or a string, replaces everything an earlier
   one put there: what it does not name is zero again. "{ { "foo", 1 }, [0].I = { "a" } }" kept "aoo" (gcc.dg
   c99-init-1.c). A designator into the object, "[0].I[0] = 'b'", changes that element alone. */
#include <stdio.h>
struct A { int B; short C[2]; };
struct H { char I[6]; int J; const char *p; struct A a; };
static const char *nm = "x";
struct H n[] = {{{"foo"}, 1, "p", {1, {2, 3}}}, [0].I = {"a"}, [0].J = 2, [0].a = {.C[1] = 9}};
struct H m[] = {{{"foo"}, 1, "q", {1, {2, 3}}}, [0] = {.I[0] = 'b'}};
struct H k[] = {{{"foo"}, 1, "r", {1, {2, 3}}}, [0].I[0] = 'b', [0].a.C[0] = 7};
union U { int e; struct A g; } u[] = {[1] = {.g = {1, {2, 3}}}, [0].g = {4, {5, 6}}, [0] = {.g.C = {8}}};
static void show(const char *t, const struct H *h)
{
    int i;
    printf("%s:", t);
    for (i = 0; i < 6; i++)
        printf(" %d", h->I[i]);
    printf(" | %d %s | %d %d %d\n", h->J, h->p ? h->p : "(null)", h->a.B, h->a.C[0], h->a.C[1]);
}
int main(int argc, char **argv)
{
    struct H ln[] = {{{"foo"}, argc, "p", {argc, {2, 3}}}, [0].I = {"a"}, [0].J = 2, [0].a = {.C[1] = 9}};
    struct H lm[] = {{{"foo"}, 1, "q", {1, {2, 3}}}, [0] = {.I[0] = 'b'}};
    struct H lk[] = {{"foo", 1, "r", {1, {2, 3}}}, [0].I = "zz"};
    (void)argv; (void)nm;
    show("n", n); show("m", m); show("k", k); show("ln", ln); show("lm", lm); show("lk", lk);
    printf("%d %d %d %d | %d %d %d\n", u[1].g.B, u[1].g.C[0], u[1].g.C[1], (int)(sizeof u / sizeof *u), u[0].g.B, u[0].g.C[0], u[0].g.C[1]);
    return 0;
}
