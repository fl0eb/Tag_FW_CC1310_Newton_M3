# OEPL firmware for the Solum M3 2.9" BWR (CC1310). Any Linux host, x86-64 or arm64.
#   make sdk            fetch TI's Core SDK (BSD-3-Clause copy, pinned commit) into coresdk/
#   make                release build in build/, no logging
#   make LOG=1          debug build, log on the UART (DIO3, 115200)
#   make flash          patched OpenOCD + XDS110 (see README); only on a stable supply
# Toolchain: Arm GNU Toolchain 14.2.rel1 (arm-none-eabi). CROSS=path/arm-none-eabi- selects it.
SDK        ?= coresdk
SDK_URL    ?= https://github.com/contiki-ng/coresdk_cc13xx_cc26xx
SDK_COMMIT ?= 0d78d3280357416a5c0388148cda13717c9ffaa5
CROSS      ?= arm-none-eabi-
CC          = $(CROSS)gcc
NAME        = oepl_solum_m3_29
SRCS        = main.c board.c hal.c radio.c proto.c zimg.c display.c smartrf_settings.c ccfg_solum.c md5.c
BUILD      ?= build
OBJS        = $(addprefix $(BUILD)/,$(SRCS:.c=.o))

ifeq ($(LOG),1)
DEFS = -DLOG_ENABLE=1
else
DEFS = -DLOG_ENABLE=0
endif

CFLAGS  = -Isrc -I$(BUILD) -Ishared -DDeviceFamily_CC13X0 $(DEFS) $(CFLAGS_EXTRA) \
    -I$(SDK)/source -I$(SDK)/kernel/nortos \
    -mcpu=cortex-m3 -mthumb -mfloat-abi=soft -std=gnu99 -O2 -g \
    -ffunction-sections -fdata-sections -Wall -Wno-unused-function

LDFLAGS = -mcpu=cortex-m3 -mthumb -nostartfiles -specs=nano.specs -eresetISR \
    -Wl,-T,src/solum_m3_29.lds -Wl,--gc-sections -Wl,-Map,$(BUILD)/$(NAME).map \
    -L$(SDK)/source -L$(SDK)/kernel/nortos

LIBS    = -l:ti/drivers/rf/lib/rf_multiMode_cc13x0.am3g \
    -l:ti/drivers/lib/drivers_cc13x0.am3g \
    -l:lib/nortos_cc13x0.am3g \
    -l:ti/devices/cc13x0/driverlib/bin/gcc/driverlib.lib \
    -lgcc -lc -lm -lnosys

all: $(BUILD)/$(NAME).elf $(BUILD)/$(NAME).bin $(BUILD)/$(NAME)-ota.bin

sdk:
	git init -q $(SDK)
	git -C $(SDK) fetch -q --depth 1 $(SDK_URL) $(SDK_COMMIT)
	git -C $(SDK) checkout -q FETCH_HEAD

# The firmware updater runs from RAM: it is linked on its own and embedded in the firmware as a byte array.
FWUPD_CFLAGS = -mcpu=cortex-m3 -mthumb -Os -ffreestanding -fno-builtin -nostdlib -ffunction-sections \
    -fdata-sections -DDeviceFamily_CC13X0 -I$(SDK)/source -I$(SDK)/source/ti/devices/cc13x0

$(BUILD)/fwupd.elf: fwupd/fwupd.c fwupd/fwupd.ld Makefile | $(BUILD)
	@echo CC $<
	@$(CC) $(FWUPD_CFLAGS) -c $< -o $(BUILD)/fwupd.o
	@$(CC) -mcpu=cortex-m3 -mthumb -nostartfiles -nostdlib -Wl,--gc-sections -Wl,-T,fwupd/fwupd.ld -Wl,--no-warn-rwx-segments \
	    $(BUILD)/fwupd.o \
	    $(SDK)/source/ti/devices/cc13x0/driverlib/bin/gcc/driverlib.lib -lgcc -o $@

$(BUILD)/fwupd_blob.h: $(BUILD)/fwupd.elf
	@$(CROSS)objcopy -O binary $< $(BUILD)/fwupd.bin
	@{ echo 'static const uint8_t fwupd_blob[] = {'; od -An -v -tx1 $(BUILD)/fwupd.bin | sed 's/ \(..\)/0x\1,/g'; \
	   echo '};'; echo 'static const uint32_t fwupd_blob_len = sizeof(fwupd_blob);'; } > $@

$(BUILD)/proto.o: $(BUILD)/fwupd_blob.h

$(BUILD):
	@mkdir -p $@

$(BUILD)/%.o: src/%.c src/*.h Makefile | $(BUILD)
	@echo CC $<
	@$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/$(NAME).elf: $(OBJS) src/solum_m3_29.lds
	@echo LD $@
	@$(CC) $(LDFLAGS) $(OBJS) -Wl,--start-group $(LIBS) -Wl,--end-group -o $@
	@$(CROSS)size $@

# the whole internal flash including the CCFG: for the first flash
$(BUILD)/$(NAME).bin: $(BUILD)/$(NAME).elf
	@$(CROSS)objcopy -O binary --gap-fill 0xff $< $@

# the application only, for an update through the access point: a multiple of 4 bytes, at most 112 KB
$(BUILD)/$(NAME)-ota.bin: $(BUILD)/$(NAME).elf
	@$(CROSS)objcopy -O binary --gap-fill 0xff --remove-section=.ccfg $< $@
	@truncate -s %4 $@
	@test $$(stat -c %s $@) -le 114688 || { echo "$@ is larger than 112 KB"; rm $@; exit 1; }

# OpenOCD with openocd/xds110-cjtag-2wire.patch: XDS110 probe, 2-wire cJTAG. Programs, verifies and resets.
OPENOCD ?= openocd -f openocd/cc13x0-2wire.cfg
flash: $(BUILD)/$(NAME).bin
	$(OPENOCD) -c init -c halt -c 'flash write_image erase $< 0x0 bin' -c 'verify_image $< 0x0 bin' \
	    -c 'mww 0xE000ED0C 0x05FA0004' -c shutdown

probe:
	$(OPENOCD) -c init -c targets -c shutdown

clean:
	rm -rf $(BUILD)
.PHONY: all sdk flash probe clean
