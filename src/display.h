#ifndef DISPLAY_H
#define DISPLAY_H

#include <stdint.h>
#include <stdbool.h>

/* landscape coordinates as seen by the user: 384 x 168 */
#define SCR_W 384
#define SCR_H 168

enum { C_WHITE = 0, C_BLACK = 1, C_RED = 2 };

typedef struct {
    int16_t x, y, w, h;     /* rectangle; w == 0 marks a text item */
    uint8_t color;
    uint8_t scale;          /* text: 1 = 8x16 */
    const char *text;
} scr_item_t;

bool display_items(const scr_item_t *items, uint8_t n);
bool display_image_from_flash(uint32_t addr, bool two_planes, uint8_t lut);
void display_forget(void);                  /* the remembered on-screen image is gone: next update is a full refresh */
void display_slot_erased(uint32_t addr, uint32_t len);   /* flash range erased: forget the image if it lived there */

/* screens */
void screen_boot(void);
void screen_no_ap(void);
void display_set_redo(uint8_t n);      /* inline redos after a hard failure: 1 (default) or 0 */

#endif
