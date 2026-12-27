/*
 * Drawing: OEPL images streamed from the SPI flash, and simple text
 * screens rendered row by row straight into the controller RAM (no
 * framebuffer: 2 x 8 KB would not fit next to the radio buffers).
 */
#include <string.h>
#include "display.h"
#include "hal.h"
#include "proto.h"
#include "font8x16.h"
#include "halo.h"

/* OEPL plane polarity: black plane 1 = black (controller BW RAM: 0 = black),
 * red plane 1 = red (controller red RAM: 1 = red) */
#ifndef IMG_INVERT_BW
#define IMG_INVERT_BW  1
#endif
#ifndef IMG_INVERT_RED
#define IMG_INVERT_RED 0
#endif

#define ROW_BYTES (EPD_SOURCES / 8)     /* 21 */

#ifndef IMG_ROTATE_180
#define IMG_ROTATE_180 1
#endif

static uint8_t rev8(uint8_t b)
{
    b = (uint8_t)((b & 0xF0) >> 4 | (b & 0x0F) << 4);
    b = (uint8_t)((b & 0xCC) >> 2 | (b & 0x33) << 2);
    return (uint8_t)((b & 0xAA) >> 1 | (b & 0x55) << 1);
}

static bool draw_image_once(uint32_t addr, bool two)
{
    uint8_t buf[ROW_BYTES * 8];
    if (!epd_begin()) return false;
    for (int plane = 0; plane < 2; plane++) {
        epd_plane_start(plane ? 0x26 : 0x24);
        if (plane && !two) {
            epd_plane_fill(0x00, EPD_PLANE_BYTES);
            break;
        }
        uint32_t a = addr + (plane ? EPD_PLANE_BYTES : 0);
#if IMG_ROTATE_180
        /* the AP renders 5B (rotatebuffer 3) upside down for this panel's
         * mounting: stream the rows last-to-first, each mirrored */
        for (int32_t end = EPD_PLANE_BYTES; end > 0; end -= sizeof(buf)) {
            uint32_t n = end >= (int32_t)sizeof(buf) ? sizeof(buf) : (uint32_t)end;
            flash_read(a + end - n, buf, n);
            for (int32_t r = (int32_t)(n / ROW_BYTES) - 1; r >= 0; r--) {
                uint8_t row[ROW_BYTES];
                for (int i = 0; i < ROW_BYTES; i++) row[i] = rev8(buf[r * ROW_BYTES + ROW_BYTES - 1 - i]);
                epd_plane_data(row, ROW_BYTES, plane ? IMG_INVERT_RED : IMG_INVERT_BW);
            }
        }
#else
        for (uint32_t off = 0; off < EPD_PLANE_BYTES; off += sizeof(buf)) {
            uint32_t n = EPD_PLANE_BYTES - off;
            if (n > sizeof(buf)) n = sizeof(buf);
            flash_read(a + off, buf, n);
            epd_plane_data(buf, n, plane ? IMG_INVERT_RED : IMG_INVERT_BW);
        }
#endif
    }
    flash_sleep();
    return epd_refresh_and_sleep();
}

/* Weak cell: the panel supply collapses under the refresh load and BUSY never
 * releases (timeout). One redo after a long rest in standby so the cell can
 * recover (a few seconds are not enough). Only on failure, so a healthy tag
 * pays nothing. */
static const uint32_t s_rest_ms[] = { 60000u };           /* at most ONE inline redo, only after a hard failure */
static uint8_t s_redo_budget = 1;                          /* 0 = the deferred retry: draw once, no inline redo */
void display_set_redo(uint8_t n) { s_redo_budget = n; }

static void rest_ms(uint32_t ms)
{
    while (ms) {
        uint32_t n = ms > 10000u ? 10000u : ms;
        wdt_kick();
        hal_sleep_ms(n);
        ms -= n;
    }
    wdt_kick();
}

/* ------------------------------------------------------------ fast updates
 * After an image was drawn the tag remembers which stored image is on screen. The next image is compared
 * with it row by row: only the changed gate lines (a strip) are rewritten and refreshed, with the own
 * black/white table (see hal.c). Only pixels that change are driven, plus the white ones right next to them
 * (halo.h, against outlines of vanished content); all others (red included) are held at VSS.
 * The AP sends a refresh mode with every picture (the tag's "LUT" setting there):
 *   1 (setting "auto")               Clear: partial, black/white pulse three times
 *   0 ("Always full refresh", also the AP's first picture after 3 am)   the panel's full waveform
 *   2 ("Fast (no reds)")             partial, two pulses; a red change never costs a full refresh: new red
 *                                    shows black, removed red is driven to black/white (may stay pinkish)
 *   3 ("Fastest (ghosting!)")        partial, one pulse
 * In modes 1 and 3 added red needs the third waveform (black/white/red table on every pixel of the strip).
 * The full waveform also runs for the first image after a boot, below FAST_MIN_TEMP_C, when a red pixel
 * would have to be cleared (modes 1 and 3), and after a text screen or a failure. There is no count of its
 * own: as on other OEPL tags the AP decides when a full refresh is due (mode 0, sent once a night), and that
 * is what removes any ghosting that builds up. */
#define FAST_MIN_TEMP_C   10

static bool s_prev_valid, s_prev_two;
static uint32_t s_prev_addr;

void display_forget(void) { s_prev_valid = false; }

void display_slot_erased(uint32_t addr, uint32_t len)
{
    if (s_prev_valid && s_prev_addr >= addr && s_prev_addr < addr + len) s_prev_valid = false;
}

/* source rows are ROW_BYTES wide, plane 1 (red) follows plane 0 */
static void read_rows(uint32_t addr, bool two, int row, int n, uint8_t *bw, uint8_t *red)
{
    flash_read(addr + (uint32_t)row * ROW_BYTES, bw, (uint32_t)n * ROW_BYTES);
    if (two) flash_read(addr + EPD_PLANE_BYTES + (uint32_t)row * ROW_BYTES, red, (uint32_t)n * ROW_BYTES);
    else memset(red, 0, (uint32_t)n * ROW_BYTES);
}

/* What a partial update has to do, one step per kind of colour change. Each step drives only its own pixels:
 *   CLEAR   red -> white   (clearing table; no full refresh needed), and black -> white for pixels that turn
 *           red next. Red -> black also goes to white here and to black in BW
 *   BW      white <-> black              (plus the halo)
 *   RED     white -> red, black -> red
 *   NOREDS  mode "Fast (no reds)": all of it in one black/white step, new red shows black */
enum { STEP_CLEAR, STEP_BW, STEP_RED, STEP_NOREDS };

/* first/last differing source row and which kinds of change there are; false when the images are identical */
static bool diff_rows(uint32_t oa, bool otwo, uint32_t na, bool ntwo, int *first, int *last,
                      bool *red_lost, bool *red_added, bool *bw, bool *black_to_red)
{
    uint8_t ob[2 * ROW_BYTES], orr[2 * ROW_BYTES], nb[2 * ROW_BYTES], nr[2 * ROW_BYTES];
    int f = -1, l = -1;
    *red_lost = *red_added = *bw = *black_to_red = false;
    for (int r = 0; r < EPD_GATES; r += 2) {
        read_rows(oa, otwo, r, 2, ob, orr);
        read_rows(na, ntwo, r, 2, nb, nr);
        for (int i = 0; i < 2 * ROW_BYTES; i++) {
            uint8_t lost = (uint8_t)(orr[i] & ~nr[i]), added = (uint8_t)(nr[i] & ~orr[i]);
            uint8_t flip = (uint8_t)((nb[i] ^ ob[i]) & ~orr[i] & ~nr[i]);
            if (!(lost | added | flip)) continue;
            if (lost) *red_lost = true;
            if (added) *red_added = true;
            if (flip | (lost & nb[i])) *bw = true;
            if (added & ob[i]) *black_to_red = true;
            int row = r + i / ROW_BYTES;
            if (f < 0) f = row;
            l = row;
        }
        if ((r & 63) == 0) wdt_kick();
    }
    if (f < 0) return false;
    *first = f; *last = l;
    return true;
}

/* one source row for a step (nothing outside the picture): tb = target black plane of the driven pixels, ob =
 * old black, red = red before or after, ch = the pixels this step drives */
static void driven_row(uint32_t addr, bool two, uint32_t old, bool otwo, int step, int s,
                       uint8_t *tb, uint8_t *ob, uint8_t *red, uint8_t *ch)
{
    if (s < 0 || s >= EPD_GATES) { memset(ch, 0, ROW_BYTES); return; }
    uint32_t off = (uint32_t)s * ROW_BYTES;
    uint8_t nr[ROW_BYTES], orr[ROW_BYTES];
    flash_read(addr + off, tb, ROW_BYTES);
    flash_read(old + off, ob, ROW_BYTES);
    if (two) flash_read(addr + EPD_PLANE_BYTES + off, nr, ROW_BYTES);
    else memset(nr, 0, ROW_BYTES);
    if (otwo) flash_read(old + EPD_PLANE_BYTES + off, orr, ROW_BYTES);
    else memset(orr, 0, ROW_BYTES);
    for (int i = 0; i < ROW_BYTES; i++) {
        uint8_t lost = (uint8_t)(orr[i] & ~nr[i]), added = (uint8_t)(nr[i] & ~orr[i]);
        uint8_t flip = (uint8_t)((tb[i] ^ ob[i]) & ~orr[i] & ~nr[i]);
        red[i] = (uint8_t)(nr[i] | orr[i]);
        switch (step) {
        case STEP_CLEAR:  ch[i] = (uint8_t)(lost | (added & ob[i]));      /* black -> red goes through white: */
                          tb[i] &= (uint8_t)~ch[i]; break;             /* red straight over black stays dark. All
                          * end white here (drive balance); the BW step makes black what has to be black */
        case STEP_BW:     ch[i] = (uint8_t)(flip | (lost & tb[i])); break;
        case STEP_RED:    ch[i] = added; break;
        default:          ch[i] = (uint8_t)(flip | lost | added);
                          tb[i] = (uint8_t)((tb[i] & ~nr[i]) | added); break;
        }
    }
}

/* write only RAM rows [r0, r0+n) (source row = 383 - RAM row) for one step, then refresh. Only the step's pixels
 * are driven, and with halo the unchanged white ones right next to them (halo.h); all others are held */
static bool draw_step(uint32_t addr, bool two, int r0, int n, uint32_t old, bool otwo, int step)
{
    g_band_start = (uint16_t)r0;
    g_band_n = (uint16_t)n;
    bool ok = false;
    if (epd_begin()) {
        for (int plane = 0; plane < 2; plane++) {
            epd_plane_start(plane ? 0x26 : 0x24);
            /* three neighbouring rows for the halo, used in rotation: previous, this and next RAM row */
            static uint8_t tb[3][ROW_BYTES], ob[3][ROW_BYTES], red[3][ROW_BYTES], ch[3][ROW_BYTES];   /* static: stack */
            int cur = 1;
            for (int k = 0; k < 2; k++)             /* previous and this row */
                driven_row(addr, two, old, otwo, step, EPD_GATES - 1 - (r0 - 1 + k), tb[k], ob[k], red[k], ch[k]);
            for (int rr = r0; rr < r0 + n; rr++) {
                uint8_t src[ROW_BYTES], row[ROW_BYTES], hold[ROW_BYTES];
                int prev = (cur + 2) % 3, next = (cur + 1) % 3;
                driven_row(addr, two, old, otwo, step, EPD_GATES - 1 - (rr + 1), tb[next], ob[next], red[next], ch[next]);
                if (step == STEP_RED) {             /* R=1 drives red here; everything else: no voltage */
                    for (int i = 0; i < ROW_BYTES; i++) src[i] = plane ? ch[cur][i] : 0;
                } else {
                    for (int i = 0; i < ROW_BYTES; i++) hold[i] = (uint8_t)~ch[cur][i];
                    halo_apply(ch[prev], ch[cur], ch[next], tb[cur], ob[cur], red[cur], hold);
                    for (int i = 0; i < ROW_BYTES; i++)     /* OEPL black bit set = controller B/W bit 0 */
                        src[i] = plane ? hold[i] : (uint8_t)((tb[cur][i] & ch[cur][i]) | hold[i]);
                }
                cur = next;
                for (int i = 0; i < ROW_BYTES; i++) row[i] = rev8(src[ROW_BYTES - 1 - i]);
                epd_plane_data(row, ROW_BYTES, plane ? IMG_INVERT_RED : IMG_INVERT_BW);
            }
        }
        flash_sleep();
        ok = epd_refresh_and_sleep();
    }
    g_band_n = 0;
    return ok;
}

static uint8_t fast_tp(int8_t t)
{
    return t >= 30 ? 32 : (t >= 18 ? 40 : 56);       /* colder: the ink moves slower */
}

static bool draw_full_builtin(uint32_t addr, bool two)
{
    epd_set_fast(0, 0, 1);
    g_band_n = 0;
    epd_mark_kind(1);
    epd_stats_reset();
    bool ok = draw_image_once(addr, two);
    for (unsigned i = 0; !ok && i < s_redo_budget && i < sizeof(s_rest_ms) / sizeof(s_rest_ms[0]); i++) {
        g_epd_redo_cnt++;
        exc_note(EXC_REDO, (uint8_t)(i + 1));
        epd_log_note(LOGF_REDO);
        exc_commit();                       /* the supply is about to rest: write what was noted so far */
        rest_ms(s_rest_ms[i]);
        epd_stats_reset();
        ok = draw_image_once(addr, two);
    }
    return ok;      /* a refresh that finished counts as done even if the supply dipped: redoing it would cost
                     * another full refresh on a struggling cell */
}

/* lut: the refresh mode the AP sends with the picture (the tag's LUT setting there) */
bool display_image_from_flash(uint32_t addr, bool two, uint8_t lut)
{
    int8_t temp = hal_temperature_c();
    if (lut != EPD_LUT_DEFAULT && s_prev_valid && temp >= FAST_MIN_TEMP_C) {
        int first, last;
        bool red_lost, red_added, bw, black_to_red;
        if (!diff_rows(s_prev_addr, s_prev_two, addr, two, &first, &last, &red_lost, &red_added, &bw, &black_to_red)) {
            s_prev_addr = addr; s_prev_two = two;           /* same picture: nothing to draw */
            return true;
        }
        int step[3], steps = 0;
        if (lut == EPD_LUT_FAST_NO_REDS) {
            step[steps++] = STEP_NOREDS;
        } else {
            if (red_lost || black_to_red) step[steps++] = STEP_CLEAR;
            if (bw) step[steps++] = STEP_BW;
            if (red_added) step[steps++] = STEP_RED;
        }
        if (first > 0) first--;                             /* the halo reaches one row further */
        if (last < EPD_GATES - 1) last++;
        epd_mark_kind(1);
        epd_stats_reset();
        uint8_t pulses = lut == EPD_LUT_NO_REPEATS ? 3 : lut == EPD_LUT_FAST_NO_REDS ? 2 : 1;
        bool ok = true;
        for (int k = 0; ok && k < steps; k++) {
            epd_chain(k > 0, k < steps - 1);
            epd_set_fast(step[k] == STEP_CLEAR ? EPD_TAB_CLEAR : step[k] == STEP_RED ? EPD_TAB_RED : EPD_TAB_BW,
                         fast_tp(temp), pulses);
            ok = draw_step(addr, two, EPD_GATES - 1 - last, last - first + 1, s_prev_addr, s_prev_two, step[k]);
        }
        epd_chain(false, false);
        epd_set_fast(0, 0, 1);
        if (ok) {
            s_prev_addr = addr; s_prev_two = two;
            return true;
        }
        LOG("fast update failed, full refresh\n");
    }
    bool ok = draw_full_builtin(addr, two);
    s_prev_valid = ok;
    s_prev_addr = addr; s_prev_two = two;
    return ok;
}

/* ------------------------------------------------------------ text screens */
static const scr_item_t *s_items;
static uint8_t s_n;

static uint8_t pixel(int16_t x, int16_t y)
{
    uint8_t c = C_WHITE;
    for (uint8_t i = 0; i < s_n; i++) {
        const scr_item_t *it = &s_items[i];
        if (it->w) {
            if (x >= it->x && x < it->x + it->w && y >= it->y && y < it->y + it->h) c = it->color;
            continue;
        }
        int16_t dx = x - it->x, dy = y - it->y;
        uint8_t sc = it->scale ? it->scale : 1;
        if (dx < 0 || dy < 0 || dy >= FONT_H * sc) continue;
        int16_t ci = dx / (FONT_W * sc);
        if (ci >= (int16_t)strlen(it->text)) continue;
        uint8_t ch = (uint8_t)it->text[ci];
        if (ch < FONT_FIRST || ch > FONT_LAST) continue;
        uint8_t row = font_bits[ch - FONT_FIRST][dy / sc];
        if (row & (0x80 >> ((dx / sc) % FONT_W))) c = it->color;
    }
    return c;
}

static bool draw_items_once(const scr_item_t *items, uint8_t n)
{
    uint8_t row[ROW_BYTES];
    s_items = items;
    s_n = n;
    if (!epd_begin()) return false;
    for (int plane = 0; plane < 2; plane++) {
        epd_plane_start(plane ? 0x26 : 0x24);
        /* RAM row r (gate) is screen column 383 - r; RAM bit b (source) is screen row b */
        for (int16_t r = 0; r < EPD_GATES; r++) {
            int16_t x = SCR_W - 1 - r;
            memset(row, 0, sizeof(row));
            for (int16_t b = 0; b < EPD_SOURCES; b++) {
                uint8_t c = pixel(x, b);
                bool set = plane ? (c == C_RED) : (c != C_BLACK);   /* BW RAM: 1 = white */
                if (set) row[b >> 3] |= (uint8_t)(0x80 >> (b & 7));
            }
            epd_plane_data(row, sizeof(row), false);
            if ((r & 63) == 0) wdt_kick();
        }
    }
    return epd_refresh_and_sleep();
}

bool display_items(const scr_item_t *items, uint8_t n)
{
    s_prev_valid = false;               /* a text screen replaced the stored image */
    epd_set_fast(0, 0, 1);
    g_band_n = 0;
    epd_mark_kind(2);
    epd_stats_reset();
    bool ok = draw_items_once(items, n);
    for (unsigned i = 0; !ok && i < s_redo_budget && i < sizeof(s_rest_ms) / sizeof(s_rest_ms[0]); i++) {
        g_epd_redo_cnt++;
        exc_note(EXC_REDO, (uint8_t)(i + 1));
        epd_log_note(LOGF_REDO);
        exc_commit();                       /* the supply is about to rest: write what was noted so far */
        rest_ms(s_rest_ms[i]);
        epd_stats_reset();
        ok = draw_items_once(items, n);
    }
    return ok;
}

/* ------------------------------------------------------------ helpers */
static char *put_hex(char *p, uint32_t v, int digits)
{
    while (digits--) {
        uint8_t d = (v >> (digits * 4)) & 0xF;
        *p++ = (char)(d < 10 ? '0' + d : 'A' + d - 10);
    }
    return p;
}

static char *put_dec(char *p, uint32_t v)
{
    char t[11];
    int n = 0;
    do { t[n++] = (char)('0' + v % 10); v /= 10; } while (v);
    while (n) *p++ = t[--n];
    return p;
}

static char s_mac[24], s_info[40], s_bat[24];

static void fmt_common(void)
{
    char *p = s_mac;
    for (int i = 7; i >= 0; i--) p = put_hex(p, proto_mac[i], 2);
    *p = 0;
    p = s_info;
    memcpy(p, "hw 0x", 5); p += 5;
    p = put_hex(p, HW_TYPE, 2);
    memcpy(p, "  fw ", 5); p += 5;
    p = put_hex(p, FW_VERSION, 4);
    *p = 0;
    p = s_bat;
    p = put_dec(p, hal_battery_mv());
    memcpy(p, " mV  ", 5); p += 5;
    int8_t t = hal_temperature_c();
    if (t < 0) { *p++ = '-'; t = (int8_t)-t; }
    p = put_dec(p, (uint32_t)t);
    *p++ = 'C';
    *p = 0;
}

void screen_boot(void)
{
    fmt_common();
    const scr_item_t items[] = {
        { 0, 0, SCR_W, 40, C_RED, 0, NULL },
        { 12, 4, 0, 0, C_WHITE, 2, "OpenEPaperLink" },
        { 12, 52, 0, 0, C_BLACK, 1, "Solum M3 2.9\" BWR - CC1310" },
        { 12, 76, 0, 0, C_BLACK, 1, "MAC" },
        { 60, 76, 0, 0, C_BLACK, 1, s_mac },
        { 12, 96, 0, 0, C_BLACK, 1, s_info },
        { 12, 116, 0, 0, C_BLACK, 1, s_bat },
        { 12, 144, 0, 0, C_RED, 1, "Searching for an access point..." },
    };
    display_items(items, sizeof(items) / sizeof(items[0]));
}

void screen_no_ap(void)
{
    fmt_common();
    const scr_item_t items[] = {
        { 0, 0, SCR_W, 40, C_BLACK, 0, NULL },
        { 12, 4, 0, 0, C_WHITE, 2, "No access point" },
        { 12, 56, 0, 0, C_BLACK, 1, "Lost contact with the OEPL AP." },
        { 12, 76, 0, 0, C_BLACK, 1, "Retrying in the background;" },
        { 12, 96, 0, 0, C_BLACK, 1, "press a button to retry now." },
        { 12, 124, 0, 0, C_RED, 1, s_mac },
        { 12, 144, 0, 0, C_BLACK, 1, s_bat },
    };
    display_items(items, sizeof(items) / sizeof(items[0]));
}
