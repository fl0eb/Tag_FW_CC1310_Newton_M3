/*
 * OpenEPaperLink tag protocol (sub-GHz flavour), modelled on
 * common/syncedproto.c and the OEPL nRF/EFR32 tag firmware, with:
 *  - unicast frames filtered on our own MAC,
 *  - block data checked by sum16 before and after writing to SPI flash,
 *  - interrupted downloads resumed on the next check-in,
 *  - images stored in 16 rotating flash slots, header written last.
 */
#include <string.h>
#include "proto.h"
#include "md5.h"
#include "radio.h"
#include "hal.h"
#include "display.h"
#include "zimg.h"

#include DeviceFamily_constructPath(inc/hw_memmap.h)
#include DeviceFamily_constructPath(inc/hw_fcfg1.h)
#include DeviceFamily_constructPath(inc/hw_types.h)

uint8_t proto_mac[8];
uint8_t proto_ap_mac[8];
int8_t  proto_ap_rssi;
uint8_t proto_ap_lqi;
bool proto_req_reboot;
bool proto_req_scan;

static uint16_t s_ap_pan = PROTO_PAN_ID_SUBGHZ;
static uint8_t  s_seq;
static uint8_t  s_out[RADIO_MAX_PAYLOAD];
static uint8_t  s_in[RADIO_MAX_PAYLOAD];
static uint8_t  s_inLen;

#define HDR_N   sizeof(struct MacFrameNormal)   /* 21 */
#define HDR_B   sizeof(struct MacFrameBcast)    /* 17 */

/* ------------------------------------------------------------ helpers */
static uint8_t sum8(const void *p, uint16_t len)
{
    const uint8_t *b = p;
    uint8_t t = 0;
    for (uint16_t i = 1; i < len; i++) t += b[i];
    return t;
}
static void add_crc(void *p, uint16_t len) { ((uint8_t *)p)[0] = sum8(p, len); }
static bool crc_ok(const void *p, uint16_t len) { return ((const uint8_t *)p)[0] == sum8(p, len); }

/* Frame lengths match the other OEPL tags byte for byte: the AP checks some of
 * them (an AvailDataReq is only accepted at exactly 40 bytes as it sees it).
 * Ping carries 2 trailing pad bytes, everything else 3. */
static uint8_t pad_for(uint8_t type) { return (type == PKT_PING || type == PKT_TAG_RETURN_DATA) ? 2 : 3; }

static void send_bcast(uint8_t type, const void *body, uint8_t len)
{
    struct MacFrameBcast *f = (struct MacFrameBcast *)s_out;
    memset(s_out, 0, HDR_B + 1 + len + 3);
    f->fcs.frameType = FRAME_TYPE_DATA;
    f->fcs.ackReqd = 1;
    f->fcs.destAddrType = ADDR_MODE_SHORT;
    f->fcs.srcAddrType = ADDR_MODE_LONG;
    f->seq = s_seq++;
    f->dstPan = PROTO_PAN_ID_SUBGHZ;
    f->dstAddr = 0xFFFF;
    f->srcPan = PROTO_PAN_ID_SUBGHZ;
    memcpy(f->src, proto_mac, 8);
    s_out[HDR_B] = type;
    if (len) memcpy(&s_out[HDR_B + 1], body, len);
    radio_txrx(s_out, HDR_B + 1 + len + pad_for(type));
}

static uint8_t s_ch;   /* channel of the last check-in */
uint8_t proto_last_attempt;

static void send_unicast(uint8_t type, const void *body, uint8_t len)
{
    /* main closes the radio between check-in and processing (custom button
     * image draw); reopen it on the check-in channel for the transfer */
    if (!radio_is_open() && (!s_ch || !radio_open(s_ch))) { LOG("tx: radio closed\n"); return; }
    struct MacFrameNormal *f = (struct MacFrameNormal *)s_out;
    memset(s_out, 0, HDR_N + 1 + len + 3);
    f->fcs.frameType = FRAME_TYPE_DATA;
    f->fcs.panIdCompressed = 1;
    f->fcs.destAddrType = ADDR_MODE_LONG;
    f->fcs.srcAddrType = ADDR_MODE_LONG;
    f->seq = s_seq++;
    f->pan = s_ap_pan;
    memcpy(f->dst, proto_ap_mac, 8);
    memcpy(f->src, proto_mac, 8);
    s_out[HDR_N] = type;
    if (len) memcpy(&s_out[HDR_N + 1], body, len);
    radio_txrx(s_out, HDR_N + 1 + len + pad_for(type));
}

/* receive the next unicast frame addressed to us; returns its type (0 = none) */
static uint8_t rx_for_me(uint32_t timeout_ms)
{
    uint32_t t0 = hal_millis();
    for (;;) {
        uint32_t el = hal_millis() - t0;
        if (el >= timeout_ms) return 0;
        s_inLen = radio_rx(s_in, timeout_ms - el);
        if (!s_inLen) return 0;
        const struct MacFrameNormal *f = (const struct MacFrameNormal *)s_in;
        if (s_inLen < HDR_N + 1) continue;
        if (f->fcs.frameType != FRAME_TYPE_DATA || f->fcs.destAddrType != ADDR_MODE_LONG ||
            f->fcs.srcAddrType != ADDR_MODE_LONG || !f->fcs.panIdCompressed) continue;
        if (memcmp(f->dst, proto_mac, 8)) continue;     /* someone else's */
        return s_in[HDR_N];
    }
}

static inline const uint8_t *body(void) { return &s_in[HDR_N + 1]; }
static inline uint8_t body_len(void) { return s_inLen > HDR_N + 1 ? s_inLen - HDR_N - 1 : 0; }

static void take_ap(void)
{
    const struct MacFrameNormal *f = (const struct MacFrameNormal *)s_in;
    memcpy(proto_ap_mac, f->src, 8);
    s_ap_pan = f->pan;
    proto_ap_rssi = radio_last_rssi;
    proto_ap_lqi = radio_last_lqi;
}

void proto_init(void)
{
    /* the CC1310's own IEEE address from FCFG1, LSB first like every OEPL tag */
    uint32_t lo = HWREG(FCFG1_BASE + FCFG1_O_MAC_15_4_0);
    uint32_t hi = HWREG(FCFG1_BASE + FCFG1_O_MAC_15_4_1);
    for (int i = 0; i < 4; i++) {
        proto_mac[i] = (uint8_t)(lo >> (8 * i));
        proto_mac[4 + i] = (uint8_t)(hi >> (8 * i));
    }
    LOG("MAC %02X%02X%02X%02X%02X%02X%02X%02X\n", proto_mac[7], proto_mac[6], proto_mac[5],
        proto_mac[4], proto_mac[3], proto_mac[2], proto_mac[1], proto_mac[0]);
}

/* ------------------------------------------------------------ AP discovery */
bool proto_ping(uint8_t ch)
{
    if (!radio_open(ch)) return false;
    for (int i = 0; i < 3; i++) {
        send_bcast(PKT_PING, NULL, 0);
        uint32_t t0 = hal_millis(), el;
        while ((el = hal_millis() - t0) < 150) {
            uint8_t t = rx_for_me(150 - el);
            if (!t) break;
            if (t == PKT_PONG && body_len() >= 1 && body()[0] == ch) {
                take_ap();
                LOG("pong ch %u rssi %d\n", ch, proto_ap_rssi);
                return true;
            }
        }
    }
    return false;
}

/* band of the last AP found: 0 = unknown, 1 = 868 (100..105), 2 = 915 (200..205) */
static uint8_t s_band;

/* standard OEPL channelSelect(rounds): ping every channel, rounds times,
 * and take the one with the highest LQI. Like the upstream CC13xx
 * channelSelect, once an AP has been found only its band is searched
 * (no further out-of-band TX, half the scan time when the AP is lost). */
uint8_t proto_scan(uint8_t rounds)
{
    static const uint8_t chans[] = { 100, 101, 102, 103, 104, 105, 200, 201, 202, 203, 204, 205 };
    uint8_t lqi[sizeof(chans)] = { 0 };
    int8_t rssi[sizeof(chans)] = { 0 };
    for (uint8_t r = 0; r < rounds; r++) {
        for (unsigned i = 0; i < sizeof(chans); i++) {
            if ((s_band == 1 && chans[i] >= 200) || (s_band == 2 && chans[i] < 200)) continue;
            wdt_kick();
            if (proto_ping(chans[i]) && proto_ap_lqi > lqi[i]) {
                lqi[i] = proto_ap_lqi;
                rssi[i] = proto_ap_rssi;
            }
        }
    }
    radio_close();
    uint8_t best = 0, best_lqi = 0;
    int8_t best_rssi = 0;
    for (unsigned i = 0; i < sizeof(chans); i++) {
        if (lqi[i] > best_lqi) { best = chans[i]; best_lqi = lqi[i]; best_rssi = rssi[i]; }
    }
    if (best) s_band = best >= 200 ? 2 : 1;
    (void)best_rssi;
    LOG("scan (%u rounds): best ch %u (lqi %u, %d dBm)\n", rounds, best, best_lqi, best_rssi);
    return best;
}

/* ------------------------------------------------------------ check-in */
bool proto_checkin(uint8_t ch, const checkin_t *ci, struct AvailDataInfo *info)
{
    struct AvailDataReq req;
    if (!radio_open(ch)) return false;
    s_ch = ch;
    memset(&req, 0, sizeof(req));
    req.lastPacketLQI = proto_ap_lqi;
    req.lastPacketRSSI = proto_ap_rssi;
    req.temperature = ci->temperature;
    req.batteryMv = ci->battery_mv;
    req.hwType = HW_TYPE;
    req.wakeupReason = ci->wakeup_reason;
    req.capabilities = CAPABILITIES;
    req.tagSoftwareVersion = FW_VERSION;
    req.currentChannel = ch;
    add_crc(&req, sizeof(req));

    /* standard OEPL getAvailDataInfo(): DATA_REQ_MAX_ATTEMPTS requests, each
     * with a DATA_REQ_RX_WINDOW_SIZE listen window (sub-GHz values from the
     * CC13xx common/powermgt.h); the attempt count feeds the power saving */
    for (int i = 0; i < DATA_REQ_MAX_ATTEMPTS; i++) {
        const uint32_t win = DATA_REQ_RX_WINDOW_SIZE;
        send_bcast(PKT_AVAIL_DATA_REQ, &req, sizeof(req));
        uint32_t t0 = hal_millis(), el;
        uint8_t t;
        while ((el = hal_millis() - t0) < win && (t = rx_for_me(win - el)) != 0) {
            if (t == PKT_AVAIL_DATA_INFO && body_len() >= sizeof(*info) &&
                crc_ok(body(), sizeof(*info))) {
                take_ap();
                proto_last_attempt = (uint8_t)i;
                memcpy(info, body(), sizeof(*info));
                LOG("ADI try %d: type %02X arg %02X size %u next %u min, rssi %d\n", i,
                    info->dataType, info->dataTypeArgument, info->dataSize,
                    info->nextCheckIn, proto_ap_rssi);
                return true;
            }
        }
    }
    proto_last_attempt = DATA_REQ_MAX_ATTEMPTS;
    return false;
}

/* ------------------------------------------------------------ tag return data (exception list)
 * Standard OEPL PKT_TAG_RETURN_DATA (0xE1) as the ZBS243 reference tag sends it (syncedproto.c
 * sendTagReturnDataPacket): broadcast frame, type byte, struct tagReturnData { checksum, partId, dataVer,
 * dataType, data[] } with checksum over 11 + len bytes; dataVer = our MAC with the first 4 bytes replaced by the
 * data's first 4 (the AP drops a repeat of the same dataVer, so those bytes carry the exception count).
 * The AP answers PKT_TAG_RETURN_DATA_ACK (0xE2) unicast. dataType is the id of the parser in the AP's
 * /parsers.json (TRD_PARSER_ID). Energy: one attempt is one ~100 byte frame plus a 200 ms listen window. */
#define MAX_RETURN_DATA_ATTEMPTS 3
#define TRD_PARSER_ID  0x5C
#define TRD_MIN_MV     2600
#define EXC_SHOW       4

static bool send_return_data(const uint8_t *data, uint8_t len, uint8_t type)
{
    struct tagReturnData trd;
    memset(&trd, 0, sizeof(trd));
    trd.dataType = type;
    memcpy(trd.data, data, len);
    memcpy(&trd.dataVer, proto_mac, 8);
    memcpy(&trd.dataVer, data, 4);
    add_crc(&trd, 11 + len);
    for (int i = 0; i < MAX_RETURN_DATA_ATTEMPTS; i++) {
        send_bcast(PKT_TAG_RETURN_DATA, &trd, (uint8_t)(11 + len));
        uint32_t t0 = hal_millis(), el;
        uint8_t t;
        while ((el = hal_millis() - t0) < DATA_REQ_RX_WINDOW_SIZE && (t = rx_for_me(DATA_REQ_RX_WINDOW_SIZE - el)) != 0)
            if (t == PKT_TAG_RETURN_DATA_ACK) return true;
    }
    return false;
}

static void put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }

/* Layout of parser id 0x5C: 16 byte header + EXC_SHOW records of 12 bytes = 64 bytes. The first 4 bytes are what the
 * AP web log shows ("TRD Data ... ver=0x<b3><b2><b1><b0>"), so they carry the most useful numbers:
 *   b0 last refresh BUSY time in 0.25 s units, b1 lowest VBAT of that refresh / 16 mV, b2 temperature C (signed),
 *   b3 low byte of the exception total (keeps the dedupe key changing). Layout = ap/parsers.json. */
static uint8_t exc_summary(uint8_t *b)
{
    exc_rec_t e[EXC_SHOW];
    uint8_t n = exc_get(e, EXC_SHOW);
    uint16_t total = exc_total();
    memset(b, 0, 16 + 12 * EXC_SHOW);
    b[0] = epd_last_busy_q();
    b[1] = epd_last_min_vbat16();
    b[2] = (uint8_t)hal_temperature_c();
    b[3] = (uint8_t)total;
    put16(&b[4], total);
    put16(&b[6], g_epd_refresh_cnt);
    put16(&b[8], g_epd_fail_cnt);
    put16(&b[10], g_epd_redo_cnt);
    put16(&b[12], epd_min_seen());
    b[14] = (uint8_t)FW_VERSION;
    b[15] = hal_reset_cause();
    for (uint8_t i = 0; i < n; i++) {
        uint8_t *r = &b[16 + 12 * i];
        put16(&r[0], e[i].seq); r[2] = e[i].kind; r[3] = e[i].rc; r[4] = e[i].path;
        put16(&r[5], e[i].min_mv); put16(&r[7], e[i].dur_ms);
        r[9] = (uint8_t)e[i].temp; r[10] = e[i].vbat16; r[11] = e[i].tries;
    }
    return 16 + 12 * EXC_SHOW;
}

/* After a check-in that was answered: if there are exceptions the AP has not acknowledged, send the summary.
 * Bounded: 3 frames per try, 3 tries (check-ins) per exception count, nothing when the supply is low. */
static uint16_t s_trd_seq, s_trd_sent;
static uint8_t s_trd_fail;

void proto_report_exceptions(uint8_t ch)
{
    if (!(cfg_get() & CFG_EXC)) return;           /* diagnostics off (default): no radio use */
    uint16_t total = exc_total();
    if (!total || total == exc_reported() || total == s_trd_sent) return;
    if (s_trd_seq != total) { s_trd_seq = total; s_trd_fail = 0; }
    if (s_trd_fail >= 3 || hal_battery_mv() < TRD_MIN_MV) return;
    uint8_t buf[16 + 12 * EXC_SHOW];
    uint8_t len = exc_summary(buf);
    if (!radio_open(ch)) return;
    s_ch = ch;
    bool ok = send_return_data(buf, len, TRD_PARSER_ID);
    radio_close();
    LOG("exc report seq %u: %s\n", total, ok ? "acked" : "no ack");
    if (ok) { s_trd_sent = total; exc_set_reported(total); }
    else s_trd_fail++;
}

static void xfer_complete(void)
{
    for (int i = 0; i < 16; i++) {
        send_unicast(PKT_XFER_COMPLETE, NULL, 0);
        uint8_t t = rx_for_me(130);
        if (t == PKT_XFER_COMPLETE_ACK) { LOG("xfc ack\n"); return; }
    }
    LOG("xfc: no ack\n");
}

/* ------------------------------------------------------------ image store */
#define IMG_BASE      0x10000UL
#define IMG_SLOT      0x4000UL          /* 16 KB: header + 2 x 8064 */
#define IMG_SLOTS     16
#define IMG_HDR       32
#define IMG_MAGIC     0x31474D49UL      /* "IMG1" */

typedef struct {
    uint32_t magic;
    uint32_t id;
    uint64_t ver;
    uint32_t size;
    uint16_t sum;                       /* sum16 of the stored data */
    uint8_t  type;
    uint8_t  arg;
    uint8_t  pad[8];
} img_hdr_t;

static uint64_t s_shown_ver;           /* version currently on the screen */

static uint32_t slot_addr(uint8_t s) { return IMG_BASE + IMG_SLOT * s; }

static uint32_t s_latest_id;

/* slot of the stored image with this version (or -1); max_id = highest id in
 * use, latest = newest regular (non-custom) image */
static int8_t img_find(uint64_t ver, uint32_t *max_id, int8_t *latest)
{
    img_hdr_t h;
    int8_t found = -1;
    *max_id = 0;
    *latest = -1;
    for (uint8_t s = 0; s < IMG_SLOTS; s++) {
        flash_read(slot_addr(s), &h, sizeof(h));
        if (h.magic != IMG_MAGIC) continue;
        if (h.ver == ver) found = (int8_t)s;
        if (h.id >= *max_id) *max_id = h.id;
        if ((h.arg >> 3) == CUSTOM_IMAGE_NOCUSTOM && (*latest < 0 || h.id >= s_latest_id)) {
            s_latest_id = h.id;
            *latest = (int8_t)s;
        }
    }
    return found;
}

/* slot holding a custom image of this special type (OEPL CUSTOM_IMAGE_x) */
static int8_t img_find_special(uint8_t special)
{
    img_hdr_t h;
    for (uint8_t s = 0; s < IMG_SLOTS; s++) {
        flash_read(slot_addr(s), &h, sizeof(h));
        if (h.magic == IMG_MAGIC && (h.arg >> 3) == special) return (int8_t)s;
    }
    return -1;
}

/* slot for a new download: never a custom image; prefer empty, then the
 * oldest regular image that is not the one on screen */
static int8_t img_pick_slot(uint64_t shown)
{
    img_hdr_t h;
    int8_t best = -1;
    uint32_t best_id = 0xFFFFFFFFu;
    for (uint8_t s = 0; s < IMG_SLOTS; s++) {
        flash_read(slot_addr(s), &h, sizeof(h));
        if (h.magic != IMG_MAGIC) return (int8_t)s;
        if ((h.arg >> 3) != CUSTOM_IMAGE_NOCUSTOM || h.ver == shown) continue;
        if (h.id < best_id) { best_id = h.id; best = (int8_t)s; }
    }
    return best;
}

/* MD5 over the stored data: OEPL dataVer is the first 8 bytes of it */
static bool flash_md5_ok(uint32_t addr, uint32_t len, uint64_t ver)
{
    static MD5Context ctx;
    uint8_t buf[64];
    md5Init(&ctx);
    while (len) {
        uint32_t n = len > sizeof(buf) ? sizeof(buf) : len;
        flash_read(addr, buf, n);
        md5Update(&ctx, buf, n);
        addr += n; len -= n;
    }
    md5Finalize(&ctx);
    return memcmp(ctx.digest, &ver, 8) == 0;
}

void img_erase_all(void)
{
    display_forget();
    flash_erase(IMG_BASE, IMG_SLOT * IMG_SLOTS);
    flash_sleep();
}

static uint16_t flash_sum16(uint32_t addr, uint32_t len)
{
    uint8_t buf[64];
    uint16_t t = 0;
    while (len) {
        uint32_t n = len > sizeof(buf) ? sizeof(buf) : len;
        flash_read(addr, buf, n);
        for (uint32_t i = 0; i < n; i++) t += buf[i];
        addr += n; len -= n;
    }
    return t;
}

/* lut < 0: the refresh mode the picture was sent with */
static bool img_draw_slot(uint8_t s, int lut)
{
    img_hdr_t h;
    flash_read(slot_addr(s), &h, sizeof(h));
    if (h.magic != IMG_MAGIC) return false;
    uint32_t a = slot_addr(s) + IMG_HDR;
    bool two = h.type == DATATYPE_IMG_RAW_2BPP && h.size >= 2 * EPD_PLANE_BYTES;
    if (h.size < EPD_PLANE_BYTES) { LOG("img: size %u too small\n", h.size); return false; }
    LOG("img: draw slot %u (%s)\n", s, two ? "2bpp" : "1bpp");
    return display_image_from_flash(a, two, lut >= 0 ? (uint8_t)lut : (uint8_t)(h.arg & 3));
}

bool img_draw_special(uint8_t special)
{
    int8_t s = img_find_special(special);
    bool ok = s >= 0 && img_draw_slot((uint8_t)s, -1);
    if (ok) s_shown_ver = 0;            /* redraw the regular image when sent again */
    flash_sleep();
    return ok;
}

bool img_draw_latest(void)
{
    uint32_t id;
    int8_t latest;
    img_hdr_t h;
    img_find(0xFFFFFFFFFFFFFFFFULL, &id, &latest);
    bool ok = latest >= 0 && img_draw_slot((uint8_t)latest, -1);
    if (latest >= 0) redraw_note(ok, false);
    if (ok) {
        flash_read(slot_addr((uint8_t)latest), &h, sizeof(h));
        s_shown_ver = h.ver;
    }
    flash_sleep();
    return ok;
}

void img_screen_replaced(void)
{
    s_shown_ver = 0;                    /* the stored image is no longer on screen */
}

/* ------------------------------------------------------------ block transfer */
#define BLOCK_TRANSFER_ATTEMPTS 5      /* zbs243/CC13xx syncedproto.c */

static uint8_t s_blk[BLOCK_XFER_BUFFER_SIZE];
static struct blockRequest s_req;

/* download state, kept across check-ins so a transfer can resume */
static struct {
    bool     active;
    uint64_t ver;
    uint8_t  type, arg, slot;
    uint32_t size, done;
    uint16_t sum;
} s_dl;

static uint8_t s_parts;                /* parts in the block being received */

static bool block_done(void)
{
    for (uint8_t p = 0; p < s_parts; p++)
        if (s_req.requestedParts[p / 8] & (1u << (p % 8))) return false;
    return true;
}

/* store the block part in s_in (type PKT_BLOCK_PART); false if not ours/bad */
static bool take_part(void)
{
    const struct blockPart *bp = (const struct blockPart *)body();
    if (body_len() < sizeof(struct blockPart) + BLOCK_PART_DATA_SIZE) return false;
    if (bp->blockId != s_req.blockId || bp->blockPart >= BLOCK_MAX_PARTS) return false;
    if (!crc_ok(bp, sizeof(struct blockPart) + BLOCK_PART_DATA_SIZE)) return false;
    uint32_t off = (uint32_t)bp->blockPart * BLOCK_PART_DATA_SIZE;
    uint32_t n = BLOCK_PART_DATA_SIZE;
    if (off >= sizeof(s_blk)) return false;
    if (off + n > sizeof(s_blk)) n = sizeof(s_blk) - off;
    memcpy(&s_blk[off], bp->data, n);
    s_req.requestedParts[bp->blockPart / 8] &= (uint8_t)~(1u << (bp->blockPart % 8));
    return true;
}

static bool block_rx(void)
{
    /* collect block parts until 300 ms of silence, or until every
     * requested part is in (no need to listen out the 300 ms then) */
    bool any = false;
    while (!block_done()) {
        uint8_t t = rx_for_me(300);
        if (!t) return any;
        if (t == PKT_BLOCK_PART && take_part()) any = true;
    }
    return true;
}

static bool get_block(uint8_t id, uint32_t size)
{
    uint8_t parts = (uint8_t)((sizeof(struct blockData) + size + BLOCK_PART_DATA_SIZE - 1) / BLOCK_PART_DATA_SIZE);
    if (parts > BLOCK_MAX_PARTS) parts = BLOCK_MAX_PARTS;
    s_parts = parts;
    memset(&s_req, 0, sizeof(s_req));
    s_req.ver = s_dl.ver;
    s_req.type = s_dl.type;
    s_req.blockId = id;
    for (uint8_t p = 0; p < parts; p++) s_req.requestedParts[p / 8] |= (uint8_t)(1u << (p % 8));
    bool partial = false;

    for (int attempt = 0; attempt < BLOCK_TRANSFER_ATTEMPTS; attempt++) {
        wdt_kick();
        uint16_t wait = 0;
        bool started = false, got_ack = false;
        add_crc(&s_req, sizeof(s_req));
        for (int i = 0; i < 30 && !got_ack; i++) {
            send_unicast(partial ? PKT_BLOCK_PARTIAL_REQUEST : PKT_BLOCK_REQUEST, &s_req, sizeof(s_req));
            uint8_t t = rx_for_me(50);
            if (t == PKT_BLOCK_REQUEST_ACK && crc_ok(body(), sizeof(struct blockRequestAck))) {
                wait = ((const struct blockRequestAck *)body())->pleaseWaitMs;
                got_ack = true;
            } else if (t == PKT_BLOCK_PART) {
                take_part();                /* AP already sending: keep this part */
                got_ack = started = true;
            } else if (t == PKT_CANCEL_XFER) {
                LOG("blk %u: cancelled by AP\n", id);
                return false;
            }
        }
        /* like the standard performBlockRequest(): after 30 unanswered
         * requests, listen for the block anyway (continueToRX) */
        if (!got_ack) LOG("blk %u: no ack, listening anyway\n", id);
        if (started) {
            /* already receiving: block_rx() below collects the rest */
        } else if (wait > 10) {
            /* keep listening: the AP starts sending when it has the data */
            uint32_t t0 = hal_millis();
            while (hal_millis() - t0 < wait + 300u) {
                if (block_rx()) break;
            }
        }
        block_rx();

        if (!block_done()) {
            partial = true;
            LOG("blk %u: incomplete, re-request\n", id);
            continue;
        }
        const struct blockData *bd = (const struct blockData *)s_blk;
        uint16_t t = 0;
        if (bd->size <= BLOCK_DATA_SIZE)
            for (uint16_t i = 0; i < bd->size; i++) t += bd->data[i];
        if (bd->size == size && t == bd->checksum) return true;
        LOG("blk %u: bad (size %u/%u sum %04X/%04X)\n", id, bd->size, size, t, bd->checksum);
        for (uint8_t p = 0; p < parts; p++) s_req.requestedParts[p / 8] |= (uint8_t)(1u << (p % 8));
        partial = false;
    }
    return false;
}

/* the remaining blocks of s_dl into the SPI flash at base */
static bool fetch_blocks(uint32_t base)
{
    while (s_dl.done < s_dl.size) {
        uint8_t id = (uint8_t)(s_dl.done / BLOCK_DATA_SIZE);
        uint32_t n = s_dl.size - s_dl.done;
        if (n > BLOCK_DATA_SIZE) n = BLOCK_DATA_SIZE;
        if (!get_block(id, n)) return false;
        const struct blockData *bd = (const struct blockData *)s_blk;
        uint32_t a = base + s_dl.done;
        if (!flash_write(a, bd->data, n) || flash_sum16(a, n) != bd->checksum) {
            LOG("blk %u: flash verify failed\n", id);
            s_dl.active = false;        /* start over on the next check-in */
            return false;
        }
        s_dl.sum += bd->checksum;
        s_dl.done += n;
        LOG("blk %u ok (%u/%u)\n", id, s_dl.done, s_dl.size);
    }
    return true;
}

/* the header goes last: it is what makes the slot valid */
static void img_commit(void)
{
    uint32_t max_id;
    int8_t latest;
    img_hdr_t h;
    memset(&h, 0xFF, sizeof(h));
    img_find(0, &max_id, &latest);
    h.magic = IMG_MAGIC;
    h.id = max_id + 1;
    h.ver = s_dl.ver;
    h.size = s_dl.size;
    h.sum = s_dl.sum;
    h.type = s_dl.type;
    h.arg = s_dl.arg;
    flash_write(slot_addr(s_dl.slot), &h, sizeof(h));
    s_dl.active = false;
    LOG("img: stored slot %u id %u\n", s_dl.slot, h.id);
}

static bool download_image(const struct AvailDataInfo *ai)
{
    if (ai->dataSize > IMG_SLOT - IMG_HDR) { LOG("img too big %u\n", ai->dataSize); return false; }
    if (!(s_dl.active && s_dl.ver == ai->dataVer && s_dl.type == ai->dataType)) {
        int8_t slot = img_pick_slot(s_shown_ver);
        if (slot < 0) { LOG("img: no free slot\n"); return false; }
        memset(&s_dl, 0, sizeof(s_dl));
        s_dl.ver = ai->dataVer;
        s_dl.type = ai->dataType;
        s_dl.arg = ai->dataTypeArgument;
        s_dl.size = ai->dataSize;
        s_dl.slot = (uint8_t)slot;
        display_slot_erased(slot_addr(s_dl.slot), IMG_SLOT);
        if (!flash_erase(slot_addr(s_dl.slot), IMG_SLOT)) { LOG("erase failed\n"); return false; }
        s_dl.active = true;
        LOG("img: new download %u bytes to slot %u\n", s_dl.size, s_dl.slot);
    } else {
        LOG("img: resume at %u/%u\n", s_dl.done, s_dl.size);
    }

    if (!fetch_blocks(slot_addr(s_dl.slot) + IMG_HDR)) return false;

    if (!flash_md5_ok(slot_addr(s_dl.slot) + IMG_HDR, s_dl.size, s_dl.ver)) {
        LOG("img: MD5 mismatch, discarded\n");
        s_dl.active = false;
        return false;
    }
    img_commit();
    return true;
}

/* ------------------------------------------------------------ packed images (OEPL DATATYPE_IMG_ZLIB)
 * The file is unpacked into an image slot as an ordinary raw image, so drawing, partial updates and the image
 * cache do not know the difference. It is unpacked with the radio off and never while the panel is on. A file of
 * one block (the normal case) is unpacked straight from the RAM buffer; a longer one is collected in the SPI flash
 * first, resumable like a raw download. */
#define ZSTAGE      0x54000UL           /* IMG_SLOT bytes; 0x50000 is the refresh mark */

/* not zeroed, placed behind the stack by the linker script; overlaps the RAM of the firmware updater, which
 * only runs after a firmware download */
static zimg_work_t s_zwork __attribute__((section(".inflate_ram")));
static uint32_t s_zsum;                 /* sum of the unpacked bytes, checked against the flash */

static void z_read(void *ctx, uint32_t off, uint8_t *dst, uint32_t n)
{
    (void)ctx;
    flash_read(ZSTAGE + off, dst, n);
}

static bool z_write(void *ctx, uint32_t off, const uint8_t *src, uint32_t n)
{
    wdt_kick();
    for (uint32_t i = 0; i < n; i++) s_zsum += src[i];
    return flash_write(*(const uint32_t *)ctx + off, src, n);
}

/* md5 of a block still in RAM */
static bool ram_md5_ok(const uint8_t *p, uint32_t len, uint64_t ver)
{
    static MD5Context ctx;
    md5Init(&ctx);
    md5Update(&ctx, (uint8_t *)p, len);
    md5Finalize(&ctx);
    return memcmp(ctx.digest, &ver, 8) == 0;
}

/* ZIMG_OK: stored in slot s_dl.slot. ZIMG_IO: try again on a later check-in. ZIMG_BAD: the AP's file itself
 * cannot be used (its MD5 matched), so another download would not help. */
static int download_zimage(const struct AvailDataInfo *ai)
{
    uint32_t size = ai->dataSize;
    if (size == 0 || size > IMG_SLOT) { LOG("zimg: bad size %u\n", size); return ZIMG_BAD; }
    bool in_ram = size <= BLOCK_DATA_SIZE;
    zimg_io_t io = { NULL, z_read, size, z_write, NULL };

    if (in_ram) {
        memset(&s_dl, 0, sizeof(s_dl));
        s_dl.ver = ai->dataVer;
        s_dl.type = ai->dataType;
        if (!get_block(0, size)) return ZIMG_IO;
        io.mem = ((const struct blockData *)s_blk)->data;
        if (!ram_md5_ok(io.mem, size, ai->dataVer)) { LOG("zimg: MD5 mismatch\n"); return ZIMG_IO; }
    } else {
        if (!(s_dl.active && s_dl.ver == ai->dataVer && s_dl.type == ai->dataType)) {
            memset(&s_dl, 0, sizeof(s_dl));
            s_dl.ver = ai->dataVer;
            s_dl.type = ai->dataType;
            s_dl.size = size;
            if (!flash_erase(ZSTAGE, (size + 0xFFFu) & ~0xFFFu)) { LOG("zimg: erase failed\n"); return ZIMG_IO; }
            s_dl.active = true;
        }
        if (!fetch_blocks(ZSTAGE)) return ZIMG_IO;
        s_dl.active = false;
        if (!flash_md5_ok(ZSTAGE, size, ai->dataVer)) { LOG("zimg: MD5 mismatch\n"); return ZIMG_IO; }
    }
    radio_close();

    int8_t slot = img_pick_slot(s_shown_ver);
    if (slot < 0) { LOG("img: no free slot\n"); return ZIMG_IO; }
    s_dl.slot = (uint8_t)slot;
    uint32_t planes_at = slot_addr(s_dl.slot) + IMG_HDR;
    display_slot_erased(slot_addr(s_dl.slot), IMG_SLOT);
    if (!flash_erase(slot_addr(s_dl.slot), IMG_SLOT)) { LOG("erase failed\n"); return ZIMG_IO; }
    io.ctx = &planes_at;
    s_zsum = 0;
    uint8_t planes;
    int r = zimg_unpack(&s_zwork, &io, &planes);
    if (r != ZIMG_OK) { LOG("zimg: unpack error %d\n", r); return r; }
    s_dl.size = planes * ZIMG_PLANE;
    if (flash_sum16(planes_at, s_dl.size) != (uint16_t)s_zsum) { LOG("zimg: flash verify failed\n"); return ZIMG_IO; }
    s_dl.sum = (uint16_t)s_zsum;
    s_dl.type = planes == 2 ? DATATYPE_IMG_RAW_2BPP : DATATYPE_IMG_RAW_1BPP;    /* as stored */
    s_dl.arg = ai->dataTypeArgument;
    img_commit();
    return ZIMG_OK;
}

/* ------------------------------------------------------------ firmware update (OEPL DATATYPE_FW_UPDATE)
 * The AP sends the new app image (flash bytes 0 .. len, len a multiple of 4, at most FW_MAX) as ordinary
 * blocks. They go to a staging area in the SPI flash; after the MD5 (dataVer) and sanity checks a RAM-resident
 * updater (fwupd/fwupd.c, embedded as fwupd_blob.h) rewrites the internal flash and resets. The exception page 0x1C000, settings page 0x1D000, log page
 * 0x1E000 and the CCFG page are never touched. */
#include "fwupd_blob.h"
#define FW_STAGE   0x60000UL
#define FW_MAX     0x1C000UL
#define FW_RAM     0x20003000UL
#define FW_ARGS    ((volatile uint32_t *)0x20003F00)
#define FW_MIN_MV  2700

static uint32_t crc32_flash(uint32_t addr, uint32_t len)
{
    uint8_t buf[64];
    uint32_t c = 0xFFFFFFFFu;
    while (len) {
        uint32_t n = len > sizeof(buf) ? sizeof(buf) : len;
        flash_read(addr, buf, n);
        for (uint32_t i = 0; i < n; i++) {
            c ^= buf[i];
            for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (uint32_t)-(int32_t)(c & 1));
        }
        addr += n; len -= n;
    }
    return ~c;
}

/* sane vector table: SP inside SRAM, reset vector odd and inside the image */
static bool fw_image_sane(uint32_t addr, uint32_t len)
{
    uint32_t v[2];
    flash_read(addr, v, sizeof(v));
    if (v[0] < 0x20000000UL || v[0] > 0x20005000UL || (v[0] & 3)) return false;
    if (!(v[1] & 1) || (v[1] & ~1UL) >= len) return false;
    return true;
}

/* run the updater from RAM; returns only if it refused (old firmware untouched) */
static void fw_apply(uint32_t addr, uint32_t len, uint32_t crc)
{
    flash_sleep();
    FW_ARGS[0] = addr; FW_ARGS[1] = len; FW_ARGS[2] = crc; FW_ARGS[3] = 0;
    memcpy((void *)FW_RAM, fwupd_blob, fwupd_blob_len);
    __asm volatile("dsb\n isb" ::: "memory");
    ((void (*)(void))(FW_RAM | 1u))();
}

static bool download_fw(const struct AvailDataInfo *ai)
{
    if (ai->dataSize == 0 || ai->dataSize > FW_MAX || (ai->dataSize & 3)) { LOG("fw: bad size %u\n", ai->dataSize); return false; }
    if (hal_battery_mv() < FW_MIN_MV) { LOG("fw: battery too low\n"); return false; }
    if (!(s_dl.active && s_dl.ver == ai->dataVer && s_dl.type == ai->dataType)) {
        memset(&s_dl, 0, sizeof(s_dl));
        s_dl.ver = ai->dataVer;
        s_dl.type = ai->dataType;
        s_dl.size = ai->dataSize;
        if (!flash_erase(FW_STAGE, (ai->dataSize + 0xFFFu) & ~0xFFFu)) { LOG("fw: erase failed\n"); return false; }
        s_dl.active = true;
        LOG("fw: new download %u bytes\n", s_dl.size);
    } else {
        LOG("fw: resume at %u/%u\n", s_dl.done, s_dl.size);
    }
    while (s_dl.done < s_dl.size) {
        uint8_t id = (uint8_t)(s_dl.done / BLOCK_DATA_SIZE);
        uint32_t n = s_dl.size - s_dl.done;
        if (n > BLOCK_DATA_SIZE) n = BLOCK_DATA_SIZE;
        if (!get_block(id, n)) return false;
        const struct blockData *bd = (const struct blockData *)s_blk;
        uint32_t a = FW_STAGE + s_dl.done;
        if (!flash_write(a, bd->data, n) || flash_sum16(a, n) != bd->checksum) {
            LOG("fw blk %u: flash verify failed\n", id);
            s_dl.active = false;
            return false;
        }
        s_dl.done += n;
    }
    s_dl.active = false;
    if (!flash_md5_ok(FW_STAGE, s_dl.size, s_dl.ver)) { LOG("fw: MD5 mismatch\n"); return false; }
    if (!fw_image_sane(FW_STAGE, s_dl.size)) { LOG("fw: image not sane\n"); return false; }
    return true;
}

/* called with the staged image verified: acknowledge, then rewrite the flash */
static void fw_install(uint32_t len)
{
    uint32_t crc = crc32_flash(FW_STAGE, len);
    xfer_complete();
    radio_close();
    LOG("fw: applying %u bytes\n", len);
    fw_apply(FW_STAGE, len, crc);
    LOG("fw: updater refused\n");
}

/* ------------------------------------------------------------ dispatcher */

bool proto_process(const struct AvailDataInfo *ai, bool may_draw)
{
    bool ok = true;
    switch (ai->dataType) {
    case DATATYPE_NOUPDATE:
        break;

    case DATATYPE_IMG_RAW_1BPP:
    case DATATYPE_IMG_RAW_2BPP:
    case DATATYPE_IMG_ZLIB: {
        uint32_t max_id;
        int8_t latest;
        const struct imageDataTypeArgStruct *arg = (const struct imageDataTypeArgStruct *)&ai->dataTypeArgument;
        bool preload = arg->preloadImage;
        uint8_t special = arg->specialType;
        if (!preload && ai->dataVer == s_shown_ver) { xfer_complete(); break; }
        if (preload && special != CUSTOM_IMAGE_NOCUSTOM && special != CUSTOM_IMAGE_SLIDESHOW) {
            /* only one image of each custom type: drop the old one */
            int8_t old = img_find_special(special);
            int8_t same = img_find(ai->dataVer, &max_id, &latest);
            if (old >= 0 && old != same) {
                LOG("img: replacing custom type %02X in slot %d\n", special, old);
                display_slot_erased(slot_addr((uint8_t)old), IMG_SLOT);
                flash_erase(slot_addr((uint8_t)old), IMG_SLOT);
            }
        }
        int8_t s = img_find(ai->dataVer, &max_id, &latest);
        if (s < 0) {
            if (ai->dataType == DATATYPE_IMG_ZLIB) {
                int r = download_zimage(ai);
                if (r == ZIMG_IO) { ok = false; break; }
                /* unusable file: acknowledge it like standard OEPL does after a download, keep the screen */
                if (r == ZIMG_BAD) { xfer_complete(); break; }
            } else if (!download_image(ai)) {
                ok = false; break;
            }
            s = (int8_t)s_dl.slot;
        } else {
            LOG("img: already in slot %d\n", s);
        }
        xfer_complete();
        radio_close();
        if (!preload) {
            if (may_draw) {
                bool dok = img_draw_slot((uint8_t)s, arg->lut);
                redraw_note(dok, true);
                if (dok) s_shown_ver = ai->dataVer;
            } else {
                LOG("img: battery too low to draw\n");
            }
        }
        break;
    }

    case DATATYPE_FW_UPDATE:
        if (!may_draw) { ok = false; break; }            /* battery too low to risk a flash rewrite */
        if (download_fw(ai)) fw_install(s_dl.size);
        else ok = false;
        break;

    case DATATYPE_COMMAND_DATA:
        xfer_complete();
        LOG("cmd %02X\n", ai->dataTypeArgument);
        switch (ai->dataTypeArgument) {
        case CMD_DO_REBOOT: proto_req_reboot = true; break;
        case CMD_DO_SCAN: proto_req_scan = true; break;
        case CMD_DO_RESET_SETTINGS:
        case CMD_ERASE_EEPROM_IMAGES: radio_close(); img_erase_all(); s_shown_ver = 0; break;
        case CMD_DO_LEDFLASH: led_blink(LED_BLUE, 100); break;
        case CMD_REFLOG_ON:
        case CMD_REFLOG_OFF:     /* all diagnostics: full refresh log + exception list/uplink */
            if (cfg_set(CFG_REFLOG | CFG_EXC, ai->dataTypeArgument == CMD_REFLOG_ON)) led_blink(LED_GREEN, 100);
            break;
        default: break;
        }
        break;

    default:
        /* G5 images, NFC, config, LUTs: not supported here.
         * Acknowledge so the AP does not retry forever (see README). */
        LOG("unsupported data type %02X, acknowledged\n", ai->dataType);
        xfer_complete();
        break;
    }
    radio_close();
    flash_sleep();
    return ok;
}
