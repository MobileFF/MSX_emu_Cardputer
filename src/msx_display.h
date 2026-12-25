/*
 * msx_display.h — Cardputer ST7789V2 display blit for the MSX emulator.
 *
 * Downscales the MSX's native 256x192 4bpp palette-indexed framebuffer
 * (see msx_core.h's MSX_FRAMEBUF_SIZE) to the Cardputer's full 240x135
 * physical screen and streams it over SPI. This module owns the ESP-IDF
 * SPI2_HOST bus/device for the per-frame blit only — panel reset + one-
 * time init (SWRESET/SLPOUT/PIXFMT/MADCTL/INVON/DISPON) is still done in
 * Python via mp/st7789_cardputer.py, exactly as before.
 *
 * REQUIRED handoff sequence (found empirically, 2026-08-22 — see
 * doc/cardputer_gotchas.md): both mp/st7789_cardputer.py's machine.SPI
 * object and this module's own ESP-IDF spi_bus_initialize() claim the
 * SAME physical peripheral (SPI2_HOST). Whichever claims it first wins;
 * the loser either silently no-ops (this module tolerates
 * ESP_ERR_INVALID_STATE from spi_bus_initialize()) or raises "SPI host
 * already in use" (machine.SPI). If machine.SPI's claim wins, the bus's
 * max_transfer_sz stays whatever machine.SPI set — too small for this
 * module's ~9.6KB row-batch transfers, which then fail with
 * ESP_ERR_INVALID_ARG (small command transfers like CASET/RAMWR still
 * fit and succeed, which made this confusing to diagnose: setup_display()
 * reports success, only the bulk pixel transfer silently fails).
 * Therefore: after using mp/st7789_cardputer.py's ST7789Cardputer for the
 * one-time reset+init, the caller MUST call the machine.SPI object's own
 * .deinit() to release SPI2_HOST before calling msx_display_setup() /
 * msxdisp.setup_display() — only then does this module get a clean,
 * uncontested bus with its own max_transfer_sz. Do not reconstruct/reuse
 * that machine.SPI object afterward on the same bus while this module is
 * active.
 *
 * Modeled on the sibling PB-1000_emu_cardputer project's lcd_controller.c
 * ESP32 SPI path (spi_device_polling_transmit over a pre-created
 * spi_device_handle_t, CS auto-managed by the ESP-IDF driver via
 * spics_io_num) and its fractional nearest-neighbor scale_num/scale_den
 * algorithm — generalized here to independent X/Y ratios (240/256 and
 * 135/192) since, unlike PB-1000, this port's source and target aspect
 * ratios differ.
 */
#ifndef MSX_DISPLAY_H
#define MSX_DISPLAY_H

#include <stdint.h>
#include <stdbool.h>

#define MSX_DISPLAY_SRC_W   256
#define MSX_DISPLAY_SRC_H   192
#define MSX_DISPLAY_OUT_W   240
#define MSX_DISPLAY_OUT_H   135

/* GRAM offset quirk of the Cardputer's ST7789V2 panel — see
 * mp/st7789_cardputer.py's module docstring (PANEL_X_OFFSET/Y_OFFSET).
 * Must match that file's values exactly (both address the same physical
 * panel's GRAM window). */
#define MSX_DISPLAY_PANEL_X_OFFSET 40
#define MSX_DISPLAY_PANEL_Y_OFFSET 53

/* One-time setup: spi_dev is an already-created ESP-IDF spi_device_handle_t
 * (see modmsx_display.c's msxdisp.setup_display(), which owns the
 * spi_bus_initialize()/spi_bus_add_device() calls — CS is handled
 * automatically by the ESP-IDF driver via spics_io_num, never touched
 * directly here). dc_pin is the D/C GPIO, toggled manually for every
 * command/data transfer. Call after the panel has been reset+initialized
 * via mp/st7789_cardputer.py AND that driver's machine.SPI object has
 * been .deinit()'d — see the required handoff sequence in the header
 * comment above. */
void msx_display_setup(void *spi_dev, uint8_t dc_pin);

/* Downscale fb (MSX_FRAMEBUF_SIZE = 24576 bytes, 4bpp packed 2px/byte,
 * high nibble = even x) to the full 240x135 screen using fractional
 * nearest-neighbor sampling, convert each pixel through the 16-entry
 * palette (pal565, 32 bytes — already byte-swapped for direct wire order,
 * see msx_core.c's rgb888_to_565be()), and stream the result over SPI.
 * No-op if msx_display_setup() hasn't been called yet. */
void msx_display_render(const uint8_t *fb, const uint8_t *pal565);

/* Automatic render on CPU core 0 (2026-12-24 — see msx_display.c's
 * render task comment): every `every`-th emulated frame is handed to a
 * core-0 task the moment its last visible line is done (msx_frame_hook);
 * a frame is skipped if the previous render hasn't finished. 0 = off
 * (the default; msx_display_render() keeps working either way). Turning
 * it off doesn't wait for a render in progress — msx_display_render()
 * and msx_display_quiesce() do. false if the task couldn't be created. */
bool msx_display_set_auto(uint32_t every);

/* Turn auto render off and wait for any render in progress to finish. */
void msx_display_quiesce(void);

/* Frames drawn / skipped (previous render still busy) by auto render. */
void msx_display_get_stats(uint32_t *rendered, uint32_t *skipped);

#endif /* MSX_DISPLAY_H */
