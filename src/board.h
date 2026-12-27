/*
 * Solum Newton M3 2.9" BWR (EL029D3WRA), CC1310F128 7x7.
 * Pin map recovered from the stock firmware's PIN table and driver HWAttrs,
 * checked on the hardware.
 */
#ifndef BOARD_H
#define BOARD_H

#include <stdint.h>
#include <stdbool.h>
#include <ti/devices/DeviceFamily.h>
#include DeviceFamily_constructPath(driverlib/ioc.h)

/* UART0 (debug only; stock: RX DIO2, TX DIO3) */
#define PIN_UART_RX        IOID_2
#define PIN_UART_TX        IOID_3

/* SSI0, shared by the SPI flash and the EPD, software chip selects */
#define PIN_SPI_MISO       IOID_8
#define PIN_SPI_MOSI       IOID_9
#define PIN_SPI_CLK        IOID_10
#define PIN_FLASH_CS       IOID_11   /* also the ROM bootloader backdoor pin (active low) */

/* EPD (SSD16xx class, potentially SSD1685; 168 sources x 384 gates) */
#define PIN_EPD_BS1        IOID_12   /* low = 4-wire SPI */
#define PIN_EPD_BUSY       IOID_13   /* high while busy */
#define PIN_EPD_RST        IOID_14
#define PIN_EPD_DC         IOID_15
#define PIN_EPD_CS         IOID_20

/* RGB LED, active low (16 green, 17 red, 18 blue) */
#define PIN_LED_GREEN      IOID_16
#define PIN_LED_RED        IOID_17
#define PIN_LED_BLUE       IOID_18

/* Buttons: each switch connects its pin to DIO23, which is driven low
 * Active low with pull-up.
 * BTN1 = bottom-left, BTN2 = bottom-right. */
#define PIN_BTN1           IOID_26
#define PIN_BTN2           IOID_27
#define PIN_BTN_COM        IOID_23

/* NFC (NT3Hxxxx, not used by this firmware) */
#define PIN_NFC_FD         IOID_4
#define PIN_NFC_PWR        IOID_5
#define PIN_NFC_SDA        IOID_24
#define PIN_NFC_SCL        IOID_25

/* unknown, kept in the stock configuration */
#define PIN_UNK21          IOID_21   /* stock: in, pull-up (reads 1) */
#define PIN_UNK22          IOID_22   /* stock: in, pull-down */

#define EPD_SOURCES        168       /* RAM X, bits */
#define EPD_GATES          384       /* RAM Y */
#define EPD_PLANE_BYTES    ((EPD_SOURCES / 8) * EPD_GATES)   /* 8064 */

/* SPI flash: Winbond W25Q80, 1 MB, 4 KB sectors */
#define FLASH_SIZE         0x100000UL
#define FLASH_SECTOR       0x1000UL
#define FLASH_PAGE         0x100UL

#include <ti/drivers/PIN.h>
extern const PIN_Config BoardGpioInitTable[];
void board_init(void);

#endif
