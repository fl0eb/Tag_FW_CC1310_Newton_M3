/* RAM-resident firmware updater for the Solum M3 CC1310 tag.
 *
 * The app copies this blob to SRAM and jumps to it when a firmware image has been
 * received into the SPI flash staging area and passed MD5 + sanity checks. The code
 * runs entirely from RAM so it can erase and rewrite the flash pages the app runs from.
 *
 * Args (written by the app at ARGS): [0] SPI source address, [1] length in bytes (multiple of 4),
 * [2] CRC32 of the image (checked here again before the first erase), [3] result (out).
 * Result codes: 0x600D0000 ok, 0xBAD00001 bad args, 0xBAD00002 SPI flash id, 0xBAD00003 CRC of staged copy,
 * 0xBAD00004 flash erase/program error, 0xBAD00005 verify after write. Only codes 1..3 leave the old code untouched.
 * The app only accepts images up to 0x1C000, so the pages above (diagnostics, settings, CCFG) stay.
 */
#include <stdint.h>
#include <driverlib/prcm.h>
#include <driverlib/ioc.h>
#include <driverlib/gpio.h>
#include <driverlib/ssi.h>
#include <driverlib/flash.h>
#include <driverlib/watchdog.h>
#include <driverlib/vims.h>
#include <driverlib/sys_ctrl.h>
#include <inc/hw_memmap.h>

#define ARGS ((volatile uint32_t *)0x20003F00)
#define CS_DIO 11
#define SECTOR 4096u
#define MAX_LEN 0x1D000u

static void delay(volatile uint32_t n) { while (n--) { } }
static inline void cs(int sel) { if (sel) GPIO_clearDio(CS_DIO); else GPIO_setDio(CS_DIO); }
static uint8_t xfer(uint8_t b) { uint32_t r; SSIDataPut(SSI0_BASE, b); SSIDataGet(SSI0_BASE, &r); return (uint8_t)r; }
static void kick(void) { WatchdogIntClear(); }

static void spi_read(uint32_t a, uint8_t *dst, uint32_t n)
{
    cs(1);
    xfer(0x03); xfer((uint8_t)(a >> 16)); xfer((uint8_t)(a >> 8)); xfer((uint8_t)a);
    while (n--) *dst++ = xfer(0xFF);
    cs(0);
}

static uint32_t crc32_upd(uint32_t c, const uint8_t *p, uint32_t n)
{
    while (n--) {
        c ^= *p++;
        for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (uint32_t)-(int32_t)(c & 1));
    }
    return c;
}

__attribute__((noreturn)) static void finish(uint32_t code)
{
    ARGS[3] = code;
    for (volatile uint32_t i = 0; i < 100000; i++) { }
    SysCtrlSystemReset();
    for (;;) { }
}

void __attribute__((section(".text.entry"))) fwupd_main(void)
{
    __asm volatile("cpsid i");
    kick();
    uint32_t src = ARGS[0], len = ARGS[1], crc = ARGS[2];
    if (len == 0 || len > MAX_LEN || (len & 3) || (src & 3)) finish(0xBAD00001);

    PRCMPowerDomainOn(PRCM_DOMAIN_PERIPH | PRCM_DOMAIN_SERIAL);
    while (PRCMPowerDomainStatus(PRCM_DOMAIN_PERIPH) != PRCM_DOMAIN_POWER_ON) { }
    while (PRCMPowerDomainStatus(PRCM_DOMAIN_SERIAL) != PRCM_DOMAIN_POWER_ON) { }
    PRCMPeripheralRunEnable(PRCM_PERIPH_SSI0);
    PRCMPeripheralSleepEnable(PRCM_PERIPH_SSI0);
    PRCMPeripheralDeepSleepEnable(PRCM_PERIPH_SSI0);
    PRCMPeripheralRunEnable(PRCM_PERIPH_GPIO);
    PRCMPeripheralSleepEnable(PRCM_PERIPH_GPIO);
    PRCMPeripheralDeepSleepEnable(PRCM_PERIPH_GPIO);
    PRCMLoadSet();
    delay(2000);
    while (!PRCMLoadGet()) { }
    delay(20000);

    IOCPinTypeGpioOutput(CS_DIO);
    GPIO_setDio(CS_DIO);
    IOCPortConfigureSet(IOID_8,  IOC_PORT_MCU_SSI0_RX,  IOC_STD_INPUT | IOC_IOPULL_UP);
    IOCPortConfigureSet(IOID_9,  IOC_PORT_MCU_SSI0_TX,  IOC_STD_OUTPUT);
    IOCPortConfigureSet(IOID_10, IOC_PORT_MCU_SSI0_CLK, IOC_STD_OUTPUT);
    SSIDisable(SSI0_BASE);
    SSIConfigSetExpClk(SSI0_BASE, 48000000u, SSI_FRF_MOTO_MODE_0, SSI_MODE_MASTER, 2000000u, 8);
    SSIEnable(SSI0_BASE);
    uint32_t dummy;
    while (SSIDataGetNonBlocking(SSI0_BASE, &dummy)) { }

    cs(1); xfer(0xAB); cs(0);
    delay(20000);
    cs(1); xfer(0x9F);
    uint32_t id = (uint32_t)xfer(0) << 16;
    id |= (uint32_t)xfer(0) << 8;
    id |= xfer(0);
    cs(0);
    if (id != 0xEF4014) finish(0xBAD00002);

    static uint32_t buf32[64];                      /* 256 bytes */
    uint8_t *buf = (uint8_t *)buf32;

    /* 1. the staged copy must match the CRC the app computed: nothing has been erased yet */
    uint32_t c = 0xFFFFFFFFu;
    for (uint32_t o = 0; o < len; o += 256) {
        uint32_t n = len - o > 256 ? 256 : len - o;
        spi_read(src + o, buf, n);
        c = crc32_upd(c, buf, n);
        kick();
    }
    if (~c != crc) finish(0xBAD00003);

    /* 2. rewrite the flash, sector by sector; the part past len stays as it is */
    for (uint32_t s = 0; s < len; s += SECTOR) {
        kick();
        if (FlashSectorErase(s) != FAPI_STATUS_SUCCESS) finish(0xBAD00004);
        for (uint32_t o = s; o < s + SECTOR && o < len; o += 256) {
            uint32_t n = len - o > 256 ? 256 : len - o;
            spi_read(src + o, buf, n);
            if (FlashProgram(buf, o, n) != FAPI_STATUS_SUCCESS) finish(0xBAD00004);
        }
    }

    /* 3. verify what is in flash against the staged copy (cache off: it may still hold the erased pages) */
    VIMSModeSet(VIMS_BASE, VIMS_MODE_DISABLED);
    while (VIMSModeGet(VIMS_BASE) != VIMS_MODE_DISABLED) { }
    VIMSLineBufDisable(VIMS_BASE);
    VIMSModeSet(VIMS_BASE, VIMS_MODE_OFF);
    while (VIMSModeGet(VIMS_BASE) != VIMS_MODE_OFF) { }
    for (uint32_t o = 0; o < len; o += 256) {
        uint32_t n = len - o > 256 ? 256 : len - o;
        spi_read(src + o, buf, n);
        const uint8_t *f = (const uint8_t *)o;
        for (uint32_t i = 0; i < n; i++) if (f[i] != buf[i]) { ARGS[4] = o + i; ARGS[5] = (uint32_t)f[i] | ((uint32_t)buf[i] << 8); finish(0xBAD00005); }
        kick();
    }
    cs(1); xfer(0xB9); cs(0);
    finish(0x600D0000);
}
