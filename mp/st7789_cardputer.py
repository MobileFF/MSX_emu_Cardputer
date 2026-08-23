"""
ST7789V2 driver for the M5Stack Cardputer's built-in 1.14in 240x135 LCD.

Mirrors the ili9341.py / st7796.py driver shape: this class only performs
the one-time panel reset + register init (and provides a Python fallback
fill_rect/clear) over machine.SPI/Pin. The hot redraw path is handed off to
the lcd_c C module (lcd_controller_c.py's _auto_setup_hw()), which owns its
own ESP-IDF spi_master bus/device once setup_display() is first called —
see modlcd_controller.c. When wiring up that hot path, PANEL_X_OFFSET/
PANEL_Y_OFFSET below must be added into whatever x_offset/y_offset is
passed to lcd_c.setup_display(), since the C side has no panel-specific
knowledge of this module's GRAM offset.

Cardputer LCD pins (fixed hardware, not configurable):
  CS=37 DC=34 RST=33 MOSI=35 SCK=36 (no MISO)

Two hardware quirks were found empirically (real panel, not datasheet):
  - This panel's GRAM is larger than its visible 240x135 window, offset by
    PANEL_X_OFFSET/PANEL_Y_OFFSET (the common 135x240 ST7789 module
    quirk). Without this, fills land in a ~200x86 region in the wrong
    corner instead of covering the full screen.
  - The panel needs Display Inversion ON (INVON, not INVOFF) for correct
    RGB565 colors. Without it, colors come out bitwise-inverted (e.g. red
    0xF800 renders as cyan 0x07FF).
"""
from machine import Pin, SPI
import time
import struct

SWRESET = 0x01
SLPOUT  = 0x11
INVON   = 0x21
DISPON  = 0x29
CASET   = 0x2A
PASET   = 0x2B
RAMWR   = 0x2C
MADCTL  = 0x36
PIXFMT  = 0x3A

# MADCTL bits: MY(0x80) MX(0x40) MV(0x20) ML(0x10) BGR(0x08) MH(0x04)
# Landscape (MV set, row/col swap) with the panel's native RGB order.
_MADCTL_LANDSCAPE      = 0x60
_MADCTL_LANDSCAPE_180  = 0xA0

# Empirically-found GRAM offset for this panel (see module docstring).
PANEL_X_OFFSET = 40
PANEL_Y_OFFSET = 53


class ST7789Cardputer:
    def __init__(self, spi, cs, dc, rst, width=240, height=135, rotation=0):
        self.spi = spi
        self.cs = cs
        self.dc = dc
        self.rst = rst
        self.width = width
        self.height = height
        # 0 = normal landscape (keyboard below screen), 180 = physically flipped
        self.rotation = 180 if rotation == 180 else 0
        # Instance copies so lcd_controller_c.py's _panel_hw_offset() can
        # discover these via getattr(self.display, ...) without importing
        # this module directly.
        self.PANEL_X_OFFSET = PANEL_X_OFFSET
        self.PANEL_Y_OFFSET = PANEL_Y_OFFSET

        self.cs.init(self.cs.OUT, value=1)
        self.dc.init(self.dc.OUT, value=0)
        self.rst.init(self.rst.OUT, value=1)

        self.reset()
        self.init_display()

    def reset(self):
        self.rst.value(0)
        time.sleep_ms(50)
        self.rst.value(1)
        time.sleep_ms(120)

    def write_cmd(self, cmd):
        self.dc.value(0)
        self.cs.value(0)
        self.spi.write(bytearray([cmd]))
        self.cs.value(1)

    def write_data(self, data):
        self.dc.value(1)
        self.cs.value(0)
        self.spi.write(data)
        self.cs.value(1)

    def init_display(self):
        self.write_cmd(SWRESET)
        time.sleep_ms(150)
        self.write_cmd(SLPOUT)
        time.sleep_ms(255)

        self.write_cmd(PIXFMT)
        self.write_data(bytearray([0x55]))  # 16-bit RGB565

        self.write_cmd(MADCTL)
        madctl = _MADCTL_LANDSCAPE_180 if self.rotation == 180 else _MADCTL_LANDSCAPE
        self.write_data(bytearray([madctl]))

        self.write_cmd(INVON)
        time.sleep_ms(20)

        self.write_cmd(DISPON)
        time.sleep_ms(50)

    def set_window(self, x0, y0, x1, y1):
        self.write_cmd(CASET)
        self.write_data(struct.pack(">HH", x0 + PANEL_X_OFFSET, x1 + PANEL_X_OFFSET))
        self.write_cmd(PASET)
        self.write_data(struct.pack(">HH", y0 + PANEL_Y_OFFSET, y1 + PANEL_Y_OFFSET))
        self.write_cmd(RAMWR)

    def fill_rect(self, x, y, w, h, color):
        self.set_window(x, y, x + w - 1, y + h - 1)
        chunk_size = 1024
        total_pixels = w * h
        color_bytes = struct.pack(">H", color)
        buf = color_bytes * (chunk_size // 2)

        self.dc.value(1)
        self.cs.value(0)
        for i in range(0, total_pixels, chunk_size // 2):
            write_len = min(len(buf), (total_pixels - i) * 2)
            self.spi.write(buf[:write_len])
        self.cs.value(1)

    def clear(self, color=0):
        self.fill_rect(0, 0, self.width, self.height, color)
