"""
M5Stack Cardputer built-in keyboard driver — standard (74HC138) model.

Scans the Cardputer's 74HC138-based 8x7 physical key matrix and feeds
press/release edges into an MsxKeyEdgeTracker (cardputer_msx_keymap.py),
which converts them to msx.set_key_matrix() calls — see that module's
docstring for the full scancode/MSX-matrix mapping. (This driver itself
is otherwise unchanged from the sibling PB-1000_emu_cardputer project's
version; only the tracker class it feeds into differs.)

Hardware (matches M5Stack's own official M5Cardputer Arduino library
Keyboard/KeyboardReader/IOMatrix.cpp exactly, so its "_key_value_map"
layout could be cross-checked against the physical device):
  - 3 GPIO address lines (8, 9, 11) drive a 74HC138 3-to-8 decoder that
    selects one of 8 matrix columns.
  - 7 GPIO input lines (13, 15, 3, 4, 5, 6, 7), each pulled up, read one
    matrix row per address value. 8 columns x 7 rows = 56 keys.

The (address_i, row_j) electrical position is converted to the M5Cardputer
library's own logical (x, y) grid position (matching its _key_value_map[4]
[14] legend layout) using the same formula as its IOMatrix.cpp::update():
  y = 3 - (i % 4)
  x = 2*j + (1 if i <= 3 else 0)
"""
import time
from machine import Pin
from cardputer_msx_keymap import MsxKeyEdgeTracker

_ADDR_PINS = (8, 9, 11)
_ROW_PINS = (13, 15, 3, 4, 5, 6, 7)


class CardputerKeyboard:
    def __init__(self, msx_module, save_cb=None, load_cb=None, extra_xy=None,
                 mute_cb=None, pause_cb=None, volume_cb=None):
        self._addr_pins = [Pin(p, Pin.OUT, value=0) for p in _ADDR_PINS]
        self._row_pins = [Pin(p, Pin.IN, Pin.PULL_UP) for p in _ROW_PINS]
        self._prev_state = [[False] * 7 for _ in range(8)]
        self._tracker = MsxKeyEdgeTracker(msx_module, save_cb, load_cb, extra_xy,
                                           mute_cb, pause_cb, volume_cb)

    def reload_extra_xy(self, extra_xy):
        """Replace the tracker's extra_xy overrides after /sd/msx/
        keymap.txt has been edited in place (e.g. by cardputer_menu.py's
        configure_keymap()) — see MsxKeyEdgeTracker's docstring."""
        self._tracker._extra_xy = extra_xy or {}

    def _set_addr(self, i):
        self._addr_pins[0].value(i & 1)
        self._addr_pins[1].value((i >> 1) & 1)
        self._addr_pins[2].value((i >> 2) & 1)

    def _scan_raw(self):
        """Returns an 8x7 list of bool (True = key physically pressed)."""
        state = [[False] * 7 for _ in range(8)]
        for i in range(8):
            self._set_addr(i)
            # Small settle delay for the 74HC138 address lines + pull-ups.
            time.sleep_us(5)
            for j, pin in enumerate(self._row_pins):
                if pin.value() == 0:  # active low
                    state[i][j] = True
        return state

    def poll(self):
        """Scan the matrix once and feed press/release edges into
        msx.set_key_matrix() via the MsxKeyEdgeTracker. Call this every
        main-loop iteration."""
        state = self._scan_raw()

        for i in range(8):
            for j in range(7):
                now = state[i][j]
                was = self._prev_state[i][j]
                if now == was:
                    continue
                self._prev_state[i][j] = now
                y = 3 - (i % 4)
                x = 2 * j + (1 if i <= 3 else 0)
                self._tracker.set_key(x, y, now)
