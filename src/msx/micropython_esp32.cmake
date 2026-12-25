# micropython_esp32.cmake
#
# MSX1 emulator — M5Stack Cardputer (ESP32-S3) MicroPython C module build
# configuration.
#
# Usage (from a MicroPython ports/esp32 build):
#   make BOARD=M5STACK_CARDPUTER \
#     USER_C_MODULES=<path>/src/msx/micropython_esp32.cmake
#
# This is the ESP32 counterpart to the Pico 2 build's micropython_msx.cmake
# (../../MSX_emu_pico2/src/msx/micropython_msx.cmake). It intentionally does
# NOT include the RP2040 USB-host sources (modusb_host.c / usb_host_core.c /
# hcd_pio_usb_custom.c): the Cardputer port drops USB-host keyboard support
# in favour of the built-in physical keyboard (see mp/cardputer_keyboard.py
# and doc/cardputer_gotchas.md).
#
# STATUS: msx_core.c/modmsx.c have had their RP2040-SDK-coupled hardware
# layer (ILI9341/ST7796 SPI+DMA display, HDMI bridge, PWM audio) removed,
# and the framebuffer changed from a 192KB double-buffered RGB565 array to
# a single 24KB 4bpp palette-indexed one (msx.get_framebuf_view() +
# msx.get_palette565_view()) — see the porting plan's Phase 3 and
# doc/cardputer_gotchas.md. The Cardputer display-blit module (msxdisp,
# 256x192 -> 240x135 downscale to the ST7789V2) is included below and
# CONFIRMED WORKING on real hardware (2026-08-22) — see
# doc/cardputer_gotchas.md item 4.7 for a required Python-side handoff
# step (machine.SPI must be .deinit()'d before msxdisp.setup_display()).
# Still missing (not yet in this cmake file): I2S audio consumption, and
# the Cardputer keyboard/SD/menu Python glue (mp/ — separate from this
# cmake file).

add_library(msx_lib INTERFACE)

target_sources(msx_lib INTERFACE
    # MSX system — Z80/VDP/PSG core + MicroPython binding, ESP32-adapted
    ${CMAKE_CURRENT_LIST_DIR}/msx_core.c
    ${CMAKE_CURRENT_LIST_DIR}/modmsx.c
    # Mega ROM in the "msxcart" flash partition (esp_partition_mmap)
    ${CMAKE_CURRENT_LIST_DIR}/cart_flash.c

    # Z80 CPU core (superzazu/z80, MIT) — portable, unmodified from Pico 2
    ${CMAKE_CURRENT_LIST_DIR}/z80/z80.c

    # TMS9918A VDP (visrealm/vrEmuTms9918, MIT) — portable, unmodified
    ${CMAKE_CURRENT_LIST_DIR}/tms9918/vrEmuTms9918.c

    # AY-3-8910 PSG (digital-sound-antiques/emu2149, MIT) — portable, unmodified
    ${CMAKE_CURRENT_LIST_DIR}/emu2149/emu2149.c

    # Cardputer display-blit module: 4bpp-indexed framebuf -> palette565[]
    # -> RGB565, fractional nearest-neighbor downscale 256x192 -> 240x135,
    # streamed to the ST7789V2 over SPI2_HOST. ESP32-only (Cardputer-only
    # project, no cross-platform stub needed).
    ${CMAKE_CURRENT_LIST_DIR}/../msx_display.c
    ${CMAKE_CURRENT_LIST_DIR}/../modmsx_display.c
)

target_include_directories(msx_lib INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}
    ${CMAKE_CURRENT_LIST_DIR}/..
)

# vrEmuTms9918 needs to know it is being linked statically (same as Pico 2
# build — see micropython_msx.cmake).
target_compile_definitions(msx_lib INTERFACE
    VR_EMU_TMS9918_STATIC
)

# CRITICAL — see doc/cardputer_gotchas.md "ESP_PLATFORM未定義バグ".
# The same .c file gets compiled twice under different MicroPython/ESP-IDF
# CMake targets (esp-idf/main vs. the top-level micropython.elf target used
# for e.g. QSTR extraction), and only the esp-idf/main path defines
# ESP_PLATFORM by default. If the other (stub) object is the one that wins
# the link, any #ifdef ESP_PLATFORM hardware path in this module's .c files
# silently compiles to a no-op — no build error, no crash, just "nothing
# happens" at runtime. This nearly cost a full debugging session on the
# sibling PB-1000_emu_cardputer project. Defining it unconditionally here
# (this cmake file is ESP32-only, see header comment above) makes every
# compile of these sources produce the real implementation regardless of
# which target's object wins the link.
target_compile_definitions(msx_lib INTERFACE
    ESP_PLATFORM
)

target_link_libraries(usermod INTERFACE
    msx_lib
)
