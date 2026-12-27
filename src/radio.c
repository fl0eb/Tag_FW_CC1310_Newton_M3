/*
 * OEPL sub-GHz radio for the CC1310: 2-GFSK 250 kbaud, 165 kHz deviation,
 * sync 0xD391D391, CC1101-compatible whitening and CRC (smartrf_settings.c).
 *
 * TX is chained to a repeating RX into a ring of data entries, so the
 * receiver is already listening when the AP answers and a burst of block
 * parts (up to 42 back to back) is not lost while the CPU copies data.
 */
#include <string.h>
#include "radio.h"
#include "hal.h"
#include "smartrf_settings.h"

#include <ti/drivers/rf/RF.h>
#include <ti/drivers/dpl/SemaphoreP.h>
#include <ti/drivers/dpl/ClockP.h>
#include DeviceFamily_constructPath(driverlib/rf_data_entry.h)
#include DeviceFamily_constructPath(driverlib/rf_prop_mailbox.h)

#define RX_ENTRIES      8
#define RX_ENTRY_DATA   (1 + RADIO_MAX_PAYLOAD + 1 + 2)  /* len, payload, rssi, pad */

typedef struct {
    rfc_dataEntryGeneral_t hdr;     /* hdr.data is the first data byte */
    uint8_t rest[RX_ENTRY_DATA - 1];
} __attribute__((aligned(4))) rx_entry_t;

static rx_entry_t s_rx[RX_ENTRIES];
static dataQueue_t s_queue;
static uint8_t s_rd;
static rfc_propRxOutput_t s_rxStats;

static RF_Object s_rfObj;
static RF_Handle s_rf;
static RF_CmdHandle s_cmd = RF_ALLOC_ERROR;
static SemaphoreP_Struct s_semStruct;
static SemaphoreP_Handle s_sem;

int8_t  radio_last_rssi;
uint8_t radio_last_lqi;
uint8_t radio_channel;
int32_t radio_freq_offset_hz = RADIO_FREQ_OFFSET_HZ;

/* CMD_FS frequency/fractFreq per channel (same table as the OEPL CC1310 code) */
static const uint16_t s_synth[12][2] = {
    {0x360, 0x0000}, {0x361, 0x01CD}, {0x362, 0x0367},   /* 100..102: 864.0 865.0 866.0 */
    {0x363, 0x0534}, {0x364, 0x0700}, {0x365, 0x08CD},   /* 103..105: 867.0 868.0 869.0 */
    {0x387, 0x0000}, {0x38B, 0x0700}, {0x38F, 0x0E00},   /* 200..202: 903.0 907.0 911.1 */
    {0x393, 0x1534}, {0x397, 0x1C34}, {0x39B, 0x2334},   /* 203..205: 915.1 919.1 923.1 */
};

bool radio_valid_channel(uint8_t ch)
{
    return (ch >= 100 && ch <= 105) || (ch >= 200 && ch <= 205);
}

static void queue_reset(void)
{
    for (int i = 0; i < RX_ENTRIES; i++) {
        s_rx[i].hdr.pNextEntry = (uint8_t *)&s_rx[(i + 1) % RX_ENTRIES];
        s_rx[i].hdr.status = DATA_ENTRY_PENDING;
        s_rx[i].hdr.config.type = DATA_ENTRY_TYPE_GEN;
        s_rx[i].hdr.config.lenSz = 0;
        s_rx[i].hdr.config.irqIntv = 0;
        s_rx[i].hdr.length = RX_ENTRY_DATA;
    }
    s_queue.pCurrEntry = (uint8_t *)&s_rx[0];
    s_queue.pLastEntry = NULL;          /* circular */
    s_rd = 0;
}

static void rf_cb(RF_Handle h, RF_CmdHandle ch, RF_EventMask e)
{
    (void)h; (void)ch;
    if (e & (RF_EventRxEntryDone | RF_EventLastCmdDone)) {
        SemaphoreP_post(s_sem);
    }
}

static void stop_cmd(void)
{
    if (s_rf && s_cmd >= 0) {
        RF_cancelCmd(s_rf, s_cmd, 0);   /* abort now */
        RF_pendCmd(s_rf, s_cmd, 0);
    }
    s_cmd = RF_ALLOC_ERROR;
}

bool radio_open(uint8_t ch)
{
    if (!radio_valid_channel(ch)) return false;
    if (!s_sem) s_sem = SemaphoreP_constructBinary(&s_semStruct, 0);
    radio_close();

    int i = ch >= 200 ? ch - 200 + 6 : ch - 100;
    /* optional frequency correction (crystal offset), in Hz */
    int64_t f = ((int64_t)s_synth[i][0] << 16) + s_synth[i][1] +
                ((int64_t)radio_freq_offset_hz * 65536) / 1000000;
    RF_cmdFs.frequency = (uint16_t)(f >> 16);
    RF_cmdFs.fractFreq = (uint16_t)(f & 0xFFFF);
    RF_cmdPropRadioDivSetup.centerFreq = s_synth[i][0];

    RF_Params p;
    RF_Params_init(&p);
    s_rf = RF_open(&s_rfObj, &RF_prop, (RF_RadioSetup *)&RF_cmdPropRadioDivSetup, &p);
    if (!s_rf) { LOG("RF_open failed\n"); return false; }

    RF_EventMask r = RF_runCmd(s_rf, (RF_Op *)&RF_cmdFs, RF_PriorityNormal, NULL, 0);
    if (!(r & RF_EventLastCmdDone) || RF_cmdFs.status != DONE_OK) {
        LOG("CMD_FS failed st=%x\n", RF_cmdFs.status);
        radio_close();
        return false;
    }

    /* RX: repeat forever into the ring, drop bad/ignored packets, keep length + RSSI */
    RF_cmdPropRx.pQueue = &s_queue;
    RF_cmdPropRx.pOutput = (uint8_t *)&s_rxStats;
    RF_cmdPropRx.maxPktLen = RADIO_MAX_PAYLOAD;
    RF_cmdPropRx.pktConf.bRepeatOk = 1;
    RF_cmdPropRx.pktConf.bRepeatNok = 1;
    RF_cmdPropRx.rxConf.bAutoFlushCrcErr = 1;
    RF_cmdPropRx.rxConf.bAutoFlushIgnored = 1;
    RF_cmdPropRx.rxConf.bIncludeHdr = 1;
    RF_cmdPropRx.rxConf.bIncludeCrc = 0;
    RF_cmdPropRx.rxConf.bAppendRssi = 1;
    RF_cmdPropRx.rxConf.bAppendStatus = 0;
    RF_cmdPropRx.rxConf.bAppendTimestamp = 0;
    RF_cmdPropRx.startTrigger.triggerType = TRIG_NOW;
    RF_cmdPropRx.endTrigger.triggerType = TRIG_NEVER;
    RF_cmdPropRx.condition.rule = COND_NEVER;
    RF_cmdPropRx.pNextOp = NULL;

    RF_cmdPropTx.startTrigger.triggerType = TRIG_NOW;
    RF_cmdPropTx.pktConf.bFsOff = 0;
    RF_cmdPropTx.condition.rule = COND_ALWAYS;   /* chain into RX */
    RF_cmdPropTx.pNextOp = (rfc_radioOp_t *)&RF_cmdPropRx;

    radio_channel = ch;
    return true;
}

bool radio_is_open(void)
{
    return s_rf != NULL;
}

void radio_close(void)
{
    if (!s_rf) return;
    stop_cmd();
    RF_close(s_rf);
    s_rf = NULL;
}

bool radio_txrx(const uint8_t *payload, uint8_t len)
{
    static uint8_t txbuf[RADIO_MAX_PAYLOAD];
    if (!s_rf || len > RADIO_MAX_PAYLOAD) return false;
    stop_cmd();
    queue_reset();
    SemaphoreP_pend(s_sem, 0);
    memcpy(txbuf, payload, len);
    RF_cmdPropTx.pPkt = txbuf;
    RF_cmdPropTx.pktLen = len;
    RF_cmdPropTx.status = IDLE;
    RF_cmdPropRx.status = IDLE;
    s_cmd = RF_postCmd(s_rf, (RF_Op *)&RF_cmdPropTx, RF_PriorityNormal, rf_cb,
                       RF_EventRxEntryDone | RF_EventLastCmdDone);
    if (s_cmd < 0) { LOG("RF_postCmd failed %d\n", s_cmd); return false; }
    return true;
}

uint8_t radio_rx(uint8_t *buf, uint32_t timeout_ms)
{
    uint32_t t0 = hal_millis();
    for (;;) {
        rx_entry_t *e = &s_rx[s_rd];
        if (e->hdr.status == DATA_ENTRY_FINISHED) {
            uint8_t *d = &e->hdr.data;
            uint8_t n = d[0];
            if (n > RADIO_MAX_PAYLOAD) n = 0;
            memcpy(buf, d + 1, n);
            radio_last_rssi = (int8_t)d[1 + n];
            int l = (255 * (radio_last_rssi + 90)) / 85;   /* -90..-5 dBm -> 0..255 */
            radio_last_lqi = l < 0 ? 0 : l > 255 ? 255 : (uint8_t)l;
            e->hdr.status = DATA_ENTRY_PENDING;
            s_rd = (s_rd + 1) % RX_ENTRIES;
            if (n) return n;
            continue;
        }
        uint32_t el = hal_millis() - t0;
        if (el >= timeout_ms || s_cmd < 0) return 0;
        SemaphoreP_pend(s_sem, ((timeout_ms - el) * 1000u) / ClockP_getSystemTickPeriod());
    }
}
