"""
Cardputer boot-time ROM selector + brief save/load on-screen feedback.

select_rom() is drawn via mp/cardputer_text.py's TextCanvas (raw
st7789_cardputer.py driver) — it runs before msxdisp.setup_display() has
claimed the SPI bus (see main_cardputer.py's boot order), and before
msx.reset(), so there's no game framebuffer to blit yet either.

show_message_ingame() runs *after* msxdisp owns the bus (mid-gameplay,
e.g. right after a save/load), so it can't use the raw driver at all
(once msx_display_setup() has been called, the raw driver's own
machine.SPI object is .deinit()'d and unusable — see
doc/cardputer_gotchas.md item 4.7). Instead it draws text directly into
the MSX's own 4bpp palette-indexed framebuffer (msx.get_framebuf_view())
using MicroPython's framebuf.GS4_HMSB format, which was verified on real
hardware to pack pixels in the exact same order msx_core.c uses (high
nibble = even x, low nibble = odd x — see doc/cardputer_gotchas.md).
Palette indices 1 (black) and 15 (white) are TMS9918 hardware-fixed
colors, unaffected by whatever game is running, so they're safe to use
unconditionally. The caller (main_cardputer.py) briefly skips calling
msxdisp.render() afterward so the message stays readable for a moment
before the next render() call naturally overwrites it with the game's
own picture again.

select_rom()'s navigation reads the physical keyboard matrix directly via
CardputerKeyboard._scan_raw() (not through MsxKeyEdgeTracker/
msx.set_key_matrix()) — nothing should reach the MSX key matrix before
msx.reset() has even run. ';' (up) / '.' (down) move the selection, ENTER
confirms — verified against the physical keyboard's actual raw scan
output, not just the printed keycap legend (see doc/cardputer_gotchas.md).
"""
import time
import framebuf

from cardputer_text import TextCanvas, C_WHITE, C_BLACK, C_YELLOW, C_GRAY, C_CYAN
from cardputer_msx_keymap import parse_keymap_file, NAME_TO_SC, BASE_XY, SC_FN

# Sentinel item injected into select_rom()'s list by main_cardputer.py to
# offer the key-config screen from the same menu, without a separate
# boot-time trigger — see configure_keymap() below.
KEYCONFIG_ENTRY = "[Key Config]"

MSX_FB_W = 256
MSX_FB_H = 192
MSX_PAL_BLACK = 1
MSX_PAL_WHITE = 15

# Logical (x, y) grid positions used for selector navigation — see
# cardputer_keyboard.py's docstring for the (i, j) -> (x, y) formula.
# Plain ';' / '.' / ENTER (no Fn needed): simplest for a quick picker,
# and safe to repurpose here since nothing is forwarded to the MSX matrix
# during selection anyway.
_UP_XY     = (11, 2)  # ';'
_DOWN_XY   = (11, 3)  # '.'
_ENTER_XY  = (13, 2)  # ENTER
_ESC_XY    = (0, 0)   # '`' (FN + this = ESC, see cardputer_msx_keymap.py's FN_XY)
_FN_XY     = (0, 2)   # 'FN'


def _xy_to_ij(x, y):
    """Inverse of cardputer_keyboard.py's (i, j) -> (x, y) formula
    (y = 3 - (i % 4), x = 2*j + (1 if i <= 3 else 0)), so this module can
    check specific logical positions against the raw 8x7 scan grid
    without going through the msx.set_key_matrix() pipeline."""
    if x % 2 == 1:
        i = 3 - y
        j = (x - 1) // 2
    else:
        i = (3 - y) + 4
        j = x // 2
    return i, j


_UP_IJ = _xy_to_ij(*_UP_XY)
_DOWN_IJ = _xy_to_ij(*_DOWN_XY)
_ENTER_IJ = _xy_to_ij(*_ENTER_XY)
_ESC_IJ = _xy_to_ij(*_ESC_XY)
_FN_IJ = _xy_to_ij(*_FN_XY)


def _read_edges(kb, prev):
    """One scan + edge-detect pass. Returns (up_pressed, down_pressed,
    enter_pressed, esc_pressed) — True only on the press edge (esc is FN
    held + '`' pressed, matching cardputer_msx_keymap.py's FN_XY ESC
    mapping) — and the new raw state to pass as `prev` next call."""
    state = kb._scan_raw()
    up = state[_UP_IJ[0]][_UP_IJ[1]] and not prev[_UP_IJ[0]][_UP_IJ[1]]
    down = state[_DOWN_IJ[0]][_DOWN_IJ[1]] and not prev[_DOWN_IJ[0]][_DOWN_IJ[1]]
    enter = state[_ENTER_IJ[0]][_ENTER_IJ[1]] and not prev[_ENTER_IJ[0]][_ENTER_IJ[1]]
    esc = (state[_FN_IJ[0]][_FN_IJ[1]] and state[_ESC_IJ[0]][_ESC_IJ[1]]
           and not prev[_ESC_IJ[0]][_ESC_IJ[1]])
    return up, down, enter, esc, state


def select_rom(kb, disp, roms, title="Select ROM"):
    """Blocking ROM picker. roms: list of filenames (see
    msx_sd.list_roms()). Returns the selected filename, or None if the
    list was empty. disp: an ST7789Cardputer instance (already
    initialized). kb: a CardputerKeyboard instance (its _scan_raw() is
    used directly; nothing here touches kb's MsxKeyEdgeTracker)."""
    if not roms:
        return None

    canvas = TextCanvas(disp)
    canvas.clear()
    sel = 0
    top = 0
    max_rows = 15  # (135 // 8) - 1, leaving row 0 for the title

    def draw():
        canvas.text_row(title, 0, C_CYAN)
        visible = roms[top:top + max_rows]
        for i, name in enumerate(visible):
            idx = top + i
            color = C_YELLOW if idx == sel else C_WHITE
            prefix = ">" if idx == sel else " "
            canvas.text_row(f"{prefix}{name[:28]}", i + 1, color)
        # Clear any leftover rows from a longer previous list.
        for i in range(len(visible), max_rows):
            canvas.text_row("", i + 1, C_BLACK)

    draw()
    prev = [[False] * 7 for _ in range(8)]
    while True:
        up, down, enter, esc, prev = _read_edges(kb, prev)
        if enter:
            return roms[sel]
        moved = False
        if down and sel < len(roms) - 1:
            sel += 1
            moved = True
        elif up and sel > 0:
            sel -= 1
            moved = True
        if moved:
            if sel < top:
                top = sel
            elif sel >= top + max_rows:
                top = sel - max_rows + 1
            draw()
        time.sleep_ms(20)


# Practical set of MSX functions worth rebinding for game controls — see
# doc/usage_guide.md's "キーマップのカスタマイズ". Anything else NAME_TO_SC knows
# about (letters, F-keys, ...) can still be added by hand-editing
# keymap.txt; this on-device UI intentionally covers only the common case
# so the list fits on screen without scrolling.
_ASSIGNABLE = ["UP", "DOWN", "LEFT", "RIGHT", "SPACE", "ENTER"]

# Reverse of NAME_TO_SC, for showing what's currently bound to each
# function and what key was just pressed, using a short human label
# rather than a raw scancode.
_SC_TO_LABEL = {v: k for k, v in NAME_TO_SC.items()}


def _key_label(x, y):
    """Short display label for the key printed at Cardputer position
    (x, y) in the stock (Fn-less) layout — used only for the key-config
    screen's feedback, not for actual matrix mapping."""
    sc = BASE_XY[y][x]
    if sc == SC_FN:
        return "FN"
    return _SC_TO_LABEL.get(sc, f"({x},{y})")


def _wait_for_new_keypress(kb):
    """Blocks until a physical key is pressed that wasn't already held
    when this was called (so the ENTER used to confirm the target
    selection isn't immediately captured as the binding). Returns the
    (x, y) logical position — see cardputer_keyboard.py's docstring for
    the (i, j) -> (x, y) formula, duplicated here like _xy_to_ij() above
    since this reads kb._scan_raw() directly, same as select_rom()."""
    while True:
        if not any(any(row) for row in kb._scan_raw()):
            break
        time.sleep_ms(20)
    prev = [[False] * 7 for _ in range(8)]
    while True:
        state = kb._scan_raw()
        for i in range(8):
            for j in range(7):
                if state[i][j] and not prev[i][j]:
                    y = 3 - (i % 4)
                    x = 2 * j + (1 if i <= 3 else 0)
                    return (x, y)
        prev = state
        time.sleep_ms(20)


def configure_keymap(kb, disp, path):
    """Interactive key-config screen: pick a target MSX function from
    _ASSIGNABLE, then press the physical key to bind it to (Fn-independent
    — see cardputer_msx_keymap.py's extra_xy). Repeats until ESC (FN+`) is
    pressed. Loads any existing /sd/msx/keymap.txt first so unrelated
    hand-edited bindings aren't lost, and re-saves the whole file on each
    binding (so a power loss mid-session doesn't discard earlier changes
    made in the same visit). Returns the resulting {(x, y): scancode}
    dict — the caller should pass this to
    CardputerKeyboard.reload_extra_xy() since the running kb's tracker
    was already built from the pre-edit file contents."""
    overrides = parse_keymap_file(path)
    canvas = TextCanvas(disp)
    entries = _ASSIGNABLE

    def current_label(name):
        sc = NAME_TO_SC[name]
        for (x, y), bound_sc in overrides.items():
            if bound_sc == sc:
                return _key_label(x, y)
        return "-"

    while True:
        canvas.clear()
        sel = 0

        def draw():
            canvas.text_row("Key Config", 0, C_CYAN)
            for i, name in enumerate(entries):
                color = C_YELLOW if i == sel else C_WHITE
                prefix = ">" if i == sel else " "
                label = current_label(name)
                canvas.text_row(f"{prefix}{name:<8}{label}", i + 1, color)
            # ASCII only: framebuf's built-in font has no glyphs for
            # Japanese, so a Japanese label here would render as blanks.
            canvas.text_row("ESC: back", len(entries) + 1, C_GRAY)

        draw()
        prev = [[False] * 7 for _ in range(8)]
        esc = False
        while True:
            up, down, enter, esc, prev = _read_edges(kb, prev)
            if enter or esc:
                break
            moved = False
            if down and sel < len(entries) - 1:
                sel += 1
                moved = True
            elif up and sel > 0:
                sel -= 1
                moved = True
            if moved:
                draw()
            time.sleep_ms(20)

        if esc:
            break

        chosen = entries[sel]
        sc = NAME_TO_SC[chosen]
        canvas.clear()
        canvas.text_row(f"Press key for {chosen}", 0, C_CYAN)
        canvas.text_row("(any key)", 1, C_GRAY)
        xy = _wait_for_new_keypress(kb)
        # Re-assigning a function replaces its previous binding(s) rather
        # than accumulating stale duplicates (a position bound to a
        # *different* function, e.g. SPACE on 'm', is untouched).
        overrides = {k: v for k, v in overrides.items() if v != sc}
        overrides[xy] = sc

        _save_keymap_file(path, overrides)

        canvas.clear()
        canvas.text_row(f"{chosen} -> {_key_label(*xy)}", 0, C_YELLOW)
        canvas.text_row("saved", 1, C_GRAY)
        time.sleep_ms(600)

    return overrides


def _save_keymap_file(path, overrides):
    lines = [
        "# Cardputer keymap.txt - edited via in-app Key Config screen.\n",
        "# format: x,y=NAME (# comments and blank lines ignored) -- see\n",
        "# doc/usage_guide.md's \"キーマップのカスタマイズ\".\n",
    ]
    for (x, y), sc in sorted(overrides.items()):
        name = _SC_TO_LABEL.get(sc)
        if name is None:
            continue
        lines.append(f"{x},{y}={name}\n")
    with open(path, 'w') as f:
        f.write(''.join(lines))


def show_message_ingame(msx_module, text, right_text=None):
    """Draw one line of text into the top-left of the MSX's own
    framebuffer — see module docstring for why this (not the raw driver)
    is the only option once msxdisp owns the display bus. right_text, if
    given, is right-aligned in the same row (e.g. battery percentage
    while paused — see main_cardputer.py's toggle_pause())."""
    buf = msx_module.get_framebuf_view()
    fb = framebuf.FrameBuffer(buf, MSX_FB_W, MSX_FB_H, framebuf.GS4_HMSB)
    fb.fill_rect(0, 0, MSX_FB_W, 10, MSX_PAL_BLACK)
    fb.text(text[:32], 0, 1, MSX_PAL_WHITE)
    if right_text:
        fb.text(right_text, MSX_FB_W - len(right_text) * 8, 1, MSX_PAL_WHITE)
