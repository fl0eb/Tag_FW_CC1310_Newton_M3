#!/usr/bin/env python3
"""Back up or flash the tag through the CC1310 ROM serial bootloader. Python 3 standard library only (Linux).

    serialflash.py PORT backup OUT.bin     read the whole flash (128 KB) into OUT.bin
    serialflash.py PORT flash IMAGE.bin    erase, write a full 128 KB image, check it and reset

Start the bootloader before EACH command: hold DIO11 low, pulse RESET_N low, release both.
UART: adapter TX to DIO2, adapter RX to DIO3, 115200 baud, 3.3 V signals only.
"""
import os
import select
import struct
import sys
import termios
import time
import zlib

FLASH_SIZE = 0x20000
BL_CONFIG_AT = 0x1FFD8        # CCFG word that controls the ROM bootloader
BL_CONFIG = 0xC5FE0BC5        # enabled, backdoor on DIO11, active low (stock and this firmware)

PING, DOWNLOAD, GET_STATUS, SEND_DATA, RESET = 0x20, 0x21, 0x23, 0x24, 0x25
CRC32, CHIP_ID, MEMORY_READ, BANK_ERASE = 0x27, 0x28, 0x2A, 0x2C
ACK, SUCCESS = b"\x00\xcc", 0x40


class Bootloader:
    def __init__(self, port):
        self.fd = os.open(port, os.O_RDWR | os.O_NOCTTY)
        a = termios.tcgetattr(self.fd)
        a[0] = a[1] = a[3] = 0
        a[2] = termios.CS8 | termios.CREAD | termios.CLOCAL
        a[4] = a[5] = termios.B115200
        termios.tcsetattr(self.fd, termios.TCSANOW, a)

    def read(self, n, timeout=1.0):
        buf, end = b"", time.time() + timeout
        while len(buf) < n:
            if not select.select([self.fd], [], [], max(0, end - time.time()))[0]:
                break
            buf += os.read(self.fd, n - len(buf))
        return buf

    def read_ack(self, timeout):
        end = time.time() + timeout
        while time.time() < end:
            b = self.read(1, end - time.time())
            if b == b"\xcc":
                return
            if b == b"\x33":
                raise IOError("the bootloader rejected a command")
        raise IOError("no answer from the bootloader")

    def connect(self):
        for _ in range(5):
            termios.tcflush(self.fd, termios.TCIOFLUSH)
            os.write(self.fd, b"\x55\x55")          # automatic baud rate detection
            try:
                self.read_ack(0.5)
                break
            except IOError:
                time.sleep(0.2)
        else:
            sys.exit("No bootloader found. Start it (DIO11 low during a reset) and check the UART wires.")
        self.command(PING)
        self.command(CHIP_ID)
        print("connected, chip id %s" % self.response().hex())

    def command(self, code, data=b"", timeout=1.0):
        packet = bytes([code]) + data
        os.write(self.fd, bytes([len(packet) + 2, sum(packet) & 0xFF]) + packet)
        self.read_ack(timeout)

    def response(self):
        size = b"\x00"
        while size == b"\x00":
            size = self.read(1)
        head = self.read(1)
        if not size or not head:
            raise IOError("incomplete answer")
        data = self.read(size[0] - 2)
        os.write(self.fd, ACK)
        if len(data) != size[0] - 2 or sum(data) & 0xFF != head[0]:
            raise IOError("damaged answer")
        return data

    def check_status(self, step):
        self.command(GET_STATUS)
        status = self.response()[0]
        if status != SUCCESS:
            sys.exit("%s failed, status 0x%02x" % (step, status))

    def crc(self):
        self.command(CRC32, struct.pack(">III", 0, FLASH_SIZE, 0), timeout=5)
        return struct.unpack(">I", self.response())[0]


def backup(bl, path):
    data = bytearray()
    for addr in range(0, FLASH_SIZE, 128):
        bl.command(MEMORY_READ, struct.pack(">IBB", addr, 0, 128), timeout=2)
        block = bl.response()
        if len(block) != 128:
            sys.exit("short read at 0x%05x" % addr)
        data += block
        if addr % 0x4000 == 0:
            print("  read 0x%05x" % addr, flush=True)
    if bl.crc() != zlib.crc32(data):
        sys.exit("checksum mismatch, nothing saved")
    with open(path, "xb") as f:
        f.write(data)
    print("saved %s, checksum matches" % path)


def flash(bl, image):
    print("erasing")
    bl.command(BANK_ERASE, timeout=10)
    bl.check_status("erase")
    bl.command(DOWNLOAD, struct.pack(">II", 0, FLASH_SIZE))
    bl.check_status("download")
    for addr in range(0, FLASH_SIZE, 248):
        bl.command(SEND_DATA, image[addr:addr + 248], timeout=3)
        bl.check_status("write at 0x%05x" % addr)
        if addr % (248 * 66) == 0:
            print("  write 0x%05x" % addr, flush=True)
    if bl.crc() != zlib.crc32(image):
        sys.exit("checksum mismatch after writing. Start the bootloader again and repeat.")
    bl.command(RESET)
    print("written, checksum matches, tag reset")


def main():
    if len(sys.argv) != 4 or sys.argv[2] not in ("backup", "flash"):
        sys.exit(__doc__)
    port, action, path = sys.argv[1:]
    if action == "backup" and os.path.exists(path):
        sys.exit("%s already exists" % path)
    if action == "flash":
        with open(path, "rb") as f:
            image = f.read()
        # refuse anything that is not a full image, or that would lock out the serial bootloader
        if len(image) != FLASH_SIZE or struct.unpack_from("<I", image, BL_CONFIG_AT)[0] != BL_CONFIG:
            sys.exit("%s is not a full 128 KB image with the serial bootloader enabled (do not use -ota.bin)" % path)
    bl = Bootloader(port)
    bl.connect()
    if action == "backup":
        backup(bl, path)
    else:
        flash(bl, image)


if __name__ == "__main__":
    try:
        main()
    except OSError as e:
        sys.exit("error: %s" % e)
