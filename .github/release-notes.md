OpenEPaperLink firmware for the Solum Newton M3 2.9" BWR tag EL029D3WRA (TI CC1310, sub-GHz), version 1.1.

**Changes since 1.0**

- The hwType is `0x33`, as in other OpenEPaperLink firmware for this tag, instead of `0x5B`. The access point needs no `5B.json` any more.

A tag with version 1.0 can be updated through the access point.

| File | Use |
|---|---|
| `oepl_solum_m3_29.bin` | first flash through the serial port or with OpenOCD |
| `oepl_solum_m3_29.elf` | first flash with TI's tools |
| `oepl_solum_m3_29-ota.bin` | update through the access point |
| `parsers.json` | optional file for the access point |
| `SHA256SUMS` | checksums |

See [First flash](https://github.com/fl0eb/Tag_FW_CC1310_Newton_M3#first-flash) before flashing. The files are built by
GitHub Actions from the tagged commit.

**Testing:** checked on one tag before tagging: update from 1.0 (hwType `0x5B`) through the access point, then a
compressed picture with the access point's `33.json`; an nRF52811 update file offered by the access point was refused.
