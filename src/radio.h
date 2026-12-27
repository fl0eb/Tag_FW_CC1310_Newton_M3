#ifndef RADIO_H
#define RADIO_H

#include <stdint.h>
#include <stdbool.h>

#define RADIO_MAX_PAYLOAD 130

bool radio_open(uint8_t channel);           /* 100..105 (EU 864-869), 200..205 (US 903-923) */
void radio_close(void);
bool radio_is_open(void);
#ifndef RADIO_FREQ_OFFSET_HZ
#define RADIO_FREQ_OFFSET_HZ 0
#endif
extern int32_t radio_freq_offset_hz;
bool radio_valid_channel(uint8_t channel);
/* send one packet, then keep receiving into the RX queue until the next
 * radio_txrx()/radio_close() */
bool radio_txrx(const uint8_t *payload, uint8_t len);
/* wait up to timeout_ms for a received packet; returns its length (0 = none) */
uint8_t radio_rx(uint8_t *buf, uint32_t timeout_ms);

extern int8_t  radio_last_rssi;
extern uint8_t radio_last_lqi;
extern uint8_t radio_channel;

#endif
