OpenEPaperLink firmware for the Solum Newton M3 2.9" BWR tag EL029D3WRA (TI CC1310, sub-GHz), version 1.0.
The hwType `0x5B` is proposed and not yet confirmed by OpenEPaperLink.

- Check-in and power saving as in the standard OpenEPaperLink tags
- Raw and zlib compressed pictures, partial refreshes
- Updates over the air through the access point
- Optional diagnostics

| File | Use |
|---|---|
| `oepl_solum_m3_29.bin` | first flash through the serial port or with OpenOCD |
| `oepl_solum_m3_29.elf` | first flash with TI's tools |
| `oepl_solum_m3_29-ota.bin` | update through the access point |
| `5B.json`, `parsers.json` | files for the access point |
| `SHA256SUMS` | checksums |

See [First flash](https://github.com/fl0eb/Tag_FW_CC1310_Newton_M3#first-flash) before flashing. The files are built by
GitHub Actions from the tagged commit.

**Testing:** a GitHub build of this code under its earlier version number 13 was checked on one tag: installation through
the access point, compressed downloads, full and partial refreshes and sleep current. This 1.0 build, which differs in
the version number and source comments, has not been run on a tag.
