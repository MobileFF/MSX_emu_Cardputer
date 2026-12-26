"""
MSX1 Emulator — M5Stack Cardputer entry point.

Cardputer counterpart to the Pico 2 build's mp/main.py. Ties together all
the Cardputer-specific modules built up over this porting session:
  msx_sd.py          — microSD mount, BIOS/cartridge zero-copy loading
  st7789_cardputer.py — one-time panel reset+init (raw driver)
  msxdisp            — per-frame display blit (C module, owns SPI2_HOST
                        after st7789_cardputer's machine.SPI is deinit()'d
                        — see doc/cardputer_gotchas.md item 4.7)
  cardputer_keyboard.py + cardputer_msx_keymap.py — physical keyboard ->
                        msx.set_key_matrix()
  cardputer_audio.py  — PSG ring buffer -> I2S

Reads /sd/msx/config.txt (same file/format as the Pico 2 build's
mp/msx_menu.py::load_config() — key=value, '#' comments) for 'bios' and
'cart' only; HDMI/rotate/audio_filter/volume keys from a Pico-2-authored
config.txt are silently ignored (not applicable here). No cart line (or a
commented-out one) boots to BASIC, matching real MSX behavior with an
empty cartridge slot.

Save/load state: hold Fn and press S to save, L to load (see
cardputer_msx_keymap.py's _SAVE_POS/_LOAD_POS) — to /sd/msx/save.bin.
Mute: hold OPT and press M to toggle audio on/off (see that same
module's _OPT_POS/_MUTE_POS and toggle_mute() below). Volume: hold OPT
and press ; (up) or . (down), see change_volume() below. Pause: hold OPT
and press P to freeze/unfreeze emulation entirely, like a real MSX's
PAUSE key (_OPT_POS/_PAUSE_POS and toggle_pause() below) — pausing also
shows the battery percentage (cardputer_battery.py) at the top right.
All of these show an on-screen confirmation via cardputer_menu.py's
show_message_ingame() (see that module's docstring for how — the raw
driver can't be used anymore once msxdisp owns the SPI bus).

If config.txt has no 'cart' line, a boot-time ROM selector
(cardputer_menu.py::select_rom(), ';' / '.' to move, ENTER to pick) lists
*.ROM/*.rom files under msx_sd.ROM_DIR instead of going straight to
BASIC. Runs on the raw driver, before msxdisp claims the SPI bus.

Optional /sd/msx/keymap.txt (cardputer_msx_keymap.py::parse_keymap_file())
lets specific Cardputer key positions send a fixed MSX key regardless of
Fn state — e.g. cursor keys usable without holding Fn, or SPACE
duplicated onto an easier-to-reach position for real-time games. See
doc/usage_guide.md's "キーマップのカスタマイズ". Missing file = stock
Fn-based typing layout, unchanged. Editable by hand (SD card removed) or,
when a ROM list is shown, in-app via the "[Key Config]" entry at the top
of the boot-time ROM selector (cardputer_menu.py::configure_keymap()).

Intentionally not implemented (user decision, see README.md's
"制限事項"): a runtime menu for swapping cartridges mid-game. Only the
boot-time ROM selector is supported; a different game requires a reboot.
"""
import time
import uos
from machine import Pin, SPI

import msx
import msx_sd
import st7789_cardputer
import msxdisp
from cardputer_keyboard import CardputerKeyboard
from cardputer_audio import CardputerAudio, DEFAULT_LEVEL, MAX_LEVEL
from cardputer_menu import select_rom, show_message_ingame, configure_keymap, KEYCONFIG_ENTRY
import cardputer_battery
from cardputer_msx_keymap import parse_keymap_file

CONFIG_PATH = "/sd/msx/config.txt"
SAVE_PATH = "/sd/msx/save.bin"
KEYMAP_PATH = "/sd/msx/keymap.txt"

LCD_SCK, LCD_MOSI, LCD_CS, LCD_DC, LCD_RST, LCD_BL = 36, 35, 37, 34, 33, 38
# Raw-driver init baud (one-time reset+init commands only, low volume —
# kept conservative/proven) vs. msxdisp's per-frame render baud (bumped to
# 80MHz after profiling found render() was the dominant per-frame cost —
# 40/60MHz measured identically at ~16.5ms/render (ESP32-S3's SPI clock
# divider apparently can't hit a clean 60MHz from the 240MHz APB source
# here), 80MHz measured ~10ms/render with no visible display corruption on
# real hardware. See doc/development_log.md's performance profiling results.
LCD_INIT_BAUD = 40_000_000
LCD_RENDER_BAUD = 80_000_000


def load_config(path):
    cfg = {}
    try:
        with open(path, 'r') as f:
            for line in f:
                line = line.strip()
                if not line or line.startswith('#'):
                    continue
                if '=' in line:
                    k, _, v = line.partition('=')
                    cfg[k.strip().lower()] = v.strip()
    except OSError:
        pass
    return cfg


def init_panel():
    """One-time panel reset+init via the raw driver. Returns (spi, disp)
    — spi must be .deinit()'d (see handoff_to_msxdisp()) before msxdisp
    claims the bus, but disp/spi stay valid for raw-driver drawing (e.g.
    cardputer_menu.select_rom()) up until that point."""
    spi = SPI(1, baudrate=LCD_INIT_BAUD, sck=Pin(LCD_SCK), mosi=Pin(LCD_MOSI))
    cs = Pin(LCD_CS, Pin.OUT)
    dc = Pin(LCD_DC, Pin.OUT)
    rst = Pin(LCD_RST, Pin.OUT)
    disp = st7789_cardputer.ST7789Cardputer(spi, cs, dc, rst)
    Pin(LCD_BL, Pin.OUT, value=1)  # backlight — see gotchas.md item 4.8
    return spi, disp


def handoff_to_msxdisp():
    """Let msxdisp claim the SPI bus for the fast per-frame blit path.
    The raw driver's machine.SPI object must already have been
    .deinit()'d before this (see doc/cardputer_gotchas.md item 4.7) —
    run() does that right after the ROM selector/key-config screens are
    done with it, well before cart loading, since cart loading's C-heap
    malloc (see msx_load_cart_paged()) needs every free byte it can get
    on this no-PSRAM board and the raw driver's SPI buffer was found to
    make the difference between success and failure in practice."""
    msxdisp.setup_display(LCD_CS, LCD_DC, LCD_RENDER_BAUD)


# MESSAGE_FRAMES: how many main-loop iterations to suppress msxdisp.render()
# for after a save/load, so the message stays visible long enough to read.
# _flash_message() renders the message to the physical LCD itself, once,
# immediately — msx.run_frame() unconditionally repaints the *internal*
# framebuffer from scratch every call (it doesn't know or care that we
# drew into it), so the message would be silently erased before the main
# loop's own next render() call ever showed it. Simply not calling
# render() again for a while afterward is what actually keeps it on
# screen — the physical LCD just keeps displaying whatever was last
# pushed to it, regardless of what happens to msx's internal buffer in
# the meantime. At ~30-45fps, MESSAGE_FRAMES=20 is roughly half a second.
MESSAGE_FRAMES = 20
_message_hold = 0

# Auto render on CPU core 0 (2026-12-24, msxdisp.set_auto_render() — see
# src/msx_display.c): every _render_every-th frame is drawn from inside
# msx.run_frame() by a core-0 task, so the main loop no longer pays the
# ~10ms SPI blit. 1 = every frame (a frame is skipped automatically while
# the previous one is still being sent). config.txt: render_every=.
# _auto_render False = the task couldn't be started; the loop then draws
# every RENDER_SKIP-th frame itself, as before.
_render_every = 1
_auto_render = False


def _set_auto_render(on):
    if _auto_render:
        msxdisp.set_auto_render(_render_every if on else 0)


def _flash_message(text, right_text=None):
    global _message_hold
    _set_auto_render(False)   # keep the message: no frame may overwrite it
    show_message_ingame(msx, text, right_text=right_text)
    msxdisp.render(msx.get_framebuf_view(), msx.get_palette565_view())
    _message_hold = MESSAGE_FRAMES


def save_state():
    try:
        msx_sd.save_state_to(msx, SAVE_PATH)
        print(f"State saved to {SAVE_PATH}")
        _flash_message("SAVED")
    except Exception as e:
        print(f"Save failed: {e}")


def load_state():
    try:
        if msx_sd.load_state_from(msx, SAVE_PATH):
            print(f"State loaded from {SAVE_PATH}")
            _flash_message("LOADED")
        else:
            print("load_state_from() failed — invalid save file?")
            _flash_message("LOAD FAILED")
    except Exception as e:
        print(f"Load failed: {e}")


# Mute (OPT+M — see cardputer_msx_keymap.py's _OPT_POS/_MUTE_POS): flips
# _audio.set_muted(), which substitutes silence for real samples right
# before the I2S write, leaving the volume level untouched.
# _audio is set once run() constructs the CardputerAudio instance.
_muted = False
_audio = None


def toggle_mute():
    global _muted
    _muted = not _muted
    if _audio is not None:
        _audio.set_muted(_muted)
    _flash_message("MUTED" if _muted else "UNMUTED")


# Volume (OPT+; up / OPT+. down): 0..MAX_LEVEL, start value from
# config.txt's volume_level= (not Pico 2's volume=, whose scale differs).
# Changing the volume while muted also unmutes.
_volume = DEFAULT_LEVEL


def change_volume(step):
    global _volume, _muted
    if _audio is None:
        return
    _volume = _audio.set_level(_volume + step)
    if _muted:
        _muted = False
        _audio.set_muted(False)
    _flash_message(f"VOL {_volume}/{MAX_LEVEL}",
                   right_text="PAUSED" if _paused else None)


# Pause (OPT+P — see cardputer_msx_keymap.py's _OPT_POS/_PAUSE_POS), like
# a real MSX's PAUSE key: the main loop below skips msx.run_frame() (and
# therefore rendering/audio) entirely while paused, freezing CPU/VDP/PSG
# state exactly where it was — kb.poll() keeps running so OPT+P can
# unpause. Distinct from mute: muting keeps the game running silently,
# pausing freezes it. The "PAUSED" message is drawn with the battery
# percentage (cardputer_battery.py) right-aligned in the same row, since
# pause is the one moment the screen isn't being redrawn every frame
# anyway — a good time to check it without needing a dedicated menu.
_paused = False


def toggle_pause():
    global _paused
    _paused = not _paused
    if _paused:
        pct = cardputer_battery.read_percent()
        _flash_message("PAUSED", right_text=f"{pct}%" if pct is not None else None)
    else:
        _flash_message("RESUMED")


def run():
    msx.init()

    has_sd = msx_sd.mount_sd()
    cfg = load_config(CONFIG_PATH) if has_sd else {}
    global _render_every
    if cfg.get('render_every'):
        try:
            _render_every = max(1, int(cfg['render_every']))
        except ValueError:
            print(f"config.txt: bad render_every: {cfg['render_every']!r}")
    if cfg.get('sd_baud'):
        # Optional SD block-transfer clock (Hz) — see msx_sd.set_data_baud().
        try:
            msx_sd.set_data_baud(int(cfg['sd_baud']))
        except ValueError:
            print(f"config.txt: bad sd_baud: {cfg['sd_baud']!r}")

    spi, disp = init_panel()

    bios_path = cfg.get('bios', msx_sd.DEFAULT_BIOS)
    bios_ok = msx_sd.load_bios_file(msx, bios_path) if has_sd else False
    if not bios_ok and bios_path != msx_sd.DEFAULT_BIOS:
        print(f"Config BIOS not found, trying fallback: {msx_sd.DEFAULT_BIOS}")
        bios_ok = msx_sd.load_bios_file(msx, msx_sd.DEFAULT_BIOS)
    if not bios_ok:
        print(f"ERROR: MSX BIOS not found at {bios_path}")
        return

    # extra_xy: optional /sd/msx/keymap.txt overrides (game-friendly direct
    # key positions, e.g. cursor keys without Fn — see cardputer_msx_keymap.
    # py's parse_keymap_file() and doc/usage_guide.md's "キーマップのカスタマイズ").
    # Missing file -> {} (no overrides, stock Fn-based layout).
    extra_xy = parse_keymap_file(KEYMAP_PATH) if has_sd else {}

    # kb is needed for select_rom()'s navigation (raw matrix scan) even
    # before msx.reset() — see cardputer_menu.py's module docstring for
    # why that's safe (nothing reaches the MSX key matrix during selection).
    kb = CardputerKeyboard(msx, save_cb=save_state, load_cb=load_state,
                            extra_xy=extra_xy, mute_cb=toggle_mute,
                            pause_cb=toggle_pause, volume_cb=change_volume)

    # Warm up the battery ADC now (see cardputer_battery.py's docstring
    # for why this can't wait until the first OPT+P) rather than inside
    # toggle_pause()'s call stack, reached from kb.poll() mid-frame.
    cardputer_battery.init()

    cart_path = cfg.get('cart')
    if not cart_path and has_sd:
        bios_name = bios_path.rsplit('/', 1)[-1]
        roms = msx_sd.list_roms(exclude_names={bios_name})
        if roms:
            # KEYCONFIG_ENTRY loops back into the same list instead of
            # returning, so the key-config screen (accessible without a
            # separate boot-time trigger) can be visited any number of
            # times before finally picking a game.
            selected = None
            while True:
                selected = select_rom(kb, disp, [KEYCONFIG_ENTRY] + roms)
                if selected != KEYCONFIG_ENTRY:
                    break
                extra_xy = configure_keymap(kb, disp, KEYMAP_PATH)
                kb.reload_extra_xy(extra_xy)
            disp.clear()
            if selected:
                cart_path = msx_sd.ROM_DIR + '/' + selected

    # Release the raw driver's SPI object now — disp/spi aren't needed
    # again until handoff_to_msxdisp() (msxdisp claims the bus
    # independently), and cart loading's C-heap malloc (Mega ROM's page
    # cache) needs the memory back first. See handoff_to_msxdisp()'s
    # docstring — on this no-PSRAM board this was the difference between
    # a 128KB Mega ROM loading and failing with a clean "FAILED" (no
    # exception — msx.load_cart_paged() just returns False on malloc
    # failure).
    spi.deinit()

    if cart_path:
        ok = msx_sd.load_cart_smart(msx, 0, cart_path)
        print(f"Cart: {cart_path}  {'OK' if ok else 'FAILED'}")
    else:
        print("No cartridge — booting MSX BASIC")

    global _audio, _volume
    audio = CardputerAudio(msx)
    if cfg.get('volume_level'):
        try:
            _volume = int(cfg['volume_level'])
        except ValueError:
            print(f"config.txt: bad volume_level: {cfg['volume_level']!r}")
    _volume = audio.set_level(_volume)
    _audio = audio

    handoff_to_msxdisp()

    msx.reset()
    print("MSX started, is_ready:", msx.is_ready())

    # RENDER_SKIP: msxdisp.render() (SPI blit) measured as the dominant
    # per-frame cost on real hardware (~20ms of a ~37ms frame at 80MHz —
    # see doc/development_log.md's performance profiling). msx.run_frame() itself must
    # still be called every iteration regardless — MSX virtual time (and
    # therefore PSG/BGM tempo) advances by one fixed-duration frame per
    # call, independent of whether that frame's pixels ever reach the
    # screen — so skipping *rendering* on N-1 out of every N iterations
    # lets the emulation clock (and audio) run closer to real 60Hz pacing,
    # at the cost of a lower visual update rate. 1 = render every frame
    # (smoothest picture, slowest emulated time); higher = fewer redraws,
    # faster/closer-to-real-time emulation. See doc/development_log.md's
    # performance section for measured FPS at each setting.
    #
    # Tried raising this for Mega ROM carts (5, then 10) on the
    # assumption that rendering was still a meaningful chunk of their
    # cost — real-hardware A/B (2026-08-23) found no perceptible speed
    # difference at 3 vs 5 vs 10, meaning Mega ROM's slowness is
    # dominated by something else (SD-backed cache-miss page fetches in
    # msx_core.c's LRU page cache, not msxdisp.render()) and skipping
    # more frames only costs smoothness for nothing — so this stays a
    # flat 3 for every cart, same as plain ROMs.
    RENDER_SKIP = 4

    global _message_hold, _auto_render
    try:
        msxdisp.set_auto_render(_render_every)
        _auto_render = True
        print(f"Auto render on core 0, every {_render_every} frame(s)")
    except OSError as e:
        print(f"Auto render unavailable ({e}) — rendering every {RENDER_SKIP} frames")
    frame = 0
    t0 = time.ticks_ms()
    while True:
        if _paused:
            # Frozen: no run_frame()/render()/audio, so CPU/VDP/PSG state
            # sits exactly where it was — just keep polling so OPT+P can
            # unpause. See toggle_pause()'s docstring.
            kb.poll()
            frame += 1
            continue

        msx.run_frame()
        if _message_hold > 0:
            # Hold whatever show_message_ingame() drew (SAVED/LOADED) on
            # screen without msxdisp overwriting it — see the module-level
            # comment above _message_hold.
            _message_hold -= 1
            if _message_hold == 0:
                _set_auto_render(True)
        elif not _auto_render and frame % RENDER_SKIP == 0:
            msxdisp.render(msx.get_framebuf_view(), msx.get_palette565_view())
        kb.poll()
        audio.service()

        frame += 1
        if frame % 300 == 0:
            elapsed = time.ticks_diff(time.ticks_ms(), t0)
            fps = 300_000 / elapsed if elapsed > 0 else 0.0
            drawn, skipped = msxdisp.get_render_stats()
            print(f"MSX FPS (emulated, not necessarily visible): {fps:.1f}  "
                  f"audio ring: {msx.get_audio_ring_level()}  "
                  f"render drawn/skipped: {drawn}/{skipped}")
            t0 = time.ticks_ms()


if __name__ == '__main__':
    run()
