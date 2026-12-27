/*
 * Unpacker for OEPL zlib images (DATATYPE_IMG_ZLIB). Portable C without hardware
 * access.
 *
 * The AP's file is: uint32 unpacked size, then one zlib stream of
 * [header length = 6][u16 168][u16 384][bpp 1|2][black plane][red plane if bpp 2].
 */
#ifndef ZIMG_H
#define ZIMG_H

#include <stdbool.h>
#include <stdint.h>

#define ZIMG_WINDOW   4096u     /* the AP's deflate window (CMF 0x48) */
#define ZIMG_PLANE    8064u     /* 168 x 384 / 8 */
#define ZIMG_HDR      6u

#define ZIMG_OK       0
#define ZIMG_BAD     (-1)       /* corrupt, truncated or not for this panel: asking again gives the same file */
#define ZIMG_IO      (-2)       /* storing failed: worth another try */

typedef struct {
    /* the compressed file: either in RAM (mem) or read piecewise (mem == NULL) */
    const uint8_t *mem;
    void (*read)(void *ctx, uint32_t off, uint8_t *dst, uint32_t n);
    uint32_t len;
    /* the unpacked planes, in order, without the 6 byte header */
    bool (*write)(void *ctx, uint32_t off, const uint8_t *src, uint32_t n);
    void *ctx;
} zimg_io_t;

/* all working memory, about 5.5 KB: keep it off the stack */
typedef struct {
    uint8_t  win[ZIMG_WINDOW];
    uint8_t  in[128];
    uint8_t  lengths[288 + 30];
    uint16_t lencnt[16], lensym[288];
    uint16_t distcnt[16], distsym[30];
} zimg_work_t;

/* ZIMG_OK only if the whole stream decoded, the Adler-32 matched, the size and
 * header are right and every write succeeded. *planes is then 1 or 2. Output
 * reaches write() before the final checks: mark it valid only after ZIMG_OK. */
int zimg_unpack(zimg_work_t *w, const zimg_io_t *io, uint8_t *planes);

#endif
