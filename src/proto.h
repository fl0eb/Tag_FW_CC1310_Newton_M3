#ifndef PROTO_H
#define PROTO_H

#include <stdint.h>
#include <stdbool.h>
#include "oepl-proto.h"
#include "oepl-definitions.h"

/* tag identity */
#ifndef HW_TYPE
#define HW_TYPE      0x33        /* SOLUM_M3_BWR_29, shared with the nRF52811 tag (see README) */
#endif
#ifndef FW_VERSION
#define FW_VERSION   0x0101        /* 1.1; release tags: v1, v1.1, ... */
#endif
/* Solum M3 specific tag commands (DATATYPE_COMMAND_DATA, dataTypeArgument). Not in the stock OEPL list, which ends
 * at CMD_SET_DEFAULT_SN 0x40; an AP needs a matching "tag_cmd" name to send them (see README). */
#define CMD_REFLOG_OFF 0x50             /* refresh log off, persisted in internal flash page 0x1D000 */
#define CMD_REFLOG_ON  0x51             /* refresh log on, persisted; read over the debug port */
#define CAPABILITIES (CAPABILITY_HAS_WAKE_BUTTON | CAPABILITY_HAS_LED)

extern uint8_t  proto_mac[8];           /* LSB first, as sent on air */
extern uint8_t  proto_ap_mac[8];
extern int8_t   proto_ap_rssi;
extern uint8_t  proto_ap_lqi;

/* standard OEPL power-saving constants (CC13xx common/powermgt.h, which
 * keeps the zbs243/nRF values except for the sub-GHz RX windows) */
#define INTERVAL_BASE             40      /* s, check-in interval at 1 attempt */
#define INTERVAL_AT_MAX_ATTEMPTS  600     /* s, at DATA_REQ_MAX_ATTEMPTS */
#define DATA_REQ_RX_WINDOW_SIZE   200     /* ms per AvailDataReq (sub-GHz) */
#define DATA_REQ_MAX_ATTEMPTS     14
#define POWER_SAVING_SMOOTHING    8
#define INTERVAL_1_TIME           3600UL  /* AP scan: hourly ... */
#define INTERVAL_1_ATTEMPTS       24      /* ... for a day */
#define INTERVAL_2_TIME           7200UL  /* then every 2 h ... */
#define INTERVAL_2_ATTEMPTS       12      /* ... for another day */
#define INTERVAL_3_TIME           86400UL /* then daily */
extern uint8_t proto_last_attempt;      /* dataReqLastAttempt */

void proto_init(void);
/* ping one channel; true if an AP answered (radio left open on that channel) */
bool proto_ping(uint8_t channel);
/* scan all sub-GHz channels, pick the best; leaves the radio closed */
uint8_t proto_scan(uint8_t rounds);

typedef struct {
    uint8_t  wakeup_reason;
    uint16_t battery_mv;
    int8_t   temperature;
} checkin_t;

/* one AvailDataReq exchange on the given channel; fills *info on success */
bool proto_checkin(uint8_t channel, const checkin_t *ci, struct AvailDataInfo *info);
/* handle the AvailDataInfo (download, store, draw, commands);
 * returns false if a transfer failed and should be retried soon */
bool proto_process(const struct AvailDataInfo *info, bool may_draw);
/* send unreported exceptions to the AP as standard tag return data (radio closed before and after) */
void proto_report_exceptions(uint8_t channel);
/* redraw bookkeeping (main.c): a draw of the stored image succeeded or was not confirmed good */
void redraw_note(bool ok, bool new_image);

/* image store in the SPI flash */
bool img_draw_latest(void);
/* a text screen (boot, no AP) was drawn over the stored image */
void img_screen_replaced(void);
/* draw the stored custom image (CUSTOM_IMAGE_BUTTON1, ...); false if none */
bool img_draw_special(uint8_t special);
void img_erase_all(void);

/* set by proto_process when the AP asked for something */
extern bool proto_req_reboot;
extern bool proto_req_scan;

#endif
