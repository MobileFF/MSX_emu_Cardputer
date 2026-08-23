set(IDF_TARGET esp32s3)

set(SDKCONFIG_DEFAULTS
    boards/sdkconfig.base
    boards/sdkconfig.ble
    boards/ESP32_GENERIC_S3/sdkconfig.board
    boards/sdkconfig.240mhz
    ${MICROPY_BOARD_DIR}/sdkconfig.partition_only
    ${MICROPY_BOARD_DIR}/sdkconfig.coredump_only
    ${MICROPY_BOARD_DIR}/sdkconfig.no_bt
    ${MICROPY_BOARD_DIR}/sdkconfig.skip_validate_poweron
)
# sdkconfig.240mhz (added for this MSX port, 2026-08-22 perf pass): the
# built-in ESP32_GENERIC_S3 board default left CPU_FREQ at 160MHz even
# though the ESP32-S3 supports 240MHz — confirmed via the actual build's
# generated sdkconfig (CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ_160=y). MicroPython
# ships boards/sdkconfig.240mhz for exactly this, already used by several
# other S3 boards including the sibling M5STACK_ATOM. +50% CPU clock for
# the Z80 interpreter loop (SPI clock to the LCD is generated separately
# and unaffected). See msx_emu_cardputer/README.md's performance section.
# sdkconfig.no_bt (added for this MSX port): disables Bluetooth/BLE, which
# boards/sdkconfig.ble above turns on by default. The sibling
# PB-1000_emu_cardputer project traced an intermittent power-on-reset hang
# on this exact board to BLE/NimBLE being enabled — see
# msx_emu_cardputer/doc/cardputer_gotchas.md item 4. Listed last so it
# overrides sdkconfig.ble's CONFIG_BT_* settings.
#
# sdkconfig.skip_validate_poweron (added for this MSX port): fixes a
# SEPARATE cold-power-on-only boot hang (JTAG-verified root cause: the
# bootloader's SHA256 image validation on true POR, done as one large
# 80MHz flash read before the flash chip's power/oscillator has settled —
# see msx_emu_cardputer/memo/hangup_cause_memo.txt). Required in addition
# to sdkconfig.no_bt above, not instead of it — both fixes were needed
# together on this exact board/chip.
# NOTE: a boards/M5STACK_CARDPUTER/sdkconfig.board + custom partitions.csv
# adding CONFIG_ESP_COREDUMP_ENABLE_TO_FLASH were tried here (2026-07-26)
# to diagnose an intermittent crash, but the resulting firmware never
# reached native USB CDC (stuck presenting the ROM's USB-Serial/JTAG
# interface indefinitely after every reset) — a regression, not a fix.
# Reverted. See project memory / doc/cardputer_guide.md before retrying;
# the files are still present in this directory (sdkconfig.board,
# partitions.csv) but are not referenced above.
#
# 2026-07-28 bisection step 1/2: re-add ONLY the custom partition table
# (sdkconfig.partition_only, no coredump flags) to isolate whether the
# partition-table layout change itself is what breaks boot, independent
# of the coredump-to-flash feature. sdkconfig.board (full coredump
# config) remains unreferenced for now.

# ESP32-S3FN8 has no PSRAM (8MB flash only), leaving a very small
# MicroPython GC heap (~100KB). The PB-1000 emulator's Python modules
# (pb1000.py alone compiles to ~29KB of bytecode) were originally
# designed for the Pico 2 W's 520KB SRAM; loading them as .mpy files from
# the filesystem still allocates their code objects/constants into that
# tiny heap at import time, which isn't enough headroom left over for ROM
# loading and runtime buffers. Freezing them into the firmware image
# instead keeps their bytecode in flash (XIP), out of the GC heap.
set(MICROPY_FROZEN_MANIFEST ${MICROPY_BOARD_DIR}/manifest.py)
