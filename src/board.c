/*
 * Board configuration for TI drivers (NoRTOS): PIN, Power, RF.
 * Every DIO gets a defined low-power state here; nothing is left floating
 * with its input buffer enabled.
 */
/*
 * The PIN, Power and RF driver configuration structures follow CC1310_LAUNCHXL.c of the TI SimpleLink SDK:
 */
/*
 * Copyright (c) 2015-2019, Texas Instruments Incorporated
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 *
 * *  Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 *
 * *  Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * *  Neither the name of Texas Instruments Incorporated nor the names of
 *    its contributors may be used to endorse or promote products derived
 *    from this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO,
 * THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER OR
 * CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
 * EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
 * PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS;
 * OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY,
 * WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR
 * OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE,
 * EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */
#include <stddef.h>
#include "board.h"

#include <ti/drivers/PIN.h>
#include <ti/drivers/pin/PINCC26XX.h>
#include <ti/drivers/Power.h>
#include <ti/drivers/power/PowerCC26XX.h>
#include <ti/drivers/rf/RF.h>

#define UNUSED_PIN(p)  ((p) | PIN_INPUT_DIS | PIN_PULLDOWN)

const PIN_Config BoardGpioInitTable[] = {
    /* debug UART pins: input buffer off, no pull (the probe may drive them) */
    PIN_UART_RX   | PIN_INPUT_DIS | PIN_NOPULL,
    PIN_UART_TX   | PIN_GPIO_OUTPUT_EN | PIN_GPIO_HIGH | PIN_PUSHPULL,   /* UART idle level */
    /* SPI bus idle: CS high, clock/data low */
    PIN_SPI_MISO  | PIN_INPUT_DIS | PIN_PULLUP,
    PIN_SPI_MOSI  | PIN_GPIO_OUTPUT_EN | PIN_GPIO_LOW  | PIN_PUSHPULL,
    PIN_SPI_CLK   | PIN_GPIO_OUTPUT_EN | PIN_GPIO_LOW  | PIN_PUSHPULL,
    PIN_FLASH_CS  | PIN_GPIO_OUTPUT_EN | PIN_GPIO_HIGH | PIN_PUSHPULL,
    /* EPD */
    PIN_EPD_BS1   | PIN_GPIO_OUTPUT_EN | PIN_GPIO_LOW  | PIN_PUSHPULL,
    PIN_EPD_BUSY  | PIN_INPUT_DIS | PIN_NOPULL,          /* driven by the controller */
    PIN_EPD_RST   | PIN_GPIO_OUTPUT_EN | PIN_GPIO_HIGH | PIN_PUSHPULL,
    PIN_EPD_DC    | PIN_GPIO_OUTPUT_EN | PIN_GPIO_LOW  | PIN_PUSHPULL,
    PIN_EPD_CS    | PIN_GPIO_OUTPUT_EN | PIN_GPIO_HIGH | PIN_PUSHPULL,
    /* LEDs off (active low) */
    PIN_LED_GREEN | PIN_GPIO_OUTPUT_EN | PIN_GPIO_HIGH | PIN_PUSHPULL | PIN_DRVSTR_MAX,
    PIN_LED_RED   | PIN_GPIO_OUTPUT_EN | PIN_GPIO_HIGH | PIN_PUSHPULL | PIN_DRVSTR_MAX,
    PIN_LED_BLUE  | PIN_GPIO_OUTPUT_EN | PIN_GPIO_HIGH | PIN_PUSHPULL | PIN_DRVSTR_MAX,
    /* buttons: wake source */
    PIN_BTN1      | PIN_INPUT_EN | PIN_PULLUP | PIN_HYSTERESIS,
    PIN_BTN2      | PIN_INPUT_EN | PIN_PULLUP | PIN_HYSTERESIS,
    /* NFC unused: power switch released (stock: open drain), bus released */
    PIN_NFC_FD    | PIN_INPUT_DIS | PIN_PULLDOWN,
    PIN_NFC_PWR   | PIN_GPIO_OUTPUT_EN | PIN_GPIO_HIGH | PIN_OPENDRAIN,
    PIN_NFC_SDA   | PIN_INPUT_DIS | PIN_NOPULL,
    PIN_NFC_SCL   | PIN_INPUT_DIS | PIN_NOPULL,
    /* unknown pins, stock configuration (input buffers off) */
    PIN_UNK21     | PIN_INPUT_DIS | PIN_PULLUP,
    PIN_UNK22     | PIN_INPUT_DIS | PIN_PULLDOWN,
    PIN_BTN_COM   | PIN_GPIO_OUTPUT_EN | PIN_GPIO_LOW | PIN_PUSHPULL,   /* button common, keep low */
    /* not used by the stock firmware either */
    /* (the 7x7 CC1310 has DIO1..DIO30; the PIN driver rejects DIO0) */
    UNUSED_PIN(IOID_1), UNUSED_PIN(IOID_6), UNUSED_PIN(IOID_7),
    UNUSED_PIN(IOID_19), UNUSED_PIN(IOID_28), UNUSED_PIN(IOID_29), UNUSED_PIN(IOID_30),
    PIN_TERMINATE
};

const PINCC26XX_HWAttrs PINCC26XX_hwAttrs = {
    .intPriority = ~0,
    .swiPriority = 0
};

const PowerCC26XX_Config PowerCC26XX_config = {
    .policyInitFxn      = NULL,
    .policyFxn          = &PowerCC26XX_standbyPolicy,
    .calibrateFxn       = &PowerCC26XX_calibrate,
    .enablePolicy       = true,
    .calibrateRCOSC_LF  = true,
    .calibrateRCOSC_HF  = true,
};

const RFCC26XX_HWAttrsV2 RFCC26XX_hwAttrs = {
    .hwiPriority        = ~0,
    .swiPriority        = 0,
    .xoscHfAlwaysNeeded = true,
    .globalCallback     = NULL,
    .globalEventMask    = 0
};

void board_init(void)
{
    Power_init();
    if (PIN_init(BoardGpioInitTable) != PIN_SUCCESS) {
        while (1) { }
    }
}
