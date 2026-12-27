/*
 * Small strict inflater for OEPL zlib images, altered from puff.c in zlib (not the original software):
 * it streams its input, keeps only a 4 KB window and hands the output on in window-sized pieces.
 * Every index is bounds checked: any input, however damaged, ends in an error code.
 *
 * Notice of puff.c:
 *
 * Copyright (C) 2002-2013 Mark Adler, all rights reserved
 * version 2.3, 21 Jan 2013
 *
 * This software is provided 'as-is', without any express or implied
 * warranty.  In no event will the author be held liable for any damages
 * arising from the use of this software.
 *
 * Permission is granted to anyone to use this software for any purpose,
 * including commercial applications, and to alter it and redistribute it
 * freely, subject to the following restrictions:
 *
 * 1. The origin of this software must not be misrepresented; you must not
 *    claim that you wrote the original software. If you use this software
 *    in a product, an acknowledgment in the product documentation would be
 *    appreciated but is not required.
 * 2. Altered source versions must be plainly marked as such, and must not be
 *    misrepresented as being the original software.
 * 3. This notice may not be removed or altered from any source distribution.
 *
 * Mark Adler    madler@alumni.caltech.edu
 */
#include <string.h>
#include "zimg.h"

#define MAXBITS   15
#define MAXLCODES 286
#define MAXDCODES 30

typedef struct {
    zimg_work_t *w;
    const zimg_io_t *io;
    const uint8_t *p;           /* current input chunk */
    uint32_t avail;             /* bytes left in it */
    uint32_t taken;             /* bytes of the file handed out so far */
    uint32_t bitbuf;
    int bitcnt;
    uint32_t pos;               /* bytes produced */
    uint32_t size;              /* bytes expected */
    uint32_t dmax;              /* window declared by the stream */
    uint32_t adler_a, adler_b;
    int err;                    /* sticky ZIMG_BAD / ZIMG_IO */
} st_t;

typedef struct { uint16_t *cnt, *sym; } huff_t;

static uint8_t next_byte(st_t *s)
{
    if (!s->avail) {
        uint32_t n = s->io->len - s->taken;
        if (!n) { if (!s->err) s->err = ZIMG_BAD; return 0; }   /* truncated */
        if (s->io->mem) {
            s->p = s->io->mem + s->taken;
        } else {
            if (n > sizeof(s->w->in)) n = sizeof(s->w->in);
            s->io->read(s->io->ctx, s->taken, s->w->in, n);
            s->p = s->w->in;
        }
        s->avail = n;
        s->taken += n;
    }
    s->avail--;
    return *s->p++;
}

static uint32_t bits(st_t *s, int need)
{
    uint32_t v = s->bitbuf;
    while (s->bitcnt < need) {
        v |= (uint32_t)next_byte(s) << s->bitcnt;
        s->bitcnt += 8;
    }
    s->bitbuf = v >> need;
    s->bitcnt -= need;
    return v & ((1u << need) - 1u);
}

/* check the Adler-32 sum and hand a piece of the window on, without the header */
static void flush(st_t *s, uint32_t n)
{
    uint32_t a = s->adler_a, b = s->adler_b;
    for (uint32_t i = 0; i < n; i++) {
        a += s->w->win[i];
        b += a;                                   /* n <= 4096 cannot overflow before the modulo */
    }
    s->adler_a = a % 65521u;
    s->adler_b = b % 65521u;

    uint32_t start = s->pos - n;
    const uint8_t *p = s->w->win;
    if (start == 0) {
        /* [6][168][384][bpp], as the AP writes it for this tag type (rotatebuffer 3); the size was
         * already checked against the planes */
        static const uint8_t hdr[5] = { ZIMG_HDR, 168, 0, 384 & 0xFF, 384 >> 8 };
        uint8_t bpp = (uint8_t)((s->size - ZIMG_HDR) / ZIMG_PLANE);
        if (n < ZIMG_HDR || memcmp(p, hdr, sizeof(hdr)) || p[5] != bpp) { s->err = ZIMG_BAD; return; }
        p += ZIMG_HDR; n -= ZIMG_HDR; start = ZIMG_HDR;
    }
    if (n && !s->io->write(s->io->ctx, start - ZIMG_HDR, p, n)) s->err = ZIMG_IO;
}

static void emit(st_t *s, uint8_t c)
{
    if (s->pos >= s->size) { s->err = ZIMG_BAD; return; }
    s->w->win[s->pos++ & (ZIMG_WINDOW - 1u)] = c;
    if (!(s->pos & (ZIMG_WINDOW - 1u))) flush(s, ZIMG_WINDOW);
}

static int decode(st_t *s, const huff_t *h)
{
    int code = 0, first = 0, index = 0;
    for (int len = 1; len <= MAXBITS; len++) {
        code |= (int)bits(s, 1);
        int count = h->cnt[len];
        if (code - count < first) return h->sym[index + (code - first)];
        index += count;
        first = (first + count) << 1;
        code <<= 1;
    }
    s->err = ZIMG_BAD;
    return -1;
}

/* returns the number of unused codes: 0 complete, > 0 incomplete, < 0 over-subscribed */
static int construct(huff_t *h, const uint8_t *length, int n)
{
    uint16_t offs[MAXBITS + 1];
    memset(h->cnt, 0, (MAXBITS + 1) * sizeof(h->cnt[0]));
    for (int i = 0; i < n; i++) h->cnt[length[i]]++;      /* length[] values are <= 15 */
    if (h->cnt[0] == n) return 0;
    int left = 1;
    for (int len = 1; len <= MAXBITS; len++) {
        left = (left << 1) - h->cnt[len];
        if (left < 0) return left;
    }
    offs[1] = 0;
    for (int len = 1; len < MAXBITS; len++) offs[len + 1] = (uint16_t)(offs[len] + h->cnt[len]);
    for (int i = 0; i < n; i++)
        if (length[i]) h->sym[offs[length[i]]++] = (uint16_t)i;
    return left;
}

static void codes(st_t *s, const huff_t *lencode, const huff_t *distcode)
{
    static const uint16_t lens[29] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
        35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258 };
    static const uint8_t lext[29] = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
        3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0 };
    static const uint16_t dists[30] = { 1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
        257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577 };
    static const uint8_t dext[30] = { 0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
        7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13 };

    while (!s->err) {
        int sym = decode(s, lencode);
        if (s->err || sym == 256) return;
        if (sym < 256) { emit(s, (uint8_t)sym); continue; }
        sym -= 257;
        if (sym >= 29) { s->err = ZIMG_BAD; return; }
        uint32_t len = lens[sym] + bits(s, lext[sym]);
        sym = decode(s, distcode);
        if (s->err) return;
        if (sym >= 30) { s->err = ZIMG_BAD; return; }
        uint32_t dist = dists[sym] + bits(s, dext[sym]);
        if (dist > s->pos || dist > s->dmax) { s->err = ZIMG_BAD; return; }
        while (len-- && !s->err) emit(s, s->w->win[(s->pos - dist) & (ZIMG_WINDOW - 1u)]);
    }
}

static void stored(st_t *s)
{
    s->bitbuf = 0;
    s->bitcnt = 0;
    uint32_t len = next_byte(s);
    len |= (uint32_t)next_byte(s) << 8;
    uint32_t nlen = next_byte(s);
    nlen |= (uint32_t)next_byte(s) << 8;
    if ((len ^ 0xFFFFu) != nlen) { s->err = ZIMG_BAD; return; }
    while (len-- && !s->err) emit(s, next_byte(s));
}

static void fixed_block(st_t *s)
{
    zimg_work_t *w = s->w;
    huff_t lencode = { w->lencnt, w->lensym }, distcode = { w->distcnt, w->distsym };
    for (int i = 0; i < 288; i++) w->lengths[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
    construct(&lencode, w->lengths, 288);
    memset(w->lengths, 5, MAXDCODES);
    construct(&distcode, w->lengths, MAXDCODES);
    codes(s, &lencode, &distcode);
}

static void dynamic_block(st_t *s)
{
    static const uint8_t order[19] = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15 };
    zimg_work_t *w = s->w;
    huff_t lencode = { w->lencnt, w->lensym }, distcode = { w->distcnt, w->distsym };

    int nlen = (int)bits(s, 5) + 257;
    int ndist = (int)bits(s, 5) + 1;
    int ncode = (int)bits(s, 4) + 4;
    if (nlen > MAXLCODES || ndist > MAXDCODES) { s->err = ZIMG_BAD; return; }

    for (int i = 0; i < 19; i++) w->lengths[order[i]] = i < ncode ? (uint8_t)bits(s, 3) : 0;
    if (construct(&lencode, w->lengths, 19) != 0) { s->err = ZIMG_BAD; return; }

    int index = 0;
    while (index < nlen + ndist && !s->err) {
        int sym = decode(s, &lencode);
        if (s->err) return;
        if (sym < 16) { w->lengths[index++] = (uint8_t)sym; continue; }
        uint8_t len = 0;
        int rep;
        if (sym == 16) {
            if (!index) { s->err = ZIMG_BAD; return; }
            len = w->lengths[index - 1];
            rep = 3 + (int)bits(s, 2);
        } else if (sym == 17) {
            rep = 3 + (int)bits(s, 3);
        } else {
            rep = 11 + (int)bits(s, 7);
        }
        if (index + rep > nlen + ndist) { s->err = ZIMG_BAD; return; }
        while (rep--) w->lengths[index++] = len;
    }
    if (s->err) return;
    if (!w->lengths[256]) { s->err = ZIMG_BAD; return; }      /* no end-of-block code */

    int left = construct(&lencode, w->lengths, nlen);
    if (left && (left < 0 || nlen != w->lencnt[0] + w->lencnt[1])) { s->err = ZIMG_BAD; return; }
    left = construct(&distcode, w->lengths + nlen, ndist);
    if (left && (left < 0 || ndist != w->distcnt[0] + w->distcnt[1])) { s->err = ZIMG_BAD; return; }
    /* an incomplete code leaves unused entries in sym[], which decode() never reaches */
    codes(s, &lencode, &distcode);
}

int zimg_unpack(zimg_work_t *w, const zimg_io_t *io, uint8_t *planes)
{
    st_t s;
    memset(&s, 0, sizeof(s));
    s.w = w;
    s.io = io;
    s.adler_a = 1;

    for (int i = 0; i < 4; i++) s.size |= (uint32_t)next_byte(&s) << (8 * i);
    if (s.err || (s.size != ZIMG_HDR + ZIMG_PLANE && s.size != ZIMG_HDR + 2 * ZIMG_PLANE)) return ZIMG_BAD;

    uint32_t cmf = next_byte(&s), flg = next_byte(&s);
    if ((cmf & 0x0F) != 8 || (cmf >> 4) > 4 || ((cmf << 8) | flg) % 31 || (flg & 0x20)) return ZIMG_BAD;
    s.dmax = 256u << (cmf >> 4);

    uint32_t last = 0;
    while (!last && !s.err) {
        last = bits(&s, 1);
        uint32_t type = bits(&s, 2);
        if (s.err) break;
        if (type == 0) stored(&s);
        else if (type == 1) fixed_block(&s);
        else if (type == 2) dynamic_block(&s);
        else s.err = ZIMG_BAD;
    }
    if (s.err) return s.err;
    if (s.pos != s.size) return ZIMG_BAD;

    if (s.pos & (ZIMG_WINDOW - 1u)) flush(&s, s.pos & (ZIMG_WINDOW - 1u));
    if (s.err) return s.err;

    uint32_t want = 0;
    for (int i = 0; i < 4; i++) want = (want << 8) | next_byte(&s);
    if (s.err || want != ((s.adler_b << 16) | s.adler_a)) return ZIMG_BAD;
    if (s.avail || s.taken != io->len) return ZIMG_BAD;       /* trailing bytes */

    *planes = (uint8_t)((s.size - ZIMG_HDR) / ZIMG_PLANE);
    return ZIMG_OK;
}
