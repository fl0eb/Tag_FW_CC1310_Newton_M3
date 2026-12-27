#ifndef HAL_H
#define HAL_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "board.h"

/* ---- logging on the UART (DIO3, 115200), off in release builds ---- */
#ifndef LOG_ENABLE
#define LOG_ENABLE 0
#endif
#if LOG_ENABLE
void log_printf(const char *fmt, ...);
#define LOG(...)  log_printf(__VA_ARGS__)
#else
#define LOG(...)  do { } while (0)
#endif

/* ---- core ---- */
void hal_init(void);
uint32_t hal_millis(void);                  /* from the AON RTC, runs in standby */
void hal_delay_ms(uint32_t ms);             /* may enter standby */
void hal_reboot(void);

/* reset cause, read once at boot */
enum { RESET_POWERON, RESET_PIN, RESET_BROWNOUT, RESET_WATCHDOG, RESET_SOFT, RESET_OTHER };
uint8_t hal_reset_cause(void);

/* watchdog: ~2x the given time until reset; standby pauses it */
void wdt_start(uint32_t seconds);
void wdt_kick(void);

/* ---- battery / temperature (AON BATMON) ---- */
uint16_t hal_battery_mv(void);
int8_t hal_temperature_c(void);

/* ---- LEDs ---- */
#define LED_GREEN  PIN_LED_GREEN
#define LED_RED    PIN_LED_RED
#define LED_BLUE   PIN_LED_BLUE
void led_set(uint32_t pin, bool on);
void led_blink(uint32_t pin, uint32_t ms);

/* ---- buttons / sleep ---- */
/* returns 0 = timeout, 1 = button 1, 2 = button 2 */
uint8_t hal_sleep_ms(uint32_t ms);
bool hal_button_down(uint8_t n);

/* ---- SPI bus (SSI0) ---- */
void spi_begin(void);
void spi_end(void);
uint8_t spi_xfer(uint8_t b);

/* ---- SPI flash ---- */
bool flash_init(void);                      /* wakes, checks JEDEC id, sleeps */
uint32_t flash_jedec(void);
void flash_wake(void);
void flash_sleep(void);
bool flash_read(uint32_t addr, void *dst, uint32_t len);
bool flash_write(uint32_t addr, const void *src, uint32_t len);
bool flash_erase(uint32_t addr, uint32_t len);   /* 4 KB granularity */

/* ---- EPD ---- */
extern volatile uint16_t g_band_start, g_band_n;   /* partial update: scan only these gate lines (0 = all) */
#define EPD_TAB_BW     1
#define EPD_TAB_CLEAR  3
#define EPD_TAB_RED    4
void epd_chain(bool cont, bool more);
void epd_set_fast(uint8_t mode, uint8_t tp_frames, uint8_t pulses); /* 0 built-in waveform, 1 own black/white table, 2 with red */
bool epd_begin(void);                       /* reset + init, leaves SPI bus taken */
void epd_plane_start(uint8_t ram_cmd);      /* 0x24 = BW (1 = white), 0x26 = red (1 = red) */
void epd_plane_data(const uint8_t *buf, uint32_t len, bool invert);
void epd_plane_fill(uint8_t v, uint32_t len);
void epd_park(void);                        /* reset + deep sleep, no refresh */
bool epd_refresh_and_sleep(void);           /* false on BUSY timeout; releases SPI while busy */
#ifndef EPD_MIN_VBAT_MV
#define EPD_MIN_VBAT_MV 2200                /* a lower reading during a refresh counts as weak supply */
#endif
typedef struct { uint8_t start, end, tries, kind; } epd_mark_t;
void epd_mark_kind(uint8_t k);              /* what the next refresh draws: 1 = stored image, 2 = text screen */
bool epd_mark_pending(epd_mark_t *m);       /* a refresh was started and never finished */
uint8_t epd_mark_tries(const epd_mark_t *m);
void epd_mark_try(void);                    /* count one recovery redraw */
void epd_mark_end(void);                    /* close the pending record */
void epd_stats_reset(void);                 /* clear the min-VBAT tracker */
/* persistent refresh log (INTERNAL flash page 0x1E000, 8-byte append-only records, survives battery removal) */
#define LOGF_REDO      0x02                 /* this refresh is the redo after a weak/failed one */
#define LOGF_RECOVERED 0x04                 /* recovery redraw after a brown-out */
void epd_log_note(uint8_t f);               /* tag the next refresh record */
/* persistent tag settings (INTERNAL flash page 0x1D000, 4-byte append-only records, survive reboot and battery change) */
#define CFG_REFLOG     0x01                 /* full refresh log active (default off; EPD_REFLOG builds force it on) */
#define CFG_EXC        0x02                 /* exception list + uplink to the AP active (default off) */
uint8_t cfg_get(void);
/* exception list: INTERNAL flash page 0x1C000, written only on anomalies (see hal.c) */
#define EXC_BUSY_TIMEOUT 1                  /* refresh did not finish (BUSY stuck), panel hard-reset */
#define EXC_WEAK_SUPPLY  2                  /* refresh finished but VBAT dipped below EPD_MIN_VBAT_MV */
#define EXC_REDO         3                  /* a full redo after a weak/failed refresh (tries = redo number) */
#define EXC_DIED         4                  /* reset during a refresh (rc = reset cause now) */
#define EXC_GAVE_UP      5                  /* retries exhausted, redraw still unconfirmed */
#define EXC_RETRY        6                  /* a later redraw attempt (tries = attempt number) */
typedef struct {
    uint16_t seq, min_mv, dur_ms, refreshes;
    uint8_t  kind, rc, path, vbat16, tries;
    int8_t   temp;
} exc_rec_t;
void exc_note(uint8_t kind, uint8_t tries);  /* remember an anomaly (RAM) */
void exc_commit(void);                      /* write remembered anomalies when the supply is healthy */
uint16_t exc_total(void);                   /* seq of the newest exception, 0 = none */
uint8_t exc_get(exc_rec_t *out, uint8_t max);
uint16_t exc_reported(void);                /* newest seq the AP acknowledged */
bool exc_set_reported(uint16_t seq);
uint16_t epd_min_seen(void);                /* lowest VBAT seen in any refresh since boot */
uint8_t epd_last_busy_q(void);              /* BUSY time of the last refresh in 0.25 s units (255 = 63.75 s or more) */
uint8_t epd_last_min_vbat16(void);          /* lowest VBAT during the last refresh / 16 mV (0xFF = none yet) */
#define CFG_RD_TRIES   0x18                 /* redraw retries used for the current image (2 bits, shift 3) */
#define CFG_REDRAW     0x04                 /* the last image redraw was not confirmed good: retry on later wake-ups */
bool cfg_set(uint8_t mask, bool on);
bool cfg_put(uint8_t mask, uint8_t val);   /* flags = (flags & ~mask) | (val & mask); false: supply too low
                                             * or flash error, nothing changed */
extern volatile uint16_t g_epd_redo_cnt, g_epd_fail_cnt, g_epd_refresh_cnt;

#endif
