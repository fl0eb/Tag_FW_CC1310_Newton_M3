/*
 * OpenEPaperLink firmware for the Solum Newton M3 2.9" BWR tag with a
 * TI CC1310 (sub-GHz). NoRTOS + TI drivers.
 *
 * Main loop: check in with the AP, handle what it has for us, sleep in
 * standby (RTC wake or button edge), repeat. When the AP stops answering,
 * back off, rescan all channels and, if still alone, show a "no AP" screen
 * once and keep scanning with growing intervals.
 */
#include <stdint.h>
#include <NoRTOS.h>
#include "board.h"
#include <ti/drivers/Power.h>
#include <ti/drivers/power/PowerCC26XX.h>
#include "hal.h"
#include "radio.h"
#include "proto.h"
#include "display.h"

#define LOW_BATTERY_MV        2400      /* below: no EPD refresh (the panel needs it) */

/* ------------------------------------------------------------ power saving
 * The standard OEPL algorithm (zbs243/nRF/CC13xx powermgt.c): every
 * check-in stores an interval between INTERVAL_BASE and
 * INTERVAL_AT_MAX_ATTEMPTS, scaled by how many AvailDataReq attempts it
 * needed; the next sleep is the average of the last 8. */
static uint16_t s_attemptArr[POWER_SAVING_SMOOTHING];
static uint8_t  s_attemptIdx;
static uint8_t  s_scanAttempts;

static void initPowerSaving(uint16_t v)
{
    for (int c = 0; c < POWER_SAVING_SMOOTHING; c++) s_attemptArr[c] = v;
}

static void addAverageValue(void)
{
    uint32_t v = (uint32_t)(INTERVAL_AT_MAX_ATTEMPTS - INTERVAL_BASE) * proto_last_attempt;
    v = v / DATA_REQ_MAX_ATTEMPTS + INTERVAL_BASE;
    s_attemptArr[s_attemptIdx++ % POWER_SAVING_SMOOTHING] = (uint16_t)v;
}

static uint16_t getNextSleep(void)
{
    uint32_t avg = 0;
    for (int c = 0; c < POWER_SAVING_SMOOTHING; c++) avg += s_attemptArr[c];
    return (uint16_t)(avg / POWER_SAVING_SMOOTHING);
}

static uint32_t getNextScanSleep(bool increment)
{
    if (increment && s_scanAttempts < 255) s_scanAttempts++;
    if (s_scanAttempts < INTERVAL_1_ATTEMPTS) return INTERVAL_1_TIME;
    if (s_scanAttempts < INTERVAL_1_ATTEMPTS + INTERVAL_2_ATTEMPTS) return INTERVAL_2_TIME;
    return INTERVAL_3_TIME;
}

/* state kept in RAM across standby */
enum { TAG_MODE_ASSOCIATED, TAG_MODE_CHANSEARCH };
static uint8_t  s_mode;
static uint8_t  s_channel;
static bool     s_noApShown;
static uint8_t  s_wakeReason;
static bool     s_fastNextCheckin;
static uint32_t s_fastDelayMs;          /* delay before that second check-in */

/* second check-in after a button press, as the nRF52811 tag firmware does it: after 10 s, so the picture the
 * AP (or what is behind it) makes for the press is there; at once if a stored button image was shown */
#define WAKE_SECOND_CHECKIN_DELAY_MS 10000u

static uint8_t channel_select(uint8_t rounds)
{
    led_set(LED_BLUE, true);
    hal_delay_ms(20);
    led_set(LED_BLUE, false);
    return proto_scan(rounds);
}

/* doSleep(): standby until the RTC or a button. A button wakes the tag
 * early and is reported as the wakeup reason of the next check-in. */
static void sleep_and_wake_ms(uint32_t ms)
{
    radio_close();
    flash_sleep();
    LOG("sleep %u ms, constraints %x\n", ms, (unsigned)Power_getConstraintMask());
    wdt_kick();
    uint8_t b = hal_sleep_ms(ms);
    if (b) {
        LOG("button %u\n", b);
        s_wakeReason = b == 1 ? WAKEUP_REASON_BUTTON1 : WAKEUP_REASON_BUTTON2;
        if (s_mode == TAG_MODE_CHANSEARCH) s_scanAttempts = 0;
    }
}

static void sleep_and_wake(uint32_t s)
{
    sleep_and_wake_ms(s * 1000u);
}

/* A refresh that was started and never finished means the tag browned out
 * with the panel half driven. Wait for the cell to recover, then redraw the
 * stored latest image, at most twice per incident (a death loop would
 * otherwise drain the cell). */
#define RECOVER_MV 2800

static void recover_refresh(uint8_t rc)
{
    epd_mark_t m;
    if (!epd_mark_pending(&m)) return;
    uint8_t tries = epd_mark_tries(&m);
    bool died = rc == RESET_BROWNOUT || rc == RESET_OTHER || rc == RESET_WATCHDOG;
    LOG("refresh marker: kind %u tries %u rc %u\n", m.kind, tries, rc);
    if (died) exc_note(EXC_DIED, tries);
    if (!died || m.kind != 1 || tries >= 1) {
        if (died && m.kind == 1) {      /* the recovery redraw died too: unconfirmed, no further retry for this image */
            exc_note(EXC_GAVE_UP, tries);
            redraw_note(false, true);
        }
        epd_mark_end();
        return;
    }
    epd_mark_try();
    for (int n = 0; hal_battery_mv() < RECOVER_MV; n++) {
        if (n >= 60) { epd_mark_end(); return; }        /* ~10 min: give up */
        wdt_kick();
        hal_sleep_ms(10000);
    }
    epd_log_note(LOGF_RECOVERED);
    display_set_redo(0);                /* one draw, no inline redo chain */
    if (!img_draw_latest()) epd_mark_end();
    display_set_redo(1);
    epd_mark_end();                     /* no-op when the refresh closed it */
}

/* ------------------------------------------------------------ redraw retry (reliability, always on)
 * Bounded and cheap. A draw of the stored image that was not confirmed good (hard failure after its single
 * inline redo, or a weak supply) sets the persisted CFG_REDRAW flag. ONE deferred retry follows, 3 wake-ups later,
 * after the check-in, as a single refresh without inline redo, and only with the cell above RETRY_MV. The number of
 * retries used is persisted (CFG_RD_TRIES), so a reboot cannot re-arm it; only a new image from the AP resets it.
 * Nothing happens while the flag is clear. */
#define REDRAW_MAX_TRIES 1
#define REDRAW_WAIT_WAKES 3
#define RETRY_MV 2800
static bool s_rd_pending;
static uint8_t s_rd_wait;

static uint8_t rd_tries(void) { return (uint8_t)((cfg_get() & CFG_RD_TRIES) >> 3); }

void redraw_note(bool ok, bool new_image)
{
    if (ok) {
        s_rd_pending = false; s_rd_wait = 0;
        if (cfg_get() & (CFG_REDRAW | CFG_RD_TRIES)) cfg_put(CFG_REDRAW | CFG_RD_TRIES, 0);
        return;
    }
    s_rd_pending = true;
    if (new_image) { s_rd_wait = REDRAW_WAIT_WAKES; cfg_put(CFG_REDRAW | CFG_RD_TRIES, CFG_REDRAW); }
    else if (!(cfg_get() & CFG_REDRAW)) cfg_put(CFG_REDRAW, CFG_REDRAW);   /* false on a low supply: tried again later */
}

/* called AFTER the check-in, so it never delays one; the next sleep simply starts later */
static void redraw_retry(uint16_t mv)
{
    if (!s_rd_pending) return;
    if (!(cfg_get() & CFG_REDRAW)) cfg_put(CFG_REDRAW, CFG_REDRAW);
    if (s_rd_wait) { s_rd_wait--; return; }
    uint8_t used = rd_tries();
    if (used >= REDRAW_MAX_TRIES) return;                   /* spent for this image: wait for a new one */
    if (mv < RETRY_MV) return;                              /* cell too weak: keep what is on the panel */
    cfg_put(CFG_RD_TRIES, (uint8_t)((used + 1) << 3));      /* persisted before the attempt */
    exc_note(EXC_RETRY, (uint8_t)(used + 1));
    display_set_redo(0);
    bool ok = img_draw_latest();
    display_set_redo(1);
    if (!ok) exc_note(EXC_GAVE_UP, (uint8_t)(used + 1));
}

int main(void)
{
    board_init();
    NoRTOS_start();
    hal_init();
    wdt_start(30);

    uint8_t rc = hal_reset_cause();
    LOG("\n=== OEPL Solum M3 2.9 BWR (CC1310) fw %04X hw %02X, reset %u ===\n",
        FW_VERSION, HW_TYPE, rc);
    proto_init();
    if (!flash_init()) LOG("SPI flash not found!\n");
    uint16_t mv = hal_battery_mv();
    LOG("battery %u mV, %d C\n", mv, hal_temperature_c());
    s_wakeReason = rc == RESET_WATCHDOG ? WAKEUP_REASON_WDT_RESET : WAKEUP_REASON_FIRSTBOOT;

    s_rd_pending = (cfg_get() & CFG_REDRAW) != 0;      /* an unconfirmed redraw survives a reset ... */
    s_rd_wait = REDRAW_WAIT_WAKES;                     /* ... but is retried late, and at most once per image */
    recover_refresh(rc);

    /* splash only on a real power-up / reset button; not after a WDT or
     * brown-out reset, which would otherwise loop on a weak battery */
    if ((rc == RESET_POWERON || rc == RESET_PIN || rc == RESET_SOFT) && mv >= LOW_BATTERY_MV) {
        /* put the stored image back instead of a text screen (one refresh, and the display keeps its content);
         * the text screen only when there is no stored image */
        if (!img_draw_special(CUSTOM_IMAGE_SPLASHSCREEN) && !img_draw_latest()) { screen_boot(); img_screen_replaced(); }
    } else {
        epd_park();     /* no refresh now: still get the panel into deep sleep */
    }

    /* standard boot: channelSelect(4); associated -> INTERVAL_BASE,
     * otherwise show "no AP" and start the channel search */
    s_channel = channel_select(4);
    if (s_channel) {
        initPowerSaving(INTERVAL_BASE);
        s_mode = TAG_MODE_ASSOCIATED;
        sleep_and_wake(5);
    } else {
        if (mv >= LOW_BATTERY_MV && !img_draw_special(CUSTOM_IMAGE_LOST_CONNECTION)) { screen_no_ap(); img_screen_replaced(); }
        s_noApShown = true;
        initPowerSaving(INTERVAL_AT_MAX_ATTEMPTS);
        s_mode = TAG_MODE_CHANSEARCH;
        sleep_and_wake(120);
    }

    for (;;) {
        wdt_kick();
        mv = hal_battery_mv();
        if (proto_req_reboot) { LOG("reboot requested\n"); hal_delay_ms(50); hal_reboot(); }
        if (proto_req_scan) { proto_req_scan = false; s_mode = TAG_MODE_CHANSEARCH; }
        exc_commit();

        if (s_mode == TAG_MODE_ASSOCIATED) {
            /* TagAssociated() */
            checkin_t ci = { s_wakeReason, mv, hal_temperature_c() };
            struct AvailDataInfo ai;
            bool got = proto_checkin(s_channel, &ci, &ai);
            radio_close();

            /* a button wake shows its custom image (if the AP stored one) and
             * asks for a second check-in, whether or not the AP answered. Another press during the wait is
             * reported at once and starts the wait again */
            if (ci.wakeup_reason == WAKEUP_REASON_BUTTON1 || ci.wakeup_reason == WAKEUP_REASON_BUTTON2) {
                bool shown = false;
                if (mv >= LOW_BATTERY_MV)
                    shown = img_draw_special(ci.wakeup_reason == WAKEUP_REASON_BUTTON1 ? CUSTOM_IMAGE_BUTTON1 : CUSTOM_IMAGE_BUTTON2);
                s_fastDelayMs = shown ? 100u : WAKE_SECOND_CHECKIN_DELAY_MS;
                s_fastNextCheckin = true;
            }
            if (got) {
                s_wakeReason = WAKEUP_REASON_TIMED;
                if (s_noApShown) s_noApShown = false;
            }

            addAverageValue();
            uint16_t nextCheckInFromAP = 0;
            if (!got) {
                LOG("check-in: no reply (%u attempts)\n", proto_last_attempt);
            } else {
                nextCheckInFromAP = ai.nextCheckIn;
                if (ai.dataType != DATATYPE_NOUPDATE && !proto_process(&ai, mv >= LOW_BATTERY_MV))
                    nextCheckInFromAP = 0;      /* failed transfer: the algorithm decides */
                exc_commit();
                proto_report_exceptions(s_channel);   /* only with the diagnostics flag on */
            }

            redraw_retry(mv);               /* after the check-in: a retry can no longer delay it */
            uint16_t next = getNextSleep();
            if (next == INTERVAL_AT_MAX_ATTEMPTS) {
                /* no contact for a long time: look for an AP (enableScanForAPAfterTimeout) */
                LOG("AP lost\n");
                s_mode = TAG_MODE_CHANSEARCH;
                continue;
            }
            if (s_fastNextCheckin) {
                s_fastNextCheckin = false;
                sleep_and_wake_ms(s_fastDelayMs);
            } else if (nextCheckInFromAP) {
                sleep_and_wake((nextCheckInFromAP & 0x8000) ? (nextCheckInFromAP & 0x7FFFu)
                                                            : (uint32_t)nextCheckInFromAP * 60u);
            } else {
                sleep_and_wake(next);
            }
        } else {
            /* TagChanSearch() */
            s_channel = channel_select(2);
            if (!s_channel && !s_noApShown && mv >= LOW_BATTERY_MV) {
                if (!img_draw_special(CUSTOM_IMAGE_LOST_CONNECTION)) { screen_no_ap(); img_screen_replaced(); }
                s_noApShown = true;
            }
            if (s_channel) {
                /* AP back: put the stored image up again instead of the
                 * "no AP" screen (upstream CC13xx TagChanSearch); the AP
                 * would not resend an image it thinks is shown */
                if (s_noApShown && mv >= LOW_BATTERY_MV) {
                    img_draw_latest();
                    s_noApShown = false;
                }
                s_scanAttempts = 0;
                s_wakeReason = WAKEUP_REASON_NETWORK_SCAN;
                initPowerSaving(INTERVAL_BASE);
                s_mode = TAG_MODE_ASSOCIATED;
                sleep_and_wake(getNextSleep());
            } else {
                sleep_and_wake(getNextScanSleep(true));
            }
        }
    }
}
