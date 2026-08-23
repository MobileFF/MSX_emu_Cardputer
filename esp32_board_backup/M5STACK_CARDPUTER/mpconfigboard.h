#ifndef MICROPY_HW_BOARD_NAME
#define MICROPY_HW_BOARD_NAME               "M5Stack Cardputer"
#endif
#define MICROPY_HW_MCU_NAME                 "ESP32-S3FN8"

// StampS3 module: no PSRAM, 8MB flash.

// Shared with the Cardputer-ADV's TCA8418 keyboard I2C bus / ES8311 codec
// bus (G8=SDA, G9=SCL). On the standard Cardputer these two GPIOs are
// instead used as 74HC138 keyboard-matrix address lines (see the PB-1000
// emulator's keyboard driver), so machine.I2C(0) is only meaningful when
// running as Cardputer-ADV.
#define MICROPY_HW_I2C0_SCL                 (9)
#define MICROPY_HW_I2C0_SDA                 (8)

// MSX emulation has no use for Bluetooth, and the sibling
// PB-1000_emu_cardputer project traced an intermittent power-on-reset hang
// on this same board to BLE/NimBLE being enabled by default (see
// msx_emu_cardputer/doc/cardputer_gotchas.md item 4). sdkconfig.no_bt
// (CONFIG_BT_ENABLED=n) disables the underlying ESP-IDF BT stack, but
// ports/esp32/mpconfigport.h unconditionally sets MICROPY_PY_BLUETOOTH=1
// unless a board already #defines it — without this, the Makefile still
// tries to compile extmod/nimble/modbluetooth_nimble.c against NimBLE
// headers that sdkconfig.no_bt just made unavailable, which fails the
// build outright ("host/ble_hs.h: No such file or directory"). Both
// halves of this fix (this define AND sdkconfig.no_bt) are required
// together.
#define MICROPY_PY_BLUETOOTH                (0)
