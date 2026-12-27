/*
 * CCFG for the Solum M3 2.9" tag. Matches the stock CCFG for the fields that matter:
 *  - ROM bootloader enabled, backdoor on DIO11 active low (as stock)
 *  - CPU DAP / TEST TAP enabled (debug stays open)
 *  - chip and bank erase allowed (SDK defaults)
 * Everything else uses the SDK defaults (checked against stock after build).
 */
#define SET_CCFG_BL_CONFIG_BOOTLOADER_ENABLE   0xC5
#define SET_CCFG_BL_CONFIG_BL_LEVEL            0x0
#define SET_CCFG_BL_CONFIG_BL_PIN_NUMBER       0x0B
#define SET_CCFG_BL_CONFIG_BL_ENABLE           0xC5

/* stock uses the 2.0 V VDDS brown-out level (MODE_CONF 0xF2BFFF3A) */
#define SET_CCFG_MODE_CONF_VDDS_BOD_LEVEL      0x0

#include <ti/devices/cc13x0/startup_files/ccfg.c>
