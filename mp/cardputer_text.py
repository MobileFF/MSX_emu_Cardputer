"""
Minimal text/UI renderer for the Cardputer's raw ST7789 driver
(mp/st7789_cardputer.py) — used for the boot-time ROM selector and brief
save/load on-screen feedback (mp/cardputer_menu.py), NOT for MSX gameplay
graphics (that's msxdisp's job, reading the MSX's own 4bpp framebuffer).

Renders one 8px-tall text row at a time into a small strip buffer
(240 x 8 x 2 bytes = 3840 bytes) via MicroPython's built-in `framebuf`
module, instead of allocating one full 240x135 RGB565 framebuffer
(~64.8KB) — a single allocation that size risks the same GC-heap
fragmentation failure this project has hit before with smaller buffers
(see doc/cardputer_gotchas.md and the Pico 2 build's own notes on this).

Colors must go through rgb() before being passed to framebuf, for the
same reason as the Pico 2 build's mp/msx_menu.py::rgb(): MicroPython's
framebuf.RGB565 stores colors as a native (little-endian on this
hardware) uint16_t, but the ST7789 wants MSB-first bytes over SPI —
rgb() pre-swaps the two bytes so the buffer's raw memory layout is
already wire-correct, with no per-pixel conversion needed at blit time.
"""
import framebuf

CHAR_W = 8
CHAR_H = 8


def rgb(r, g, b):
    v = ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3)
    return ((v >> 8) | (v << 8)) & 0xFFFF


C_BLACK  = rgb(0, 0, 0)
C_WHITE  = rgb(255, 255, 255)
C_GREEN  = rgb(0, 220, 0)
C_YELLOW = rgb(255, 255, 0)
C_GRAY   = rgb(128, 128, 128)
C_CYAN   = rgb(0, 220, 220)


class TextCanvas:
    def __init__(self, display, width=240):
        self._disp = display  # ST7789Cardputer instance
        self.width = width
        self._strip_buf = bytearray(width * CHAR_H * 2)
        self._strip = framebuf.FrameBuffer(self._strip_buf, width, CHAR_H,
                                            framebuf.RGB565)

    def clear(self, color=C_BLACK):
        self._disp.clear(color)

    def text_row(self, s, row, color=C_WHITE, bg=C_BLACK):
        """Draw one 8px-tall row of text (y = row*8), full display width,
        overwriting the whole row with `bg` first."""
        self._strip.fill(bg)
        self._strip.text(s, 0, 0, color)
        self._blit_strip(row * CHAR_H)

    def _blit_strip(self, y):
        d = self._disp
        d.set_window(0, y, self.width - 1, y + CHAR_H - 1)
        d.dc.value(1)
        d.cs.value(0)
        d.spi.write(self._strip_buf)
        d.cs.value(1)
