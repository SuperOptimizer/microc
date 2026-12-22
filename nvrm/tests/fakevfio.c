/* tests/fakevfio.c - see fakevfio.h. */
#include "fakevfio.h"
#include "vadd_cubin.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int fakevfio_count = 1, fakevfio_bad, fakevfio_forgot, fakevfio_left;
struct fake *fakevfio_card[4];
void (*fakevfio_new)(struct fake *f, int n);

int gsp_vfio_count(void) { return fakevfio_count; }
int gsp_vfio_open(struct gsp_bus *b, const char *addr, char *why)
{
    int n = addr[0] == '#' ? atoi(addr + 1) : -1;
    memset(b, 0, sizeof *b);
    if (n < 0 || n >= fakevfio_count) return snprintf(why, 256, "there is no card %s", addr), -1;
    if (fakevfio_card[n]) return snprintf(why, 256, "card %s: somebody has it", addr), -1;
    struct fake *f = fakevfio_card[n] = fake_new();
    /* (where the sections .text.vadd and .text.empty are) */
    fake_code(f, (const char *)vadd_cubin + 0x500, 384, FAKE_VADD), fake_code(f, (const char *)vadd_cubin + 0x680, 128, FAKE_EMPTY);
    fake_set(f, "vram", 16384), fake_set(f, "dev", (unsigned)n);
    if (fakevfio_new) fakevfio_new(f, n);
    return fake_bus(f, b), 0;
}
void gsp_vfio_close(struct gsp_bus *b)
{
    for (int i = 0; i < 4; i++) if (fakevfio_card[i] && b->at == fakevfio_card[i]) {
        if (fake_get(b->at, "up") || fake_get(b->at, "master")) printf("FAIL a card is given back that still runs\n"), fakevfio_bad++;
        fakevfio_left = fake_get(b->at, "pages");
        fakevfio_bad += fake_get(b->at, "bad"), fake_del(b->at), fakevfio_card[i] = 0;
    }
    b->at = 0;
}
void gsp_vfio_forget(struct gsp_bus *b) { b->at = 0, fakevfio_forgot++; }
