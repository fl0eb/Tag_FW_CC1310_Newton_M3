# OpenEPaperLink firmware for the Solum Newton M3 2.9" BWR (CC1310)

Firmware for the sub-GHz electronic shelf label EL029D3WRA, for use with an
[OpenEPaperLink](https://github.com/OpenEPaperLink/OpenEPaperLink) access point with a sub-GHz radio.

> [!WARNING]
> This firmware is only for the sub-GHz tag with a TI CC1310, not for the 2.4 GHz Newton M3 2.9" with an nRF52811. Both
> report hwType `0x33`, so the access point cannot tell them apart. Never upload a file from this repository to the
> 2.4 GHz tag.

## Hardware

| | |
|---|---|
| Microcontroller | TI CC1310F128 (7x7) |
| Display | 384x168, black/white/red (HINK-E029A07-A1) |
| Display controller | SSD16xx class (potentially SSD1685 driving 168x384 with a 227-byte LUT). Waveform writes shorter than 227 bytes are ignored. |
| Flash | Winbond W25Q80, 1 MB |
| Other | RGB LED, two buttons, NFC (not used) |
| Radio | OpenEPaperLink sub-GHz, 2-GFSK 250 kbaud, channels 100-105 (864-869 MHz) and 200-205 (903-923 MHz). Tested in the 868 MHz band. |

## Installation

Only the first flash needs wires to the board. Later updates are sent over the air by the access point
([Firmware update](#firmware-update-over-the-air)).

### Release downloads

Release files are built transparently by GitHub Actions from the tagged source, with a pinned toolchain and SDK
([build workflow](.github/workflows/build.yml)). The log of each build is public together with the repository.

| File | Use |
|---|---|
| `oepl_solum_m3_29.bin` | first flash through the serial port or with OpenOCD (complete internal flash) |
| `oepl_solum_m3_29.elf` | first flash with TI's tools |
| `oepl_solum_m3_29-ota.bin` | update through the access point |
| `parsers.json` | optional file for the access point |
| `SHA256SUMS` | checksums of the files |

To check a download:

    sha256sum -c --ignore-missing SHA256SUMS
    gh attestation verify oepl_solum_m3_29-ota.bin --repo fl0eb/Tag_FW_CC1310_Newton_M3

The first command detects a damaged download. The second checks the build attestation, which shows that the file was
built by this repository's workflow. Attestations are created for releases of the public repository.

### First flash

There are three ways:

1. **[Serial port](#way-1-serial-port-without-a-ti-programmer):** no TI programmer. A Raspberry Pi or a 3.3 V USB-serial
   adapter and a few thin wires are enough.
2. **[TI's software with a debug probe](#way-2-tis-software-with-a-debug-probe):** the official tools.
3. **[Open source software with a debug probe](#way-3-open-source-software-with-a-debug-probe):** GCC and OpenOCD.

The files from the release page are ready to flash. Building is only needed for your own changes.

#### 1. Open the tag

Take the batteries out, open the case and look at the component side. The debug pads are in the lower left, next to the
two gold antenna contacts.

![Component side of the board with the debug pads marked](docs/newton-m3-board.svg)

The next picture shows the pads. The small lines name the XDS110 signals for ways 2 and 3.

![Enlarged debug pads with the XDS110 signal for each](docs/newton-m3-debug-pads.svg)

> **Warning:** 3.3 V only, never 5 V. Keep the supply stable while flashing. Do not put a current meter in the VBAT wire:
> the voltage drop across it can corrupt the flash write.

#### Way 1: serial port, without a TI programmer

The chip has a serial bootloader in ROM. The stock firmware and this firmware both leave it enabled. The script
[`bootloader/serialflash.py`](bootloader/serialflash.py) needs only Python 3 on Linux.

This method could also be built into the OpenEPaperLink tag flasher, which does not support the CC1310 so far. Its header
already has the signals the bootloader needs: TX, RX, reset and a spare test pin for DIO11.

##### 1. Wire it

Six wires go to the tag. Two of them, DIO11 and RESET_N, have a 1 kOhm resistor in the line.

| Tag pad | Connect to | Resistor |
|---|---|---|
| VBAT | 3.3 V | none |
| GND | GND | none |
| DIO2 (tag RX) | TX of the serial adapter | none |
| DIO3 (tag TX) | RX of the serial adapter | none |
| DIO11 | Raspberry Pi GPIO6 (header pin 31), or GND by hand | 1 kOhm |
| RESET_N | Raspberry Pi GPIO17 (header pin 11), or GND by hand | 1 kOhm |

The resistors limit the current if one end of the wire is high while the other is low.

DIO11 is the pad next to DIO3, grey in the picture. It is also connected to the tag's external flash. Never connect it to
3.3 V.

##### How to enter the bootloader

Do this every time before a `serialflash.py` command in steps 2 and 3. One entry is good for one command only.

1. Connect DIO11 to GND and keep it there.
2. Connect RESET_N to GND for a moment, then let go.
3. Let go of DIO11.

By hand, keep the resistor in the line and touch its free end to GND. With the two wires on a Raspberry Pi 5, these
commands do all three steps instead:

    pinctrl set 6 op dl; pinctrl set 17 op dl; sleep 0.1
    pinctrl set 17 ip pn; sleep 0.3
    pinctrl set 6 no pu

##### 2. Back up the stock firmware

The stock firmware cannot be downloaded again, so read it twice and compare. Replace `/dev/ttyUSB0` with your serial port.

Enter the bootloader, then:

    python3 bootloader/serialflash.py /dev/ttyUSB0 backup stock.bin

Enter the bootloader again, then:

    python3 bootloader/serialflash.py /dev/ttyUSB0 backup stock2.bin

Compare the two files. No output means they are identical:

    cmp stock.bin stock2.bin

##### 3. Flash

Flash only after the two backups have matched. Enter the bootloader again, then:

    python3 bootloader/serialflash.py /dev/ttyUSB0 flash oepl_solum_m3_29.bin

If writing fails, enter the bootloader again and repeat this step. The bootloader could still be reached after a full
erase.

##### 4. Restart

[Restart the tag](#restart-the-tag).

Tested on one tag with a Raspberry Pi 5 and the serial port of a LaunchPad; other 3.3 V USB-serial adapters should work
the same way. The write test used an earlier form of the script, so the published `flash` command has not yet written a
tag.

#### Debug probe for ways 2 and 3

**Programmer:** Ways 2 and 3 require a TI XDS110 debug probe. It is built into many TI LaunchPad development
boards, which are often available second-hand. This project used a LAUNCHXL-CC3235SF. If you are in Germany and have no
programmer, feel free to get in touch by opening an issue in this repository.

In the pad picture above, solid pads are needed, dashed ones are optional (serial log), grey ones stay open.

| Tag pad | XDS110 signal | |
|---|---|---|
| VBAT | 3.3 V | required |
| GND | GND | required |
| TMSC | TMS | required |
| TCKC | TCK | required |
| RESET_N | RESET | recommended |
| DIO3 (tag TX) | RXD | optional, log |
| DIO2 (tag RX) | TXD | optional, log |

Leave DIO11 and DIO21 unconnected.

RESET_N was wired in all tests. The XDS110's reset line did not restart the tag on the test bench.

On a LAUNCHXL-CC3235SF used as the XDS110, pull the RST, TMS and TCK jumpers (plus RXD and TXD for the log) and wire
from the pins on the XDS110 (USB) side. The RXD jumper pin goes to DIO2, the TXD jumper pin to DIO3. Take 3.3 V from
the live pin of the pulled VBAT jumper (J24) and GND from J28. Never use the 5 V jumper (J23).

##### Optional: probe holder instead of soldering to the tag

This holder is a simple aid, not a finished fixture. There are better ways to mount the probes. Thin soldered wires work
just as well.

<img src="docs/probe-mount.png" alt="The probe holder cut open, with one spring probe in a channel" width="250">

3D-print [probe-mount.step](docs/probe-mount.step) (16 x 7.5 x 6 mm) and fit it with spring probes: P50-B1, 0.68 mm
diameter, 16 mm long, 75 g ([the ones used here](https://www.aliexpress.com/item/1005006165528951.html), sold as a pack
of 100). Five probes are needed, or seven with the serial log. The probes are glued into the holes, and thin wires are
soldered to their back ends. The spacing there should also allow Dupont plugs, but this is untested. Put the probes in
the holes that sit over the required pads, following the pad picture above.

#### Way 2: TI's software with a debug probe

Use this on a normal x86 PC. The build uses TI's SDK with the Arm GNU compiler, because TI's own compiler cannot build
this code yet.

##### Build (skip for a release download)

Install TI's SimpleLink CC13x0 SDK 4.20.02.07 and the Arm GNU Toolchain (tested with 14.2), then:

    git clone --recurse-submodules https://github.com/fl0eb/Tag_FW_CC1310_Newton_M3.git
    cd Tag_FW_CC1310_Newton_M3
    make SDK=$HOME/ti/simplelink_cc13x0_sdk_4_20_02_07 CROSS=/path/to/arm-gnu-toolchain/bin/arm-none-eabi-

The result is in `build/`.

##### Back up and flash

Use `DSLite`, the command line tool that comes with [UniFlash](https://www.ti.com/tool/UNIFLASH) and Code Composer Studio
(in CCS: `ccs/ccs_base/DebugServer/bin/DSLite`). [`uniflash/cc1310f128-xds110-cjtag.ccxml`](uniflash/cc1310f128-xds110-cjtag.ccxml)
selects the CC1310F128 and the XDS110 with 2-wire cJTAG. No patch is needed.

Back up the stock firmware first. It cannot be downloaded again. Read it twice and compare (the range length counts
32-bit words):

    DSLite memory -c uniflash/cc1310f128-xds110-cjtag.ccxml --range=0x0,0x8000 --output=stock.bin
    DSLite memory -c uniflash/cc1310f128-xds110-cjtag.ccxml --range=0x0,0x8000 --output=stock2.bin
    cmp stock.bin stock2.bin

Then flash (for your own build, use `build/oepl_solum_m3_29.elf`):

    DSLite flash -c uniflash/cc1310f128-xds110-cjtag.ccxml -s FlashEraseSetting=0 -f -v oepl_solum_m3_29.elf

The same `.ccxml` and `.elf` files should also work in the UniFlash window.

The configuration file was used with TI's tools for the first bring-up of this tag. The current files have not yet been
flashed with DSLite or UniFlash.

#### Way 3: open source software with a debug probe

GCC, the public copy of the SDK and OpenOCD, for machines where TI's tools do not run, such as a Raspberry Pi. This
project was developed on a Raspberry Pi with OpenOCD, and the release files are built with the public SDK copy.

##### Build (skip for a release download)

    git clone --recurse-submodules https://github.com/fl0eb/Tag_FW_CC1310_Newton_M3.git
    cd Tag_FW_CC1310_Newton_M3
    make sdk
    make CROSS=/path/to/arm-gnu-toolchain/bin/arm-none-eabi-

`make sdk` fetches a pinned commit of [TI's Core SDK as published by the Contiki-NG project](https://github.com/contiki-ng/coresdk_cc13xx_cc26xx)
(version 4.10.02, BSD-3-Clause). The release files are built with toolchain 14.2.rel1.

##### Back up and flash

OpenOCD does not support the 2-wire cJTAG connection of the XDS110 without
[a small patch](openocd/xds110-cjtag-2wire.patch). Build it from the root of this repository:

    git clone https://github.com/openocd-org/openocd.git ../openocd
    cd ../openocd
    git checkout 6cd330fa2511e527387f65adea4225a0137b209d
    git apply ../Tag_FW_CC1310_Newton_M3/openocd/xds110-cjtag-2wire.patch
    ./bootstrap && ./configure --enable-xds110 && make
    sudo make install
    cd -

Flashing with these OpenOCD settings was tested from a Raspberry Pi 5 with XDS110 probe firmware 3.0.0.41.

Back up the stock firmware first. It cannot be downloaded again. Read it twice and compare:

    openocd -f openocd/cc13x0-2wire.cfg -c init -c 'dump_image stock.bin 0 0x20000' -c shutdown
    openocd -f openocd/cc13x0-2wire.cfg -c init -c 'dump_image stock2.bin 0 0x20000' -c shutdown
    cmp stock.bin stock2.bin

Then flash your own build:

    make flash

Or the release file:

    openocd -f openocd/cc13x0-2wire.cfg -c init -c halt \
        -c 'flash write_image erase oepl_solum_m3_29.bin 0x0 bin' -c 'verify_image oepl_solum_m3_29.bin 0x0 bin' \
        -c 'mww 0xE000ED0C 0x05FA0004' -c shutdown

#### Restart the tag

After any of the three ways, restart the tag by hand: disconnect the programmer or adapter and power the tag again, or
briefly connect RESET_N to GND. A debug probe's reset pin may also work, but this is not confirmed. A reset sent by the
debugger does not count as a real restart, and the splash screen is skipped.

### Access point

The hwType is `0x33` (`SOLUM_M3_BWR_29`), which OpenEPaperLink uses for the 2.9" Newton M3 black/white/red tags, also
for the 2.4 GHz model with an nRF52811. No files from this repository are needed for it: the standard `33.json` fits this
tag. The access point downloads that file from the OpenEPaperLink repository when its web interface first shows such a
tag.

## Firmware update over the air

1. Build the firmware, or download `oepl_solum_m3_29-ota.bin`.
2. Upload the file to the access point with its file manager (folder icon in the web interface).
3. Open the tag in the web interface, select the content "Firmware update", choose the file and save.

The tag downloads the file at its next check-ins, stores it in the SPI flash, verifies its MD5 and writes it with a small
updater that runs from RAM (`fwupd/`). Settings and customer configuration pages are not changed.

Limits:

- Only the `-ota.bin` file works. The full `.bin` is larger than the 112 KB the tag accepts.
- The battery must be at 2.7 V or more.
- Neither the access point nor the tag checks that a file was built for this hardware. A wrong file leaves the tag
  unusable until it is flashed by wire again (any of the three ways under [First flash](#first-flash)).
- A wired flash is also needed if the flash write is interrupted, or if an update can no longer reach the access point.

## Building

See the build steps of [way 2](#way-2-tis-software-with-a-debug-probe) or [way 3](#way-3-open-source-software-with-a-debug-probe). Another SDK can be selected
with `SDK=<path>`. `make LOG=1` builds with a log on the UART (DIO3, 115200 baud).

## Behaviour

- Boot: after power-on or the reset pin, the stored picture or a splash screen is shown. All 12 channels are scanned
  (4 rounds) and the best one is used. Later scans stay in the band of the access point that was found.
- Check-in: full AvailDataReq (battery, temperature, RSSI/LQI, wake reason), 14 attempts of 200 ms. The tag then sleeps
  for the access point's `nextCheckIn`, otherwise for the standard OpenEPaperLink power-saving average (40 to 600 s).
- Pictures: raw 1 bpp or 2 bpp, or zlib compressed (`zimg.c`), in 4 KB blocks. Each block is checked by sum16,
  written to one of 16 slots of 16 KB in the SPI flash and read back. After the last block the picture is verified
  against its MD5 (the dataVer), and only then is the slot header written. Interrupted downloads resume. Stored
  pictures are shown again without a download.
- Custom pictures: splash screen, lost connection, button 1, button 2.
- Commands: reboot, scan, LED flash, erase pictures. Other data types are acknowledged and ignored.
- Buttons: a press causes an immediate check-in, shows the stored button picture if there is one, and checks in again
  10 s later (100 ms if a stored picture was shown).
- Access point lost (power-saving average reaches 600 s): channel search, one "No access point" screen, then rescans
  every hour for a day, every 2 hours for a day, then daily.
- Battery: no screen refresh below 2400 mV.
- Watchdog: 30 s (reset after about 60 s of active time, paused in standby).

## Refresh modes

The tag's "LUT" setting on the AP selects how a new picture is drawn. Charge of one screen refresh, including panel
start-up, without check-in and download (measured with an INA226 on one tag at 3.22 V and 23 C):

| AP setting | what the tag does | black/white change | changing red number | red banner disappears | red banner appears |
|---|---|---|---|---|---|
| 0 auto (clear) | partial, black/white pulse 3 times | 7.0 mC | 23.0 mC | 16.7 mC | 24.6 mC |
| 1 Always full refresh | the panel's full waveform | 37 mC | 39 mC | 39 mC | 39 mC |
| 2 Fast (no reds) | partial, pulse twice; new red shows black until a full refresh | 5.3 mC | 5.3 mC | 5.3 mC | 5.3 mC |
| 3 Fastest | partial, pulse once | 3.4 mC | 16.7 mC | 11.4 mC | 17.5 mC |

A partial refresh runs one step per kind of colour change, in one panel power-up, and skips empty ones: clear red
(back-and-forth pulse, then white; also black pixels that turn red), black/white, add red. Each step drives only its
own pixels, plus the unchanged white pixels next to them against outlines (`halo.h`). The red pulse is shorter in
"Fastest" than in "Clear" to save battery: large red areas stay close to a full refresh, thin red text comes out
paler. The clearing and red pulses are matched so the drive balances over a white-red-white cycle.

The full waveform is also used for the first picture after a boot, below 10 C, and after a text screen or a failed
update. The tag keeps no update count of its own: as with other OEPL tags the AP decides when a full refresh is due
(it asks for one with the first picture after 3 am), and that removes ghosting that has built up.

The waveform tables were written for this panel (`src/hal.c`) and have been tuned on a few units only.

## Failed refreshes

A weak coin cell can collapse under the refresh load, and the panel then stays busy. The tag waits (60 s at 20 C and
above, longer when colder, at most 90 s), resets the panel, rests 60 s and redraws once. If that fails too, it tries the
stored picture once more on a later wake-up, only with the cell above 2.8 V. This retry is counted in flash, so a reboot
does not start it again. If the tag was reset in the middle of a refresh, it redraws the stored picture once at boot. A refresh that finished is
never redone because the supply dipped: that would cost another full refresh on a struggling cell.

## Diagnostics

Off after flashing and free while off. One stored switch turns on both parts with the tag command `0x51` (on) or `0x50`
(off), for example from the AP with content mode 17 and `{"cmd":"81"}` or `{"cmd":"80"}`. The green LED blinks once when
the switch changed.

- Refresh log: internal flash page `0x1E000`, two 8-byte records per refresh, read over the debug port.
- Exception list: internal flash page `0x1C000`, 16-byte records, written only on anomalies (busy timeout, weak supply,
  redo, reset during a refresh, retry). Unacknowledged exceptions are sent to the AP as OEPL tag return data (parser id
  `0x5C`). `ap/parsers.json` is meant to be copied to the AP as `/parsers.json` (if the AP already has that file, add the
  inner `[{ ... }]` element to its list); it has not been tried on a real AP.

The parser names the counters of the tag and its newest exception (`last_*`); the three older records in the same
message are not decoded. The AP makes the fields available as template variables `<MAC>.name`. Codes:

| field | values |
|---|---|
| `last_kind` | 1 busy timeout, 2 weak supply, 3 redo, 4 reset during a refresh, 5 gave up, 6 later retry |
| `boot_rc`, `last_rc` | cause of the last reset: 0 power-on, 1 reset pin, 2 brownout, 3 watchdog, 4 software, 5 other |
| `last_path` | 0 full refresh; partial refresh step: 1 black/white, 3 clear red, 4 add red. A full refresh of a text screen also reads 4 |

## Low power

Between check-ins the CC1310 is in standby (RTC), the radio is closed, the SPI flash is in deep power-down, the
panel is in deep sleep, every unused IO has its input buffer off and a defined pull, the NFC power switch is
released and the UART is powered only while printing.

## CC1310 pin usage

What each I/O pin (DIO) of the CC1310 is connected to on this tag.

| DIO | use |
|---|---|
| 2 / 3 | UART RX / TX (debug) |
| 8 / 9 / 10 | SPI MISO / MOSI / CLK (shared) |
| 11 | flash CS (also bootloader backdoor) |
| 12 / 13 / 14 / 15 / 20 | EPD BS1 / BUSY / RST / DC / CS |
| 16 / 17 / 18 | LED green / red / blue, active low |
| 26 / 27 | buttons BUTTON1 (bottom left) / BUTTON2 (bottom right), active low, pull-up |
| 4 / 5 / 24 / 25 | NFC FD / power / SDA / SCL (not used) |
| 23 | button common, driven low |
| 21 / 22 | unknown, kept in the stock state |

## Development and verification

This firmware was developed and optimized with [Claude Code](https://claude.com/claude-code). Changes were verified on
hardware, with a camera for the display output and two INA226 sensors for power measurements.

Test setup:

- Tag EL029D3WRA powered and programmed by the XDS110 probe of a TI LaunchPad (2-wire cJTAG).
- Two INA226 sensors in series in the supply line (10 ohm shunt for small currents, 2 ohm for large ones), read over
  I2C by a Raspberry Pi 5.
- A Raspberry Pi GPIO on the reset pin and a USB camera facing the panel.
- Test pictures sent through an OpenEPaperLink access point.

Method:

- After each change the firmware was flashed, the tag was reset or sent a picture, current and voltage were recorded and
  the panel was photographed. The results were compared with the previous version.
- A weak coin cell was simulated with a resistor of 68 to 100 ohm in the supply line.
- The INA226 sensors were normally removed from the supply line for flashing.

The tests cover a few tags at room temperature. They do not qualify the firmware over temperature, battery age or panel
batches.

Most tests used builds made with TI's SimpleLink CC13x0 SDK 4.20.02.07. A build with the public SDK named under
[way 3](#way-3-open-source-software-with-a-debug-probe) was checked on one tag: installation through the access point, compressed
downloads, full and partial refreshes and sleep current.

Google's Antigravity (Gemini) contributed part of the display drive settings (gate voltages and booster).

## Acknowledgements

| Project | Contribution |
|---|---|
| [Tag_FW_CC13xx](https://github.com/skiphansen/Tag_FW_CC13xx) by Skip Hansen | Starting point of this work: OpenEPaperLink on CC13xx tags |
| [OpenEPaperLink](https://github.com/OpenEPaperLink/OpenEPaperLink) | Protocol, access point and definitions (`shared/`) |
| [Tag_FW_zbs243](https://github.com/OpenEPaperLink/Tag_FW_zbs243) | Reference for check-ins, power saving, channel search and tag return data |
| [Tag_FW_nRF52811](https://github.com/OpenEPaperLink/Tag_FW_nRF52811) | Reference for button handling and custom pictures |
| [Tag_FW_EFR32xG22](https://github.com/OpenEPaperLink/Tag_FW_EFR32xG22) | Reference for the protocol handling |
| [Shared_Tag_CPP_Libraries](https://github.com/OpenEPaperLink/Shared_Tag_CPP_Libraries) | MD5 implementation |
| [solum-epaper](https://github.com/DocBigs-Lab/solum-epaper) by DocBigs-Lab | Independent work on the same panel: geometry, markings and controller identification |
| [GxEPD2](https://github.com/ZinggJM/GxEPD2) by Jean-Marc Zingg | SSD16xx drivers, used to narrow down the display controller |
| [coresdk_cc13xx_cc26xx](https://github.com/contiki-ng/coresdk_cc13xx_cc26xx) by Contiki-NG | Public copy of TI's Core SDK used for the build |

## Licence

Copyright (c) 2026 fl0eb. Licensed under [CC BY-NC-SA 4.0](LICENSE): sharing and adaptation are permitted for
non-commercial purposes, with attribution and under the same licence. Third-party code and data keep their own licences,
listed in [NOTICES.md](NOTICES.md); the OpenOCD patch in `openocd/` is GPL-2.0-or-later, as OpenOCD is.
