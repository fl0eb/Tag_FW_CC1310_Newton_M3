/*
 * Hardware layer: logging, sleep/wake, buttons, LEDs, battery, watchdog,
 * SPI bus, W25Q80 SPI flash and the SSD16xx-class EPD (potentially an SSD1685).
 */
#include <stdarg.h>
#include <string.h>
#include "hal.h"

#include <ti/drivers/PIN.h>
#include <ti/drivers/pin/PINCC26XX.h>
#include <ti/drivers/Power.h>
#include <ti/drivers/power/PowerCC26XX.h>
#include <ti/drivers/dpl/ClockP.h>
#include <ti/drivers/dpl/SemaphoreP.h>
#include <ti/drivers/dpl/HwiP.h>

#include DeviceFamily_constructPath(inc/hw_memmap.h)
#include DeviceFamily_constructPath(driverlib/ssi.h)
#include DeviceFamily_constructPath(driverlib/aon_rtc.h)
#include DeviceFamily_constructPath(driverlib/aon_batmon.h)
#include DeviceFamily_constructPath(driverlib/sys_ctrl.h)
#include DeviceFamily_constructPath(driverlib/watchdog.h)
#include DeviceFamily_constructPath(driverlib/prcm.h)
#include DeviceFamily_constructPath(driverlib/uart.h)
#include DeviceFamily_constructPath(driverlib/cpu.h)
#include DeviceFamily_constructPath(driverlib/flash.h)
#include DeviceFamily_constructPath(inc/hw_gpio.h)
#include DeviceFamily_constructPath(inc/hw_ioc.h)
#include DeviceFamily_constructPath(driverlib/ioc.h)

#define SPI_HZ   4000000u

static PIN_State   s_pinState;
static PIN_Handle  s_pins;
static SemaphoreP_Struct s_wakeSemStruct;
static SemaphoreP_Handle s_wakeSem;
static volatile uint8_t s_btnEvent;
static uint8_t s_resetCause;

/* ================================================================ logging */
#if LOG_ENABLE
/* the UART is powered only while a line is printed, so standby is unaffected */
static void uart_begin(void)
{
    Power_setDependency(PowerCC26XX_PERIPH_UART0);
    UARTDisable(UART0_BASE);
    UARTConfigSetExpClk(UART0_BASE, 48000000u, 115200,
                        UART_CONFIG_WLEN_8 | UART_CONFIG_STOP_ONE | UART_CONFIG_PAR_NONE);
    UARTEnable(UART0_BASE);
    PINCC26XX_setMux(s_pins, PIN_UART_TX, IOC_PORT_MCU_UART0_TX);
}
static void uart_end(void)
{
    while (UARTBusy(UART0_BASE)) { }
    PINCC26XX_setMux(s_pins, PIN_UART_TX, IOC_PORT_GPIO);   /* GPIO high = idle */
    UARTDisable(UART0_BASE);
    Power_releaseDependency(PowerCC26XX_PERIPH_UART0);
}

static void log_putc(char c)
{
    if (c == '\n') UARTCharPut(UART0_BASE, '\r');
    UARTCharPut(UART0_BASE, c);
}

static void log_puts(const char *s) { while (*s) log_putc(*s++); }

static void log_num(uint32_t v, unsigned base, int width, char pad, bool neg)
{
    char tmp[12];
    int n = 0;
    do {
        unsigned d = v % base;
        tmp[n++] = (char)(d < 10 ? '0' + d : 'A' + d - 10);
        v /= base;
    } while (v && n < 11);
    if (neg) tmp[n++] = '-';
    while (width-- > n) log_putc(pad);
    while (n) log_putc(tmp[--n]);
}

/* minimal printf: %d %i %u %x %X %c %s %%, with optional 0 and width */
void log_printf(const char *fmt, ...)
{
    va_list ap;
    uint32_t t = hal_millis();
    uart_begin();
    va_start(ap, fmt);
    log_putc('[');
    log_num(t / 1000, 10, 5, ' ', false);
    log_putc('.');
    log_num(t % 1000, 10, 3, '0', false);
    log_puts("] ");
    for (; *fmt; fmt++) {
        if (*fmt != '%') { log_putc(*fmt); continue; }
        fmt++;
        char pad = ' ';
        int width = 0;
        if (*fmt == '0') { pad = '0'; fmt++; }
        while (*fmt >= '0' && *fmt <= '9') width = width * 10 + (*fmt++ - '0');
        if (*fmt == 'l') fmt++;
        switch (*fmt) {
        case 'd': case 'i': {
            int32_t v = va_arg(ap, int32_t);
            log_num(v < 0 ? (uint32_t)-v : (uint32_t)v, 10, width, pad, v < 0);
            break;
        }
        case 'u': log_num(va_arg(ap, uint32_t), 10, width, pad, false); break;
        case 'x': case 'X': log_num(va_arg(ap, uint32_t), 16, width, pad, false); break;
        case 'c': log_putc((char)va_arg(ap, int)); break;
        case 's': log_puts(va_arg(ap, const char *)); break;
        case '%': log_putc('%'); break;
        default: log_putc('?'); break;
        }
    }
    va_end(ap);
    uart_end();
}
#endif

/* ================================================================ core */
static void pin_cb(PIN_Handle h, PIN_Id pin)
{
    (void)h;
    if (pin == PIN_BTN1) s_btnEvent = 1;
    else if (pin == PIN_BTN2) s_btnEvent = 2;
    SemaphoreP_post(s_wakeSem);
}

void hal_init(void)
{
    uint32_t src = SysCtrlResetSourceGet();
    switch (src) {
    case RSTSRC_PWR_ON:     s_resetCause = RESET_POWERON; break;
    case RSTSRC_PIN_RESET:  s_resetCause = RESET_PIN; break;
    case RSTSRC_VDDS_LOSS:
    case RSTSRC_VDDR_LOSS:  s_resetCause = RESET_BROWNOUT; break;
    case RSTSRC_WARMRESET:  s_resetCause = RESET_WATCHDOG; break;   /* WDT and lockup */
    case RSTSRC_SYSRESET:   s_resetCause = RESET_SOFT; break;
    default:                s_resetCause = RESET_OTHER; break;
    }

    /* take every pin, with the board's low-power configuration */
    s_pins = PIN_open(&s_pinState, BoardGpioInitTable);
    PIN_setInterrupt(s_pins, PIN_BTN1 | PIN_IRQ_NEGEDGE);
    PIN_setInterrupt(s_pins, PIN_BTN2 | PIN_IRQ_NEGEDGE);
    SemaphoreP_Params sp;
    SemaphoreP_Params_init(&sp);
    s_wakeSem = SemaphoreP_constructBinary(&s_wakeSemStruct, 0);
    PIN_registerIntCb(s_pins, pin_cb);

    AONBatMonEnable();
}

uint8_t hal_reset_cause(void) { return s_resetCause; }

uint32_t hal_millis(void)
{
    uint64_t v = AONRTCCurrent64BitValueGet();
    uint32_t sec = (uint32_t)(v >> 32), frac = (uint32_t)v;
    return sec * 1000u + (uint32_t)(((uint64_t)frac * 1000u) >> 32);
}

void hal_delay_ms(uint32_t ms)
{
    if (ms) ClockP_usleep(ms * 1000u);
}

void hal_reboot(void)
{
    SysCtrlSystemReset();
}

/* ================================================================ watchdog */
static uint32_t s_wdtReload;

void wdt_start(uint32_t seconds)
{
    /* WDT clock = 48 MHz / 32. First timeout sets the interrupt flag
     * (interrupt left disabled in the NVIC), the second one resets. */
    s_wdtReload = seconds * 1500000u;
    WatchdogUnlock();
    WatchdogReloadSet(s_wdtReload);
    WatchdogResetEnable();
    WatchdogStallEnable();          /* stop while halted by the debugger */
    WatchdogEnable();
    WatchdogLock();
}

void wdt_kick(void)
{
    if (!s_wdtReload) return;
    WatchdogUnlock();
    WatchdogIntClear();
    WatchdogReloadSet(s_wdtReload);
    WatchdogLock();
}

/* ================================================================ battery */
uint16_t hal_battery_mv(void)
{
    uint32_t v = AONBatMonBatteryVoltageGet();   /* 3.8 fixed point volts */
    return (uint16_t)((v * 1000u) >> 8);
}

int8_t hal_temperature_c(void)
{
    return (int8_t)AONBatMonTemperatureGetDegC();
}

/* ================================================================ LEDs */
void led_set(uint32_t pin, bool on)
{
    PIN_setOutputValue(s_pins, pin, on ? 0 : 1);
}

void led_blink(uint32_t pin, uint32_t ms)
{
    led_set(pin, true);
    hal_delay_ms(ms);
    led_set(pin, false);
}

/* ================================================================ sleep */
bool hal_button_down(uint8_t n)
{
    return PIN_getInputValue(n == 1 ? PIN_BTN1 : PIN_BTN2) == 0;   /* active low */
}

/* accept a press: wait (max 3 s) for the release so its contact bounce is
 * not taken for a second press, then drop the edges seen meanwhile */
static uint8_t accept_press(uint8_t b)
{
    uint32_t t0 = hal_millis();
    led_set(LED_GREEN, true);           /* immediate feedback */
    hal_delay_ms(40);
    led_set(LED_GREEN, false);
    while (hal_button_down(b) && hal_millis() - t0 < 3000) hal_delay_ms(20);
    hal_delay_ms(30);
    s_btnEvent = 0;
    SemaphoreP_pend(s_wakeSem, 0);
    return b;
}

uint8_t hal_sleep_ms(uint32_t ms)
{
    /* a press during the active period is handled right away, not lost */
    if (s_btnEvent) return accept_press(s_btnEvent);
    SemaphoreP_pend(s_wakeSem, 0);      /* drop stale wakeups */
    while (ms) {
        uint32_t chunk = ms > 3600000u ? 3600000u : ms;
        uint32_t ticks = (uint32_t)(((uint64_t)chunk * 1000u) / ClockP_getSystemTickPeriod());
        if (SemaphoreP_pend(s_wakeSem, ticks) == SemaphoreP_OK && s_btnEvent) {
            /* debounce: must still be pressed after 30 ms */
            uint8_t b = s_btnEvent;
            s_btnEvent = 0;
            hal_delay_ms(30);
            if (hal_button_down(b)) return accept_press(b);
            continue;                   /* glitch: keep sleeping (time not exact, fine) */
        }
        ms -= chunk;
    }
    return 0;
}

/* ================================================================ SPI */
static uint8_t s_spiDepth;

void spi_begin(void)
{
    if (s_spiDepth++) return;
    Power_setConstraint(PowerCC26XX_SB_DISALLOW);
    Power_setDependency(PowerCC26XX_PERIPH_SSI0);
    PIN_setConfig(s_pins, PIN_BM_INPUT_MODE, PIN_SPI_MISO | PIN_INPUT_EN | PIN_PULLUP);
    PINCC26XX_setMux(s_pins, PIN_SPI_MISO, IOC_PORT_MCU_SSI0_RX);
    PINCC26XX_setMux(s_pins, PIN_SPI_MOSI, IOC_PORT_MCU_SSI0_TX);
    PINCC26XX_setMux(s_pins, PIN_SPI_CLK,  IOC_PORT_MCU_SSI0_CLK);
    SSIDisable(SSI0_BASE);
    SSIConfigSetExpClk(SSI0_BASE, 48000000u, SSI_FRF_MOTO_MODE_0, SSI_MODE_MASTER, SPI_HZ, 8);
    SSIEnable(SSI0_BASE);
    uint32_t dummy;
    while (SSIDataGetNonBlocking(SSI0_BASE, &dummy)) { }
}

void spi_end(void)
{
    if (!s_spiDepth || --s_spiDepth) return;
    while (SSIBusy(SSI0_BASE)) { }
    SSIDisable(SSI0_BASE);
    PINCC26XX_setMux(s_pins, PIN_SPI_MISO, IOC_PORT_GPIO);
    PINCC26XX_setMux(s_pins, PIN_SPI_MOSI, IOC_PORT_GPIO);
    PINCC26XX_setMux(s_pins, PIN_SPI_CLK,  IOC_PORT_GPIO);
    PIN_setConfig(s_pins, PIN_BM_INPUT_MODE, PIN_SPI_MISO | PIN_INPUT_DIS | PIN_PULLUP);
    PIN_setOutputValue(s_pins, PIN_SPI_MOSI, 0);
    PIN_setOutputValue(s_pins, PIN_SPI_CLK, 0);
    Power_releaseDependency(PowerCC26XX_PERIPH_SSI0);
    Power_releaseConstraint(PowerCC26XX_SB_DISALLOW);
}

uint8_t spi_xfer(uint8_t b)
{
    uint32_t r;
    SSIDataPut(SSI0_BASE, b);
    SSIDataGet(SSI0_BASE, &r);
    return (uint8_t)r;
}

/* ================================================================ flash */
#define F_WREN   0x06
#define F_RDSR   0x05
#define F_READ   0x03
#define F_PP     0x02
#define F_SE4K   0x20
#define F_JEDEC  0x9F
#define F_DPD    0xB9
#define F_RDPD   0xAB

static bool s_flashAwake;

static inline void fcs(bool sel) { PIN_setOutputValue(s_pins, PIN_FLASH_CS, sel ? 0 : 1); }

static void fcmd(uint8_t c) { fcs(true); spi_xfer(c); fcs(false); }

static void faddr(uint8_t c, uint32_t a)
{
    fcs(true);
    spi_xfer(c);
    spi_xfer((uint8_t)(a >> 16));
    spi_xfer((uint8_t)(a >> 8));
    spi_xfer((uint8_t)a);
}

static bool fwait(uint32_t timeout_ms)
{
    uint32_t t0 = hal_millis();
    fcs(true);
    spi_xfer(F_RDSR);
    while (spi_xfer(0xFF) & 1) {
        if (hal_millis() - t0 > timeout_ms) { fcs(false); return false; }
    }
    fcs(false);
    return true;
}

void flash_wake(void)
{
    if (s_flashAwake) return;
    spi_begin();
    fcmd(F_RDPD);
    spi_end();
    ClockP_usleep(50);                  /* tRES1 = 3 us */
    s_flashAwake = true;
}

void flash_sleep(void)
{
    if (!s_flashAwake) return;
    spi_begin();
    fwait(1000);
    fcmd(F_DPD);
    spi_end();
    s_flashAwake = false;
}

uint32_t flash_jedec(void)
{
    uint32_t id;
    flash_wake();
    spi_begin();
    fcs(true);
    spi_xfer(F_JEDEC);
    id = (uint32_t)spi_xfer(0) << 16;
    id |= (uint32_t)spi_xfer(0) << 8;
    id |= spi_xfer(0);
    fcs(false);
    spi_end();
    return id;
}

bool flash_init(void)
{
    uint32_t id = flash_jedec();
    flash_sleep();
    LOG("flash JEDEC %06X\n", id);
    return id == 0xEF4014;
}

bool flash_read(uint32_t addr, void *dst, uint32_t len)
{
    uint8_t *p = dst;
    if (addr + len > FLASH_SIZE) return false;
    flash_wake();
    spi_begin();
    faddr(F_READ, addr);
    while (len--) *p++ = spi_xfer(0xFF);
    fcs(false);
    spi_end();
    return true;
}

bool flash_write(uint32_t addr, const void *src, uint32_t len)
{
    const uint8_t *p = src;
    bool ok = true;
    if (addr + len > FLASH_SIZE) return false;
    flash_wake();
    spi_begin();
    while (len && ok) {
        uint32_t n = FLASH_PAGE - (addr & (FLASH_PAGE - 1));
        if (n > len) n = len;
        fcmd(F_WREN);
        faddr(F_PP, addr);
        for (uint32_t i = 0; i < n; i++) spi_xfer(p[i]);
        fcs(false);
        ok = fwait(20);                 /* tPP max 3 ms */
        addr += n; p += n; len -= n;
    }
    spi_end();
    return ok;
}

bool flash_erase(uint32_t addr, uint32_t len)
{
    bool ok = true;
    if ((addr & (FLASH_SECTOR - 1)) || addr + len > FLASH_SIZE) return false;
    flash_wake();
    spi_begin();
    for (uint32_t a = addr; a < addr + len && ok; a += FLASH_SECTOR) {
        fcmd(F_WREN);
        faddr(F_SE4K, a);
        fcs(false);
        ok = fwait(600);                /* tSE max 400 ms */
    }
    spi_end();
    return ok;
}

/* ================================================================ EPD */
static inline void ecs(bool sel) { PIN_setOutputValue(s_pins, PIN_EPD_CS, sel ? 0 : 1); }
static inline void edc(bool data) { PIN_setOutputValue(s_pins, PIN_EPD_DC, data ? 1 : 0); }

static void ecmd(uint8_t c)
{
    edc(false); ecs(true); spi_xfer(c); ecs(false); edc(true);
}

static void edata(uint8_t d)
{
    ecs(true); spi_xfer(d); ecs(false);
}

static bool epd_busy(void) { return PIN_getInputValue(PIN_EPD_BUSY) != 0; }

/* Supply watch during a refresh (also in RELEASE builds, readable over JTAG):
 * lowest battery voltage seen while the panel was driven, the refresh
 * duration, and how often a refresh failed or was redone. */
volatile uint16_t g_epd_min_mv = 0xFFFF;
volatile uint16_t g_epd_last_ms;
volatile uint16_t g_epd_fail_cnt;
volatile uint16_t g_epd_redo_cnt;
volatile uint16_t g_epd_refresh_cnt;      /* refreshes started since boot */

static void epd_sample_vbat(void)
{
    uint16_t mv = hal_battery_mv();
    if (mv < g_epd_min_mv) g_epd_min_mv = mv;
}

#ifndef EPD_POLL_MS
#define EPD_POLL_MS 250             /* BUSY poll interval in standby: ~80 wakes per refresh instead of ~400 */
#endif

/* waits for BUSY low; with the bus released the CPU sleeps in standby */
static bool epd_wait(uint32_t timeout_ms, bool release_bus)
{
    uint32_t t0 = hal_millis(), polls = 0;
    bool ok = true;
    if (release_bus) spi_end();
    while (epd_busy()) {
        if (hal_millis() - t0 > timeout_ms) { ok = false; break; }
        hal_delay_ms(release_bus ? EPD_POLL_MS : 2);
        wdt_kick();                     /* a slow refresh (27 s+) must not trip the 30 s watchdog */
        if (release_bus) epd_sample_vbat();
        polls++;
    }
    if (release_bus) LOG("epd: busy %u ms, %u polls\n", hal_millis() - t0, polls);
    if (release_bus) spi_begin();
    return ok;
}

/* ---- fast waveform (own table, SSD16xx class, potentially SSD1685: 227-byte 0x32 register) --------------------
 * The panel's built-in waveform costs ~40 mC and 20 s per refresh. With a table of our own (black = VSH1
 * for TP frames, white = VSL for TP frames, red = short VSH1 then long VSH2) a black/white update takes
 * ~2 s and ~4.5 mC. Layout (SSD1685 datasheet fig. 6-6): LUTC (VCOM) 0-55, LUTR 56-111, LUTW 112-167,
 * LUTB 168-223, each 8 groups x [RP][A][B][C][D][SR_AB][SR_CD], phase byte = VS<<6 | TP; 224 FR; 225-226 XON.
 * Writes shorter than 227 bytes are ignored. The table is only accepted after the panel's own waveform has been loaded once (0x22=0xB1), and the refresh
 * must not reload it (0x22=0xC7). */
volatile uint16_t g_band_start, g_band_n;     /* scan only gate lines [start, start+n): partial update; 0 = all */
static uint8_t s_pulses = 1;                    /* repeats of the black/white pulse */
#define CLEAR_SHAKES  3                         /* clearing table: back and forth, equal both ways ... */
#define CLEAR_FRAMES  10                        /* ... this many frames each */
/* red pulse, frames of VSH2 (5 V): 1.5 x 63 in "Fastest" (a little paler, chosen for the battery), 2 x 63 in
 * "Clear". 3 x costs a third more than 2 x for little, 1 x is washed out */
#define RED_FRAMES_FAST  96
#define RED_FRAMES_CLEAR 126
static uint8_t s_fast_mode, s_fast_tp;        /* 0 built-in waveform, 1 black/white table, 2 black/white/red table */

void epd_set_fast(uint8_t mode, uint8_t tp_frames, uint8_t pulses) { s_fast_mode = mode; s_fast_tp = tp_frames; s_pulses = pulses; }

static void lut_group(uint8_t *g, uint8_t rp, uint8_t vsa, uint8_t tpa, uint8_t vsb, uint8_t tpb)
{
    g[0] = rp;
    g[1] = (uint8_t)((vsa << 6) | tpa);
    g[2] = (uint8_t)((vsb << 6) | tpb);
    g[5] = 1;                                   /* SR AB once; C/D skipped (length 0) */
}

#ifndef EPD_VGH
#define EPD_VGH 0x07                            /* full-refresh gate drive +/-12.0 V (POR 20 V): -35% charge, identical contrast */
#endif
#ifndef EPD_FAST_VGH
#define EPD_FAST_VGH 0x17                       /* fast-LUT gate drive +/-20.0 V: must exceed +/-15 V VSH1/VSL with margin */
#endif
#ifndef EPD_FAST_0C3
#define EPD_FAST_0C3 0x9A                       /* fast-LUT Phase 3 booster (Strength 2, 7.3 us): >2.4x headroom at +/-20 V without 16 mA POR spikes */
#endif

/* EPD_TAB_BW: changed pixels to black/white. EPD_TAB_CLEAR: pixels losing red to black/white, after a
 * back-and-forth shake that pulls the red ink back. EPD_TAB_RED: pixels getting red. In each, the pixels of
 * the other steps get no voltage: in BW and CLEAR they are marked R=1 (LUTR = VSS), in RED they are R=0 (LUTW
 * and LUTB = VSS). */
static void epd_fast_lut(bool first)
{
    static uint8_t l[227];                      /* static: stack */
    for (int i = 0; i < 227; i++) l[i] = 0;
    uint8_t tp = s_fast_tp;
    uint8_t frames = s_pulses >= 3 ? RED_FRAMES_CLEAR : RED_FRAMES_FAST;
    uint8_t bal = (uint8_t)(frames / 3);        /* frames at 15 V that equal the red pulse */
    if (s_fast_mode == EPD_TAB_RED) {
        /* VSH2 alone: a black pulse (VSH1) in front of it leaves the red dull brown */
        /* net drive: red adds VSH2 (5 V) for 3 x 63 frames, clearing it later gives VSL (-15 V) for tp frames.
         * The clearing table white pulse therefore stops at bal = frames / 3, and what tp is short of that goes in
         * front of the red pulse: the two are then equal and opposite */
        uint8_t lead = tp < bal ? (uint8_t)(bal - tp) : 0;
        lut_group(&l[0],   1, 0, lead, 0, 0);               /* VCOM follows the sequence */
        lut_group(&l[56],  1, 2, lead, 0, 0);               /* LUTR: VSL ... */
        if (frames == RED_FRAMES_CLEAR) {
            lut_group(&l[7],   2, 0, 63, 0, 0);
            lut_group(&l[63],  2, 3, 63, 0, 0);             /* ... then VSH2 */
        } else {
            lut_group(&l[7],   1, 0, 63, 0, RED_FRAMES_FAST - 63);
            lut_group(&l[63],  1, 3, 63, 3, RED_FRAMES_FAST - 63);
        }
    } else if (s_fast_mode == EPD_TAB_CLEAR) {
        if (tp > bal) tp = bal;
        lut_group(&l[0],   CLEAR_SHAKES, 0, CLEAR_FRAMES, 0, CLEAR_FRAMES);
        lut_group(&l[56],  CLEAR_SHAKES, 0, CLEAR_FRAMES, 0, CLEAR_FRAMES);
        lut_group(&l[112], CLEAR_SHAKES, 1, CLEAR_FRAMES, 2, CLEAR_FRAMES);     /* LUTW: VSH1, VSL ... */
        lut_group(&l[168], CLEAR_SHAKES, 1, CLEAR_FRAMES, 2, CLEAR_FRAMES);
        lut_group(&l[7],   1, 0, tp, 0, 0);
        lut_group(&l[63],  1, 0, tp, 0, 0);
        lut_group(&l[119], 1, 2, tp, 0, 0);                                     /* ... then white: VSL */
        lut_group(&l[175], 1, 1, tp, 0, 0);                                     /* or black: VSH1 */
    } else {
        lut_group(&l[0],   s_pulses, 0, tp, 0, 0);
        lut_group(&l[56],  s_pulses, 0, tp, 0, 0);  /* LUTR: hold (VSS) */
        lut_group(&l[112], s_pulses, 2, tp, 0, 0);  /* LUTW: VSL */
        lut_group(&l[168], s_pulses, 1, tp, 0, 0);  /* LUTB: VSH1 */
    }
    l[224] = 0x22;                              /* 50 Hz */
    if (first) {
        ecmd(0x22); edata(0xB1);                /* the panel's own waveform first (starts the analog stage) ... */
        ecmd(0x20);
        epd_wait(3000, false);
    }
    ecmd(0x32);                                 /* ... then ours */
    for (int i = 0; i < 227; i++) edata(l[i]);
    ecmd(0x3F); edata(0x22);
    ecmd(0x03); edata(EPD_FAST_VGH);
    ecmd(0x04); edata(0x41); edata(0xA8); edata(0x32);
    ecmd(0x2C); edata(0x36);
    epd_wait(2000, false);
}

static bool epd_init(bool load_lut)
{
    PIN_setConfig(s_pins, PIN_BM_INPUT_MODE, PIN_EPD_BUSY | PIN_INPUT_EN | PIN_NOPULL);
    PIN_setOutputValue(s_pins, PIN_EPD_RST, 0);
    hal_delay_ms(10);
    PIN_setOutputValue(s_pins, PIN_EPD_RST, 1);
    hal_delay_ms(10);
    spi_begin();
    if (!epd_wait(1000, false)) { LOG("epd: busy after reset\n"); }
    ecmd(0x12);                         /* SW reset */
    hal_delay_ms(10);
    if (!epd_wait(1000, false)) { LOG("epd: busy after swreset\n"); spi_end(); return false; }
    {
        uint16_t gn = g_band_n ? g_band_n : EPD_GATES, gs = g_band_n ? g_band_start : 0;
        ecmd(0x01);                     /* driver output: gate lines scanned (all 384, or a band for a partial update) */
        edata((gn - 1) & 0xFF); edata((gn - 1) >> 8); edata(0x00);
        if (g_band_n) { ecmd(0x0F); edata(gs & 0xFF); edata(gs >> 8); }   /* gate scan start position */
        ecmd(0x11); edata(0x03);        /* X+, Y+ */
        ecmd(0x44); edata(0x00); edata(EPD_SOURCES / 8 - 1);
        ecmd(0x45); edata(gs & 0xFF); edata(gs >> 8);
        edata((gs + gn - 1) & 0xFF); edata((gs + gn - 1) >> 8);
    }
    ecmd(0x3C); edata(0x05);            /* border: follow LUT, white */
    ecmd(0x18); edata(0x80);            /* internal temperature sensor */
    /* gentle booster soft-start: phases 1/2 at strength 2 start reliably on aged cells, phase 3 0x8F caps the
     * current at ~4 mA on full refreshes so a weak cell does not trip the panel's booster lockout. Partial
     * updates run +/-20 V gate drive and need more (EPD_FAST_0C3), or the gate rails droop below +/-15 V */
    ecmd(0x0C); edata(0x8B); edata(0x9C); edata(s_fast_mode ? EPD_FAST_0C3 : 0x8F); edata(0x3F);
    if (load_lut) {
        if (s_fast_mode) {
            epd_fast_lut(true);
        } else {
            /* load temperature-matched OTP LUT (clock only, no booster), then lower gate drive VGH */
            ecmd(0x22); edata(0xB1);
            ecmd(0x20);
            hal_delay_ms(5);
            epd_wait(3000, false);
            ecmd(0x03); edata(EPD_VGH);
        }
    }
    return true;
}

/* several steps in one panel power-up: cont = the panel is still set up from the step before (only the table is
 * loaded, no settle time), more = leave it awake for the next one */
static bool s_cont, s_more;
void epd_chain(bool cont, bool more) { s_cont = cont; s_more = more; }

bool epd_begin(void)
{
    if (!s_cont) return epd_init(true);
    epd_fast_lut(false);
    return true;
}

void epd_plane_start(uint8_t ram_cmd)
{
    ecmd(0x4E); edata(0x00);
    ecmd(0x4F); edata(g_band_n ? (g_band_start & 0xFF) : 0x00); edata(g_band_n ? (g_band_start >> 8) : 0x00);
    ecmd(ram_cmd);
}

void epd_plane_data(const uint8_t *buf, uint32_t len, bool invert)
{
    uint8_t x = invert ? 0xFF : 0x00;
    edc(true);
    ecs(true);
    while (len--) spi_xfer(*buf++ ^ x);
    ecs(false);
}

void epd_plane_fill(uint8_t v, uint32_t len)
{
    edc(true);
    ecs(true);
    while (len--) spi_xfer(v);
    ecs(false);
}

/* ---- "refresh in progress" marker in SPI flash -------------------------
 * One 4 KB sector after the image slots (0x50000), append-only 4-byte
 * records {start, end, tries, kind}; every field starts as 0xFF and is only
 * programmed (1 -> 0) so a refresh costs two small page programs and the
 * sector is erased once per 1024 refreshes. A record with start == 0x00 and
 * end == 0xFF means the tag died between the 0x20 activation and BUSY low
 * (brownout): the screen is half drawn but the AP thinks it is shown. */
#define MARK_ADDR   0x50000UL
#define MARK_RECS   (FLASH_SECTOR / 4)

static uint8_t s_epd_kind;
void epd_mark_kind(uint8_t k) { s_epd_kind = k; }

/* index of the last used record, or -1 */
static int mark_last(void)
{
    uint8_t buf[64];
    int n = 0;
    for (uint32_t off = 0; off < FLASH_SECTOR; off += sizeof(buf)) {
        flash_read(MARK_ADDR + off, buf, sizeof(buf));
        for (uint32_t i = 0; i < sizeof(buf); i += 4) {
            if (buf[i] == 0xFF) return n - 1;
            n++;
        }
    }
    return n - 1;
}

bool epd_mark_pending(epd_mark_t *m)
{
    int k = mark_last();
    if (k < 0) return false;
    flash_read(MARK_ADDR + (uint32_t)k * 4, m, 4);
    bool p = m->start == 0x00 && m->end == 0xFF;
    flash_sleep();
    return p;
}

uint8_t epd_mark_tries(const epd_mark_t *m)
{
    uint8_t n = 0;
    for (uint8_t b = (uint8_t)~m->tries; b; b >>= 1) n += b & 1;
    return n;
}

static void mark_begin(void)
{
    epd_mark_t m;
    int k = mark_last();
    if (k >= 0) {
        flash_read(MARK_ADDR + (uint32_t)k * 4, &m, 4);
        if (m.start == 0x00 && m.end == 0xFF) { flash_sleep(); return; }   /* recovery redraw */
    }
    if (k + 1 >= (int)MARK_RECS) { flash_erase(MARK_ADDR, FLASH_SECTOR); k = -1; }
    m.start = 0x00; m.end = 0xFF; m.tries = 0xFF; m.kind = s_epd_kind;
    flash_write(MARK_ADDR + (uint32_t)(k + 1) * 4, &m, 4);
    flash_sleep();
}

void epd_mark_end(void)
{
    epd_mark_t m;
    int k = mark_last();
    if (k >= 0) {
        flash_read(MARK_ADDR + (uint32_t)k * 4, &m, 4);
        if (m.start == 0x00 && m.end == 0xFF) {
            uint8_t z = 0x00;
            flash_write(MARK_ADDR + (uint32_t)k * 4 + 1, &z, 1);
        }
    }
    flash_sleep();
}

void epd_mark_try(void)
{
    epd_mark_t m;
    int k = mark_last();
    if (k < 0) { flash_sleep(); return; }
    flash_read(MARK_ADDR + (uint32_t)k * 4, &m, 4);
    uint8_t t = (uint8_t)(m.tries << 1);
    flash_write(MARK_ADDR + (uint32_t)k * 4 + 2, &t, 1);
    flash_sleep();
}

/* ---- persistent refresh log (INTERNAL flash) ----------------------------
 * Sector 0x1E000 of the CC1310 flash (nothing of the image lives there, the
 * CCFG page 0x1F000 is untouched), readable over the debug port. 512 records of 8 bytes, append-only, every
 * record is programmed exactly once (flash ECC); the sector is erased when
 * full. Two records per refresh, same seq u16 in both:
 *   start (before the refresh): seq | rc(low nibble)+kind(high nibble) | 0xA5 | ff ff ff ff
 *   end   (after the refresh):  seq | flags | 0x5A | min VBAT mV u16 | duration ms u16
 * flags are active low: bit0 BUSY timeout, bit1 redo, bit2 recovery redraw.
 * A start without an end = the tag died or was reset inside the refresh.
 * seq 0xFFFF = empty slot. Errors are ignored: the log never holds up or
 * fails a refresh. A reflash of the whole image wipes it. */
#define LOG_ADDR   0x1E000UL
#define LOG_RECS   (FLASH_SECTOR / 8)

/* ---- persistent settings (INTERNAL flash) -------------------------------
 * Page 0x1D000 (above the app image: the linker script stops the image at 0x1C000, the OTA updater only
 * rewrites 0 .. image length). Append-only 4-byte records, each programmed once; the last valid record of a
 * kind wins, an erased page means all defaults (flags 0, nothing reported):
 *   0xC5 | flags | ~flags | 0x5A        settings bits (CFG_REFLOG, CFG_EXC, CFG_REDRAW)
 *   0xC6 | seq lo | seq hi | 0x5A       newest exception seq already sent to the AP (return data)
 * When the page is full it is erased and both current values are written again. Nothing is written when the
 * supply is below CFG_MIN_MV (a sagging cell must not interrupt a flash write). */
#define CFG_ADDR   0x1D000UL
#define CFG_RECS   (FLASH_SECTOR / 4)
#ifndef CFG_MIN_MV
#define CFG_MIN_MV 2700
#endif

static int s_cfg_next = -1;       /* index of the next free record, -1 = not scanned */
static uint8_t s_cfg_flags;
static uint16_t s_exc_reported;

static void cfg_scan(void)
{
    const uint8_t *p = (const uint8_t *)CFG_ADDR;
    s_cfg_flags = 0;
    s_exc_reported = 0;
    s_cfg_next = CFG_RECS;
    for (uint32_t i = 0; i < CFG_RECS; i++) {
        const uint8_t *r = p + i * 4;
        if (r[0] == 0xFF && r[1] == 0xFF && r[2] == 0xFF && r[3] == 0xFF) { s_cfg_next = (int)i; break; }
        if (r[3] != 0x5A) continue;
        if (r[0] == 0xC5 && (uint8_t)~r[1] == r[2]) s_cfg_flags = r[1];
        else if (r[0] == 0xC6) s_exc_reported = (uint16_t)(r[1] | (r[2] << 8));
    }
#ifdef EPD_REFLOG
    s_cfg_flags |= CFG_REFLOG;
#endif
}

uint8_t cfg_get(void)
{
    if (s_cfg_next == -1) cfg_scan();
    return s_cfg_flags;
}

static bool cfg_prog(uint32_t idx, uint8_t b0, uint8_t b1, uint8_t b2)
{
    uint8_t buf[4] = { b0, b1, b2, 0x5A };
    uintptr_t key = HwiP_disable();
    uint32_t r = FlashProgram(buf, CFG_ADDR + idx * 4, 4);
    HwiP_restore(key);
    return r == FAPI_STATUS_SUCCESS;
}

/* append one record (b0 = kind); erases and rewrites the current state first when the page is full */
static bool cfg_append(uint8_t b0, uint8_t b1, uint8_t b2)
{
    if (hal_battery_mv() < CFG_MIN_MV) return false;
    if (s_cfg_next >= (int)CFG_RECS - 2) {
        uintptr_t key = HwiP_disable();
        uint32_t r = FlashSectorErase(CFG_ADDR);
        HwiP_restore(key);
        if (r != FAPI_STATUS_SUCCESS) { s_cfg_next = -1; return false; }
        s_cfg_next = 0;
        uint8_t f = s_cfg_flags;
#ifdef EPD_REFLOG
        f &= (uint8_t)~CFG_REFLOG;
#endif
        if (!cfg_prog(0, 0xC5, f, (uint8_t)~f) || !cfg_prog(1, 0xC6, (uint8_t)s_exc_reported, (uint8_t)(s_exc_reported >> 8))) { s_cfg_next = -1; return false; }
        s_cfg_next = 2;
    }
    if (!cfg_prog((uint32_t)s_cfg_next, b0, b1, b2)) { s_cfg_next = -1; return false; }
    s_cfg_next++;
    return true;
}

bool cfg_put(uint8_t mask, uint8_t val)
{
    uint8_t cur = cfg_get();
    uint8_t want = (uint8_t)((cur & ~mask) | (val & mask));
    if (want == cur) return true;
    uint8_t stored = want;
#ifdef EPD_REFLOG
    stored &= (uint8_t)~CFG_REFLOG;
#endif
    if (!cfg_append(0xC5, stored, (uint8_t)~stored)) return false;
    s_cfg_flags = want;
    return true;
}

bool cfg_set(uint8_t mask, bool on) { return cfg_put(mask, on ? mask : 0); }

uint16_t exc_reported(void) { cfg_get(); return s_exc_reported; }

bool exc_set_reported(uint16_t seq)
{
    cfg_get();
    if (seq == s_exc_reported) return true;
    if (!cfg_append(0xC6, (uint8_t)seq, (uint8_t)(seq >> 8))) return false;
    s_exc_reported = seq;
    return true;
}

/* ---- exception list (INTERNAL flash) -------------------------------------
 * Page 0x1C000: 256 records of 16 bytes, append-only, each programmed once, written ONLY on an anomaly (a
 * healthy refresh costs nothing) and only while CFG_EXC is on (default off: no RAM, flash or radio use at all). An anomaly is first kept in RAM (exc_note) and written to flash at the
 * next safe moment (exc_commit, supply >= EXC_MIN_MV), so a sagging cell never has to survive a flash write.
 *   [0] 0xE7  [1..2] seq  [3] kind (EXC_*)  [4] reset cause  [5] path (fast mode | text<<2)
 *   [6..7] min VBAT mV during that refresh  [8..9] refresh ms  [10] temp C  [11] VBAT now / 16
 *   [12] tries (redo / retry number)  [13..14] refreshes since boot  [15] xor of [0..14] ^ 0x5A
 * The newest EXC_SHOW records are what the AP gets as return data (proto.c). A full page is erased. */
#define EXC_ADDR   0x1C000UL
#define EXC_RECS   (FLASH_SECTOR / 16)
#define EXC_PEND   8
#ifndef EXC_MIN_MV
#define EXC_MIN_MV 2700
#endif

static int s_exc_next = -1;       /* next free record, -1 = not scanned */
static uint16_t s_exc_seq;        /* seq of the newest exception (flash or RAM) */
static uint8_t s_exc_pn;
static exc_rec_t s_exc_pend[EXC_PEND];
static uint16_t s_min_seen = 0xFFFF;

uint16_t epd_min_seen(void) { return s_min_seen; }

static uint8_t exc_sum(const uint8_t *r)
{
    uint8_t x = 0x5A;
    for (int i = 0; i < 15; i++) x ^= r[i];
    return x;
}

static void exc_pack(const exc_rec_t *e, uint8_t r[16])
{
    r[0] = 0xE7; r[1] = (uint8_t)e->seq; r[2] = (uint8_t)(e->seq >> 8); r[3] = e->kind; r[4] = e->rc; r[5] = e->path;
    r[6] = (uint8_t)e->min_mv; r[7] = (uint8_t)(e->min_mv >> 8); r[8] = (uint8_t)e->dur_ms; r[9] = (uint8_t)(e->dur_ms >> 8);
    r[10] = (uint8_t)e->temp; r[11] = e->vbat16; r[12] = e->tries; r[13] = (uint8_t)e->refreshes; r[14] = (uint8_t)(e->refreshes >> 8);
    r[15] = exc_sum(r);
}

static bool exc_unpack(const uint8_t *r, exc_rec_t *e)
{
    if (r[0] != 0xE7 || r[15] != exc_sum(r)) return false;
    e->seq = (uint16_t)(r[1] | (r[2] << 8)); e->kind = r[3]; e->rc = r[4]; e->path = r[5];
    e->min_mv = (uint16_t)(r[6] | (r[7] << 8)); e->dur_ms = (uint16_t)(r[8] | (r[9] << 8));
    e->temp = (int8_t)r[10]; e->vbat16 = r[11]; e->tries = r[12]; e->refreshes = (uint16_t)(r[13] | (r[14] << 8));
    return true;
}

static void exc_scan(void)
{
    const uint8_t *p = (const uint8_t *)EXC_ADDR;
    s_exc_next = EXC_RECS;
    s_exc_seq = 0;
    for (uint32_t i = 0; i < EXC_RECS; i++) {
        bool blank = true;
        for (int k = 0; k < 16; k++) if (p[i * 16 + k] != 0xFF) { blank = false; break; }
        if (blank) { s_exc_next = (int)i; break; }
        exc_rec_t e;
        if (exc_unpack(p + i * 16, &e)) s_exc_seq = e.seq;
    }
}

void exc_note(uint8_t kind, uint8_t tries)
{
    if (!(cfg_get() & CFG_EXC)) return;                  /* diagnostics off (default): zero cost */
    if (s_exc_next == -1) exc_scan();
    if (s_exc_pn == EXC_PEND) {                          /* full: drop the oldest */
        for (int i = 1; i < EXC_PEND; i++) s_exc_pend[i - 1] = s_exc_pend[i];
        s_exc_pn--;
    }
    exc_rec_t *e = &s_exc_pend[s_exc_pn++];
    e->seq = ++s_exc_seq;
    if (!s_exc_seq) e->seq = s_exc_seq = 1;
    e->kind = kind;
    e->rc = (uint8_t)(s_resetCause & 0x0F);
    e->path = (uint8_t)(s_fast_mode | (s_epd_kind == 2 ? 4 : 0));
    e->min_mv = g_epd_min_mv;
    e->dur_ms = g_epd_last_ms;
    e->temp = hal_temperature_c();
    e->vbat16 = (uint8_t)(hal_battery_mv() >> 4);
    e->tries = tries;
    e->refreshes = g_epd_refresh_cnt;
}

/* write the RAM list to flash; only with a healthy supply, otherwise it stays in RAM for the next call */
void exc_commit(void)
{
    if (!s_exc_pn || hal_battery_mv() < EXC_MIN_MV) return;
    if (s_exc_next == -1) exc_scan();
    while (s_exc_pn) {
        if (s_exc_next >= (int)EXC_RECS) {
            uintptr_t key = HwiP_disable();
            uint32_t r = FlashSectorErase(EXC_ADDR);
            HwiP_restore(key);
            if (r != FAPI_STATUS_SUCCESS) return;
            s_exc_next = 0;
        }
        uint8_t buf[16];
        exc_pack(&s_exc_pend[0], buf);
        uintptr_t key = HwiP_disable();
        uint32_t r = FlashProgram(buf, EXC_ADDR + (uint32_t)s_exc_next * 16, 16);
        HwiP_restore(key);
        if (r != FAPI_STATUS_SUCCESS) return;
        s_exc_next++;
        for (int i = 1; i < s_exc_pn; i++) s_exc_pend[i - 1] = s_exc_pend[i];
        s_exc_pn--;
    }
}

uint16_t exc_total(void)
{
    if (s_exc_next == -1) exc_scan();
    return s_exc_seq;
}

/* the newest up-to-max exceptions, newest first (flash and not yet committed RAM entries) */
uint8_t exc_get(exc_rec_t *out, uint8_t max)
{
    if (s_exc_next == -1) exc_scan();
    uint8_t n = 0;
    for (int i = s_exc_pn - 1; i >= 0 && n < max; i--) out[n++] = s_exc_pend[i];
    const uint8_t *p = (const uint8_t *)EXC_ADDR;
    for (int i = s_exc_next - 1; i >= 0 && n < max; i--) {
        exc_rec_t e;
        if (exc_unpack(p + (uint32_t)i * 16, &e)) out[n++] = e;
    }
    return n;
}

static int s_log_next = -1;       /* index of the next free record, -1 = not scanned */
static uint16_t s_log_seq;        /* seq of the last record written */
static uint8_t s_log_notes, s_log_used;
static bool s_log_open;           /* a start record is waiting for its end */

void epd_log_note(uint8_t f) { s_log_notes |= f; }

static bool ilog_prog(uint32_t idx, const uint8_t rec[8])
{
    uint8_t buf[8];
    memcpy(buf, rec, 8);
    uintptr_t key = HwiP_disable();
    uint32_t r = FlashProgram(buf, LOG_ADDR + idx * 8, 8);
    HwiP_restore(key);
    return r == FAPI_STATUS_SUCCESS;
}

static bool ilog_erase(void)
{
    uintptr_t key = HwiP_disable();
    uint32_t r = FlashSectorErase(LOG_ADDR);
    HwiP_restore(key);
    return r == FAPI_STATUS_SUCCESS;
}

static void log_scan(void)
{
    const uint8_t *p = (const uint8_t *)LOG_ADDR;
    s_log_next = LOG_RECS;
    s_log_seq = 0;
    for (uint32_t i = 0; i < LOG_RECS; i++) {
        uint16_t seq = (uint16_t)(p[i * 8] | (p[i * 8 + 1] << 8));
        if (seq == 0xFFFF) { s_log_next = (int)i; return; }
        s_log_seq = seq;
    }
}

static void epd_log_begin(void)
{
    s_log_open = false;
    if (!(cfg_get() & CFG_REFLOG)) return;      /* log off (default): no flash writes for it */
    if (s_log_next == -1) log_scan();
    if (s_log_next < 0) return;
    if (s_log_next > (int)LOG_RECS - 2) {               /* need room for start + end */
        if (!ilog_erase()) { s_log_next = -2; return; }
        s_log_next = 0;
    }
    s_log_used = s_log_notes; s_log_notes = 0;
    uint16_t seq = (uint16_t)(s_log_seq + 1);
    if (seq == 0xFFFF) seq = 0;
    uint8_t r[8] = { (uint8_t)seq, (uint8_t)(seq >> 8),
                     (uint8_t)((s_resetCause & 0x0F) | (s_epd_kind << 4)), 0xA5,
                     0xFF, 0xFF, 0xFF, 0xFF };
    if (ilog_prog((uint32_t)s_log_next, r)) {
        s_log_next++;
        s_log_seq = seq;
        s_log_open = true;
    } else {
        s_log_next = -2;                                 /* flash problem: stop logging */
    }
}

static void epd_log_end(bool ok, uint16_t min_mv, uint16_t ms)
{
    if (s_log_open && s_log_next >= 0 && s_log_next < (int)LOG_RECS) {
        uint8_t f = 0xFF;
        if (!ok) f &= (uint8_t)~0x01;                   /* bit0: BUSY timeout */
        f &= (uint8_t)~(s_log_used & (LOGF_REDO | LOGF_RECOVERED));
        uint8_t r[8] = { (uint8_t)s_log_seq, (uint8_t)(s_log_seq >> 8), f, 0x5A,
                         (uint8_t)min_mv, (uint8_t)(min_mv >> 8), (uint8_t)ms, (uint8_t)(ms >> 8) };
        if (ilog_prog((uint32_t)s_log_next, r)) s_log_next++;
        else s_log_next = -2;
    }
    s_log_open = false;
}

/* a healthy full refresh is 15-28 s (image, cold); the watchdog is kicked while waiting.
 * The waveform must never be aborted by our own timeout while the panel is still driving it: an aborted
 * waveform leaves a half-drawn, faded picture. The limit grows when it is cold (the panel is slower then):
 * 60 s from 20 C up, +4 s per degree below, at most 90 s. A really stuck panel still ends in the hard-failure path. */
#ifndef EPD_BUSY_MAX_MS
#define EPD_BUSY_MAX_MS 60000
#endif
#ifndef EPD_BUSY_COLD_MS_PER_C
#define EPD_BUSY_COLD_MS_PER_C 4000
#endif
#ifndef EPD_BUSY_ABS_MAX_MS
#define EPD_BUSY_ABS_MAX_MS 90000
#endif
static uint32_t epd_busy_cap_ms(void)
{
    int t = hal_temperature_c();
    uint32_t cap = EPD_BUSY_MAX_MS;
    if (t < 20) cap += (uint32_t)(20 - t) * EPD_BUSY_COLD_MS_PER_C;
    return cap > EPD_BUSY_ABS_MAX_MS ? EPD_BUSY_ABS_MAX_MS : cap;
}
static volatile uint32_t s_busy_ms;            /* BUSY time of the last refresh, ms (without the settle time) */
uint8_t epd_last_busy_q(void) { uint32_t q = s_busy_ms / 250u; return q > 255u ? 255u : (uint8_t)q; }
uint8_t epd_last_min_vbat16(void) { return g_epd_min_mv == 0xFFFF ? 0xFF : (uint8_t)(g_epd_min_mv >> 4); }

#ifndef EPD_SETTLE_MS
#define EPD_SETTLE_MS 3000
#endif

void epd_stats_reset(void) { g_epd_min_mv = 0xFFFF; }

bool epd_refresh_and_sleep(void)
{
    uint32_t t0 = hal_millis();
    /* settle: flash and radio just ran; let the supply recover and give the
     * CPU a standby stretch (SPI released, otherwise SB_DISALLOW is held) */
    flash_sleep();
    if (!s_cont) {
        spi_end();
        hal_delay_ms(EPD_SETTLE_MS);
        spi_begin();
    }
    epd_sample_vbat();
    g_epd_refresh_cnt++;
    mark_begin();                       /* flash marker: died from here on = half-drawn screen */
    epd_log_begin();
    ecmd(0x22); edata(0xC7);            /* clock+analog on, display with loaded LUT + VGH, off */
    ecmd(0x20);
    hal_delay_ms(5);
    uint32_t tb = hal_millis();
    bool ok = epd_wait(epd_busy_cap_ms(), true);
    s_busy_ms = hal_millis() - tb;
    epd_mark_end();
    epd_sample_vbat();
    { uint32_t ms = hal_millis() - t0; g_epd_last_ms = ms > 65535u ? 65535 : (uint16_t)ms; }   /* saturate, do not wrap */
    epd_log_end(ok, g_epd_min_mv, g_epd_last_ms);
    if (g_epd_min_mv < s_min_seen) s_min_seen = g_epd_min_mv;
    if (!ok) exc_note(EXC_BUSY_TIMEOUT, 0);
    else if (g_epd_min_mv < EPD_MIN_VBAT_MV) exc_note(EXC_WEAK_SUPPLY, 0);
    if (!ok) {
        g_epd_fail_cnt++;
        /* BUSY stuck high: the controller ignores commands, so the deep-sleep
         * command below would not stop it and the panel could stay driven
         * from the weak cell. A hardware reset aborts the waveform. */
        spi_end();
        PIN_setOutputValue(s_pins, PIN_EPD_RST, 0);
        hal_delay_ms(10);
        PIN_setOutputValue(s_pins, PIN_EPD_RST, 1);
        hal_delay_ms(10);
        spi_begin();
        epd_wait(1000, false);
    }
    LOG("epd: refresh %s in %u ms, min %u mV\n", ok ? "done" : "TIMEOUT", hal_millis() - t0, g_epd_min_mv);
    if (ok && s_more) return true;      /* the next step follows: stay set up */
    s_more = false;
    ecmd(0x10); edata(0x01);            /* deep sleep mode 1 (RAM kept) */
    spi_end();
    PIN_setConfig(s_pins, PIN_BM_INPUT_MODE, PIN_EPD_BUSY | PIN_INPUT_DIS | PIN_NOPULL);
    PIN_setOutputValue(s_pins, PIN_EPD_DC, 0);
    return ok;
}

/* put an EPD that was never initialised since power-up into deep sleep
 * without refreshing it (its idle current is ~60 uA until then) */
void epd_park(void)
{
    if (!epd_init(false)) return;
    ecmd(0x10); edata(0x01);            /* deep sleep mode 1 (RAM kept) */
    spi_end();
    PIN_setConfig(s_pins, PIN_BM_INPUT_MODE, PIN_EPD_BUSY | PIN_INPUT_DIS | PIN_NOPULL);
    PIN_setOutputValue(s_pins, PIN_EPD_DC, 0);
}
