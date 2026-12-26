"""
Cardputer physical keyboard -> MSX key matrix glue.

The Pico 2 build's mp/msx_keymap.py (HID_TO_MSX) was written to consume a
real USB HID keyboard report — a modifier byte plus an array of currently-
held keycodes, delivered as a full snapshot every poll. Cardputer's
built-in keyboard has no such concept: mp/cardputer_keyboard.py scans a
74HC138 matrix and reports individual press/release *edges* for a logical
(x, y) grid position (see that module's docstring for the electrical ->
logical position formula, shared with the M5Stack-ADV's TCA8418 backend).

This module bridges the two: BASE_XY/FN_XY below map each Cardputer (x, y)
position to a *standard* USB HID usage code for that key's printed
legend — the same codes any real keyboard would send for those
characters, including the modifier range (0xE0-0xE7) that mp/msx_keymap.py
already maps in HID_TO_MSX (0xE0=LCtrl, 0xE1=LShift, 0xE2=LAlt->GRAPH, ...
row 6). Because of that, MsxKeyEdgeTracker needs no special-casing for
Shift/Ctrl/Alt — every key, modifiers included, is just a HID_TO_MSX
lookup. Unlike apply_hid_report() (which rebuilds all 11 matrix rows from
a full snapshot every poll), this tracker keeps persistent local matrix
state and only pushes the one row that actually changed per edge.

Fn is a local layer-shift (never forwarded as a scancode), matching
cardputer_keymap.py's own convention on the sibling PB-1000_emu_cardputer
project — same physical key position (0, 2), same reasoning. OPT ((1, 3))
gets the same treatment, used for OPT+M mute / OPT+P pause / OPT+; . volume below —
Cardputer's separate ALT key still sends GRAPH normally.
"""

SC_FN = "FN"  # sentinel: handled locally, never sent as a scancode

# Logical (y, x) grid — position matches Cardputer's printed key legend
# (M5Stack's official _key_value_map[4][14] layout). Standard US-QWERTY
# USB HID usage codes throughout, universal regardless of the machine
# being emulated.
BASE_XY = (
    # y=0: ` 1 2 3 4 5 6 7 8 9 0 - = BACKSPACE
    (0x35, 0x1E, 0x1F, 0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x2D, 0x2E, 0x2A),
    # y=1: TAB q w e r t y u i o p [ ] '\'
    (0x2B, 0x14, 0x1A, 0x08, 0x15, 0x17, 0x1C, 0x18, 0x0C, 0x12, 0x13, 0x2F, 0x30, 0x31),
    # y=2: FN SHIFT a s d f g h j k l ; ' ENTER
    (SC_FN, 0xE1, 0x04, 0x16, 0x07, 0x09, 0x0A, 0x0B, 0x0D, 0x0E, 0x0F, 0x33, 0x34, 0x28),
    # y=3: CTRL OPT ALT z x c v b n m , . / SPACE
    (0xE0, 0xE2, 0xE2, 0x1D, 0x1B, 0x06, 0x19, 0x05, 0x11, 0x10, 0x36, 0x37, 0x38, 0x2C),
)

# Fn-layer override, only for positions with a printed Fn-layer legend.
# None = no override (key sends nothing while Fn is held). MSX only has
# F1-F5 (msx_core.h's MSX_KEY_ROW_CTRL/FUNC) — F6-F12 map to scancodes
# HID_TO_MSX doesn't recognize, which is a harmless no-op, not a bug.
FN_XY = (
    # y=0: ESC F1 F2 F3 F4 F5 F6 F7 F8 F9 F10 F11 F12 DELETE
    (0x29, 0x3A, 0x3B, 0x3C, 0x3D, 0x3E, 0x3F, 0x40, 0x41, 0x42, 0x43, 0x44, 0x45, 0x4C),
    (None, None, None, None, None, None, None, None, None, None, None, None, None, None),
    # y=2: ';' -> UP
    (None, None, None, None, None, None, None, None, None, None, None, 0x52, None, None),
    # y=3: ',' -> LEFT, '.' -> DOWN, '/' -> RIGHT
    (None, None, None, None, None, None, None, None, None, None, 0x50, 0x51, 0x4F, None),
)

# Fn key's own logical position (never forwarded as a scancode).
FN_POS = (0, 2)

# Fn+S / Fn+L: save/load state — a dedicated combo distinct from MSX's own
# F1-F5 (which already live on Fn+number, see FN_XY row 0), mnemonic and
# unlikely to collide with anything a game reads through the MSX matrix
# (intercepted here, before any HID_TO_MSX lookup, so the underlying S/L
# keypress never reaches the emulated matrix while Fn is held — matches
# the Pico 2 build's GUI+F5/F8 interception in poll_keyboard(), just
# keyed off Cardputer's own (x, y) grid instead of an HID scancode).
_SAVE_POS = (3, 2)   # 's'
_LOAD_POS = (10, 2)  # 'l'

# OPT is a second local layer-shift, same treatment as Fn (never forwarded
# as a scancode) — used for OPT+M (mute toggle) and OPT+P (pause toggle)
# below. Cardputer has a separate ALT key (a different physical position,
# (2, 3)) that still sends GRAPH normally, so this doesn't remove
# keyboard access to GRAPH.
_OPT_POS   = (1, 3)   # 'OPT'
_MUTE_POS  = (9, 3)   # 'm'
_PAUSE_POS = (10, 1)  # 'p' — like a real MSX's PAUSE key
_VOL_UP_POS   = (11, 2)  # ';' — printed up arrow
_VOL_DOWN_POS = (11, 3)  # '.' — printed down arrow

# Name -> HID scancode, for /sd/msx/keymap.txt (see parse_keymap_file()
# below and doc/usage_guide.md's "キーマップのカスタマイズ" section). Only names
# useful for a game-control remap are listed here (cursor keys, SPACE,
# ENTER, letters, digits, a few modifiers/F-keys) — anything else can
# still be added by editing this dict directly if needed. Values are the
# same standard USB HID usage codes BASE_XY/FN_XY already use, so any
# name here is automatically usable in extra_xy overrides.
NAME_TO_SC = {
    "UP": 0x52, "DOWN": 0x51, "LEFT": 0x50, "RIGHT": 0x4F,
    "SPACE": 0x2C, "ENTER": 0x28, "ESC": 0x29, "TAB": 0x2B,
    "BACKSPACE": 0x2A, "DELETE": 0x4C, "HOME": 0x4A, "INSERT": 0x49,
    "SHIFT": 0xE1, "CTRL": 0xE0, "GRAPH": 0xE2, "ALT": 0xE2,
    "F1": 0x3A, "F2": 0x3B, "F3": 0x3C, "F4": 0x3D, "F5": 0x3E,
    "COMMA": 0x36, "PERIOD": 0x37, "SLASH": 0x38, "SEMICOLON": 0x33,
}
for _i, _ch in enumerate("ABCDEFGHIJKLMNOPQRSTUVWXYZ"):
    NAME_TO_SC[_ch] = 0x04 + _i
for _i, _ch in enumerate("1234567890"):
    NAME_TO_SC[_ch] = 0x1E + _i
del _i, _ch


def parse_keymap_file(path):
    """Parse an optional /sd/msx/keymap.txt: lines of 'x,y=NAME'
    ('#'-comments and blank lines ignored) assigning a Cardputer physical
    grid position directly to an MSX function, active regardless of Fn
    state — see the module docstring and doc/usage_guide.md's "キーマップの
    カスタマイズ" section. Returns a dict {(x, y): scancode}, or {} if
    the file doesn't exist. Malformed lines are skipped with a printed
    warning (not silently, since this file is meant to be hand-tuned on
    real hardware)."""
    overrides = {}
    try:
        f = open(path, 'r')
    except OSError:
        return overrides
    with f:
        for lineno, line in enumerate(f, 1):
            line = line.split('#', 1)[0].strip()
            if not line:
                continue
            if '=' not in line:
                print(f"[msx] keymap.txt:{lineno}: missing '=': {line!r}")
                continue
            pos_str, name = line.split('=', 1)
            name = name.strip().upper()
            try:
                x_str, y_str = pos_str.split(',', 1)
                x, y = int(x_str), int(y_str)
            except ValueError:
                print(f"[msx] keymap.txt:{lineno}: bad position: {pos_str!r}")
                continue
            sc = NAME_TO_SC.get(name)
            if sc is None:
                print(f"[msx] keymap.txt:{lineno}: unknown key name: {name!r}")
                continue
            overrides[(x, y)] = sc
    return overrides


class MsxKeyEdgeTracker:
    """Turns (x, y, pressed) edges into msx.set_key_matrix() calls,
    applying the Fn layer-shift and tracking which scancode was sent for
    each held position so its release always matches (even if Fn state
    changes mid-hold) — see cardputer_msx_keymap.py's module docstring.

    save_cb/load_cb (optional, no-arg callables) fire once on the Fn+S /
    Fn+L press edge (not on release, not repeated while held). mute_cb/
    pause_cb likewise fire once on the OPT+M / OPT+P press edge, and
    volume_cb(+1 / -1) on OPT+; / OPT+. (one step per press).

    extra_xy (optional dict {(x, y): scancode}, see parse_keymap_file())
    lets a position send a fixed scancode regardless of Fn state — takes
    priority over both BASE_XY and FN_XY. This is how /sd/msx/keymap.txt
    remaps keys for game controls (e.g. cursor keys usable without
    holding Fn, or SPACE duplicated onto an easier-to-reach position)
    without disturbing the normal typing layout underneath."""

    def __init__(self, msx_module, save_cb=None, load_cb=None, extra_xy=None,
                 mute_cb=None, pause_cb=None, volume_cb=None):
        self._msx = msx_module
        self._save_cb = save_cb
        self._load_cb = load_cb
        self._mute_cb = mute_cb
        self._pause_cb = pause_cb
        self._volume_cb = volume_cb
        self._extra_xy = extra_xy or {}
        self._fn_held = False
        self._opt_held = False
        self._active = {}           # (x, y) -> scancode currently held
        self._matrix = [0xFF] * 11  # active-low, mirrors msx_core's key_matrix

    def set_key(self, x, y, pressed):
        if (x, y) == FN_POS:
            self._fn_held = pressed
            return
        if (x, y) == _OPT_POS:
            self._opt_held = pressed
            return

        if self._fn_held and pressed and (x, y) == _SAVE_POS:
            if self._save_cb is not None:
                self._save_cb()
            return
        if self._fn_held and pressed and (x, y) == _LOAD_POS:
            if self._load_cb is not None:
                self._load_cb()
            return
        if self._opt_held and pressed and (x, y) == _MUTE_POS:
            if self._mute_cb is not None:
                self._mute_cb()
            return
        if self._opt_held and pressed and (x, y) == _PAUSE_POS:
            if self._pause_cb is not None:
                self._pause_cb()
            return
        if self._opt_held and pressed and (x, y) in (_VOL_UP_POS, _VOL_DOWN_POS):
            if self._volume_cb is not None:
                self._volume_cb(1 if (x, y) == _VOL_UP_POS else -1)
            return

        if pressed:
            sc = self._extra_xy.get((x, y))
            if sc is None:
                sc = FN_XY[y][x] if self._fn_held else None
                if sc is None:
                    sc = BASE_XY[y][x]
            if sc is None or sc == SC_FN:
                return
            self._active[(x, y)] = sc
        else:
            sc = self._active.pop((x, y), None)
            if sc is None:
                return

        from msx_keymap import HID_TO_MSX
        entry = HID_TO_MSX.get(sc)
        if entry is None:
            return
        row, col_bit = entry
        if pressed:
            self._matrix[row] &= (~col_bit) & 0xFF
        else:
            self._matrix[row] |= col_bit
        self._msx.set_key_matrix(row, self._matrix[row])
