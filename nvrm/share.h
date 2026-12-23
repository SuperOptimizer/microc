/* share.h - what a card's server (serve.c) and the processes that have the card through it (own.c) say to each other,
   over a socket of the file system: a struct ask, an answer to each. What the client needs all the time it has itself, as
   files that come with the first answer: the card's memory (BAR1), the doorbell, and a page where errors are told. */
#ifndef SHARE_H
#define SHARE_H
#include "own.h"
#define SHARE_VERSION 1u
enum {
    ASK_HELLO = 1, /* a: SHARE_VERSION. a, b: where in their files BAR1 and the doorbell's page are; a struct own_card; the files */
    ASK_ALLOC,     /* a: kind, b: size, c: address. a: which, b: size, c: from where on in BAR1; for GSP_HOST its file */
    ASK_ROOM,      /* a: size, b: where the client has it. a: where the card is to see it (gsp_vfio_map); 0: the client says that */
    ASK_ROOM_BACK, /* a: that, b: size. It is not mapped any more */
    ASK_LEND,      /* a: size, b: address, c: ASK_ROOM's; or 0, and the pieces: struct gsp_seg. a: which */
    ASK_FREE,      /* a: which */
    ASK_RING,      /* a: what. a, b: ring and put in BAR1, c: token, d: id | engine << 32 */
    ASK_RUN,
    ASK_LEFT,      /* a: all, b: left */
    ASK_PSTATE,    /* a */
    ASK_HOLDERS,   /* struct own_holder, one for each client */
    ASK_BYE        /* nothing of the client's is used any more */
};
struct ask { gsp_u32 op, n; gsp_u64 a, b, c; };          /* and n bytes */
struct answer { gsp_u32 bad, n; gsp_u64 a, b, c, d; };   /* and n bytes; bad: they say why */
struct share_page { volatile gsp_u32 stopped; struct gsp_rc rc; char why[256]; }; /* stopped: 1: a channel, 2: the card */
enum { FILE_PAGE, FILE_VRAM, FILE_DOOR, FILE_BOX, FILES }; /* the last one: with an I/O MMU only */

/* The socket for the card at that address: 0; or -1: there is to be none (NVRM_SERVE=0) */
int share_path(const char *card, char *path, size_t size);
/* 0, or -1. fd: files that go along; or room for them, all set (-1: none) */
int share_send(int s, const void *head, size_t n, const void *more, size_t nmore, const int *fd, int nfd);
int share_recv(int s, void *p, size_t n, int *fd, int nfd);
/* why an error stopped a channel, in 256 bytes */
void share_why(const struct gsp_rc *c, char *why);

/* serve.c: has the card (an address or "#n", as gsp_vfio_open) for all who ask, until *end. 0, or -1 and why */
int serve(const char *card, const char *fw, const volatile int *end, void (*say)(void *at, const char *line), char *why);
#endif
