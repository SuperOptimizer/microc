/* fake.c - for mkkit.sh fake: the made-up card in the place of gsp_vfio.c, and a server that has it for other processes. */
#include "../tests/fakevfio.c"
int serve(const char *card, const char *fw, const volatile int *end, void (*say)(void *at, const char *line), char *why);
int fake_serve(const char *card, const char *fw, const volatile int *end, void (*say)(void *at, const char *line), char *why)
{
    fakevfio_share(0);
    return serve(card, fw, end, say, why);
}
/* small: memory of a file's that is mapped shared takes all of its size on micros */
static void small(struct fake *f, int n) { (void)n, fake_set(f, "vram", 2048); }
__attribute__((constructor)) static void first(void) { fakevfio_new = small; }
