"""
Cardputer microSD + BIOS/cartridge loading glue for the MSX emulator.

Pins (see doc/cardputer_gotchas.md): CS=12 MOSI=14 CLK=40 MISO=39, on a
SPI bus entirely separate from the LCD's (mp/sdcard.py itself has zero
RP2040-specific code — reused verbatim from the Pico 2 build).

load_bios_file()/load_cart_simple() mirror the Pico 2 build's
mp/main.py::load_bios_file() and mp/msx_menu.py::load_cart_smart()'s
in-RAM path exactly (same zero-copy-into-C-buffer + chunked-read
reasoning — a one-shot large SD read was found unreliable on that board,
and a large scratch bytearray risked failing GC-heap allocation).

load_cart_paged()/load_cart_smart() port the Mega ROM (>32KB, bank-
switched) path too. Unlike the Pico 2 build, this doesn't need an
onboard-flash page cache to avoid SPI bus contention — Cardputer's SD
(this module) and LCD (msxdisp, a separate ESP-IDF SPI2_HOST device) are
on entirely separate SPI buses/pins (see doc/cardputer_gotchas.md), so
msx_core.c's cart_fetch_cb can safely read pages straight from an open
file object on demand regardless of which storage it's on.

That said, load_cart_smart() *does* stage Mega ROMs through an internal-
flash copy (load_cart_paged_cached()) for an unrelated reason: on this
no-PSRAM board, the C-heap malloc() for the page cache was found to fail
unless the SD card's own machine.SPI object is released first — see
load_cart_paged_cached()'s docstring and doc/cardputer_gotchas.md item
7.6.
"""
import time
import uos
from machine import Pin, SPI
import sdcard

SD_SPI_ID   = 2
SD_SCK_PIN  = 40
SD_MOSI_PIN = 14
SD_MISO_PIN = 39
SD_CS_PIN   = 12

ROM_DIR      = "/sd/msx"
DEFAULT_BIOS = "/sd/msx/MSX_jp.rom"

# Internal-flash cache dir for load_cart_paged_cached() — see that
# function's docstring for why Mega ROMs get staged here rather than
# streamed straight from SD.
FLASH_ROM_CACHE_DIR = "/msxroms"

_READ_CHUNK = 4096
_CART_INRAM_MAX = 0x8000  # 32KB — larger carts use load_cart_paged() instead.

_sd_spi = None  # kept so _release_sd()/mount_sd() can .deinit()/reconstruct it
_sd_dev = None  # the mounted sdcard.SDCard, for set_data_baud()

# SPI clock for block reads/writes *after* the init handshake (sdcard.py's
# own default: 1.32MHz). None = keep that default. Set from config.txt's
# sd_baud= via set_data_baud(). Applied by assigning SDCard.baudrate after
# construction — never passed to SPI()/SDCard() themselves, which is what
# broke the CMD8 handshake on this board (doc/cardputer_gotchas.md 4.9):
# the handshake always runs at sdcard.py's own 400kHz either way, and
# SDCard re-applies self.baudrate at the start of every readblocks()/
# writeblocks(). MSX_emu_pico2 measured throughput rising up to ~12MHz
# and plateauing there (2026-10-13); find this board's safe value with
# mp/test/sweep_sd_baud.py before raising it.
_data_baud = None


def set_data_baud(hz):
    """Use `hz` as the SD block-transfer SPI clock from now on (also kept
    across _release_sd()/mount_sd() remounts). None restores sdcard.py's
    default."""
    global _data_baud
    _data_baud = hz
    if _sd_dev is not None:
        _sd_dev.baudrate = hz if hz else 1320000
        print(f"SD data baud: {_sd_dev.baudrate} Hz")


def mount_sd():
    # No explicit baudrate on either the SPI() construction or SDCard()
    # here — passing one (even just to SPI()) was found empirically to
    # break the CMD8 handshake ("timeout waiting for v1 card") on this
    # exact board/card combination; letting both use their built-in
    # defaults (sdcard.py forces 400kHz internally during the init
    # handshake regardless) is what the sibling PB-1000_emu_cardputer
    # project's own mount_sd_cardputer() does, and what actually works —
    # see doc/cardputer_gotchas.md. Also used to *re*-mount after
    # _release_sd() (see load_cart_paged_cached()) — safe to call again,
    # machine.SPI() happily reconstructs a bus that was cleanly .deinit()'d.
    global _sd_spi, _sd_dev
    try:
        _sd_spi = SPI(SD_SPI_ID, sck=Pin(SD_SCK_PIN), mosi=Pin(SD_MOSI_PIN),
                      miso=Pin(SD_MISO_PIN))
        sd_cs = Pin(SD_CS_PIN, Pin.OUT, value=1)
        sd = sdcard.SDCard(_sd_spi, sd_cs)
        if _data_baud:
            sd.baudrate = _data_baud  # see set_data_baud()
        uos.mount(sd, '/sd')
        _sd_dev = sd
        print("SD mounted at /sd")
        return True
    except Exception as e:
        print(f"SD mount failed: {e}")
        return False


def _release_sd():
    """Temporarily unmount /sd and .deinit() its machine.SPI object —
    see load_cart_paged_cached()'s docstring. Call mount_sd() again to
    restore access afterward."""
    global _sd_spi, _sd_dev
    _sd_dev = None
    try:
        uos.umount('/sd')
    except OSError:
        pass
    if _sd_spi is not None:
        _sd_spi.deinit()
        _sd_spi = None


def readinto_chunked(f, buf, size):
    """Read exactly `size` bytes from `f` into `buf` (from offset 0), a
    few KB at a time. Returns the number of bytes actually read (may be
    less than `size` at EOF)."""
    mv = memoryview(buf)
    pos = 0
    while pos < size:
        n = f.readinto(mv[pos: pos + min(_READ_CHUNK, size - pos)])
        if not n:
            break
        pos += n
    return pos


def load_bios_file(msx_module, path):
    """Zero-copy load into msx.get_bios_view() — see module docstring."""
    try:
        view = msx_module.get_bios_view()
        size = uos.stat(path)[6]
        if size > len(view):
            print(f"Cannot load {path}: {size} bytes exceeds {len(view)}-byte limit")
            return False
        with open(path, 'rb') as f:
            n = readinto_chunked(f, view, size)
        if not msx_module.mark_bios_loaded(n):
            print(f"Cannot load {path}: {n} bytes is not a valid BIOS size")
            return False
        print(f"Loaded {path}  ({n} bytes)")
        return True
    except OSError as e:
        print(f"Cannot open {path}: {e}")
        return False


def load_cart_simple(msx_module, slot, path):
    """In-RAM cart load only (<=32KB) — see module docstring for why
    Mega ROM paging isn't ported yet."""
    size = uos.stat(path)[6]
    if size > _CART_INRAM_MAX:
        print(f"Cart {path} ({size} bytes) exceeds the {_CART_INRAM_MAX}-byte "
              f"in-RAM limit — Mega ROM paging isn't ported to Cardputer yet")
        return False

    view = msx_module.cart_alloc(slot, size)
    if view is None:
        return False
    with open(path, 'rb') as f:
        n = readinto_chunked(f, view, size)
    if n != size:
        return False
    return msx_module.cart_finalize(slot)


def write_chunked(f, buf):
    """Write all of `buf` to `f` a few KB at a time — same one-big-SD-
    transaction concern as readinto_chunked(), on the write side."""
    mv = memoryview(buf)
    size = len(mv)
    pos = 0
    while pos < size:
        end = min(pos + _READ_CHUNK, size)
        f.write(mv[pos:end])
        pos = end


def save_state_to(msx_module, path):
    """Write CPU/VDP/mapper header + RAM + VRAM to `path` — see the Pico 2
    build's mp/msx_menu.py::save_state_to() for the full design rationale
    (avoids one large ~80KB allocation; header/RAM/VRAM are written as
    separate zero-copy pieces). VRAM is included so the screen is correct
    immediately on load."""
    header = msx_module.get_state_header()
    if not header:
        raise OSError("get_state_header() failed")
    with open(path, 'wb') as f:
        f.write(header)
        write_chunked(f, msx_module.get_ram_view())
        write_chunked(f, msx_module.get_vram_view())


def load_state_from(msx_module, path):
    """Read CPU/VDP/mapper header + RAM + VRAM from `path` (written by
    save_state_to()). Returns True on success."""
    with open(path, 'rb') as f:
        header = f.read(64)  # msx_core.h's MSX_SAVE_HDR_SZ
        if not msx_module.set_state_header(header):
            return False
        ram_view = msx_module.get_ram_view()
        vram_view = msx_module.get_vram_view()
        n_ram = readinto_chunked(f, ram_view, len(ram_view))
        n_vram = readinto_chunked(f, vram_view, len(vram_view))
    return n_ram == msx_module.RAM_SIZE and n_vram == msx_module.VRAM_SIZE


def load_cart_paged(msx_module, slot, path):
    """Mega ROM (>32KB, bank-switched) load — see module docstring for
    why this reads straight from the open SD file with no flash-cache
    step, unlike the Pico 2 build. Keeps the file open for the cart's
    lifetime (msx_core.c's cart_fetch_cb seeks+reads it on demand as the
    game bank-switches); msx.eject_cart() closes it — do not close it
    yourself."""
    size = uos.stat(path)[6]
    f = open(path, 'rb')
    try:
        # Mapper-select init code is always in the ROM's fixed first
        # page (bank 0), so a short prefix is enough for detect_mapper()
        # to find it (same reasoning as the Pico 2 build's load_cart_smart()).
        prefix_len = min(size, 8192)
        buf = bytearray(prefix_len)
        n = readinto_chunked(f, buf, prefix_len)
        mapper = msx_module.detect_mapper(memoryview(buf)[:n])
        if mapper == msx_module.MAPPER_PLAIN:
            # No bank-switch pattern found despite the ROM being large —
            # fall back to KONAMI (the most common Mega ROM mapper) rather
            # than refusing to load; a game that never switches banks
            # still runs fine paged.
            mapper = msx_module.MAPPER_KONAMI
        ok = msx_module.load_cart_paged(slot, f, size, mapper)
    except Exception:
        f.close()
        raise
    if not ok:
        f.close()
    return ok


def load_cart_paged_cached(msx_module, slot, sd_path):
    """Mega ROM load via an internal-flash staging copy, freeing the SD
    card's machine.SPI object for the duration of the C-side page-cache
    malloc() — see doc/cardputer_gotchas.md item 7.6.

    Real-hardware investigation (2026-08-23): with the ROM selector/key-
    config UI + CPU 240MHz build, msx.load_cart_paged()'s page-cache
    malloc() reliably FAILED on this no-PSRAM board. Two contributing
    fixes ended up needed together:
      1. msx_core.c's page cache now uses only MSX_CART_CACHE_BUFS (3)
         8KB buffers, LRU-shared across the 4 logical 8KB windows,
         instead of one buffer per window (4x8KB=32KB) — this board's
         usable *contiguous* C-heap tops out around 31-32KB regardless
         of what else is freed (confirmed via heap_caps_get_free_size()
         debugging directly in msx_core.c; esp32.idf_heap_info() from
         Python reported much more "free" memory than heap_caps_malloc()
         could actually hand out — most of it turned out to be a heap
         region the allocator never actually drew from for these
         requests). 3x8KB=24KB fits comfortably; the 4th window's data
         is lazily re-fetched on a cache miss instead of always being
         resident — see cart_page_ptr()/cart_page_refill() in
         msx_core.c.
      2. Even at 24KB, the SD card's own machine.SPI object
         (mount_sd()) was consuming enough C-heap that releasing it
         first (_release_sd()) still measurably helped headroom, so
         this function keeps doing that too.

    Since load_cart_paged()'s cart_fetch_cb reads whatever file object it
    was given — SD or internal flash, it doesn't care — pointing it at a
    flash copy instead of the original SD file means SD access isn't
    needed again until the *next* save/load or ROM browse, not
    continuously during gameplay bank-switches. So the sequence here is:
    stage a copy on flash (skipped if a same-size copy is already
    cached), release SD, load from the flash copy (this is also where
    the malloc happens), then reacquire SD — cart loading briefly steals
    SD's memory budget, not SD access itself.

    As a side effect, this also answers a related question this session
    explored (moving Mega ROM off SD to reduce bank-switch read latency):
    once loaded this way, ongoing bank-switch reads for cache hits come
    from internal flash, not the SD card's slower SPI-with-command-
    protocol transfers (cache misses — now possible with only 3 buffers
    for 4 windows — still cost one such read either way).
    """
    try:
        uos.mkdir(FLASH_ROM_CACHE_DIR)
    except OSError:
        pass  # already exists

    name = sd_path.rsplit('/', 1)[-1]
    flash_path = FLASH_ROM_CACHE_DIR + '/' + name

    sd_size = uos.stat(sd_path)[6]
    try:
        cached = uos.stat(flash_path)[6] == sd_size
    except OSError:
        cached = False
    if not cached:
        with open(sd_path, 'rb') as src, open(flash_path, 'wb') as dst:
            while True:
                chunk = src.read(_READ_CHUNK)
                if not chunk:
                    break
                dst.write(chunk)

    _release_sd()
    try:
        ok = load_cart_paged(msx_module, slot, flash_path)
    finally:
        mount_sd()
    return ok


def _detect_mapper_prefix(msx_module, f, size):
    """Mapper from the ROM's first 8KB — same rule as load_cart_paged()
    (bank-select init code sits in the fixed first page); PLAIN falls
    back to KONAMI there too."""
    prefix_len = min(size, 8192)
    buf = bytearray(prefix_len)
    n = readinto_chunked(f, buf, prefix_len)
    mapper = msx_module.detect_mapper(memoryview(buf)[:n])
    if mapper == msx_module.MAPPER_PLAIN:
        mapper = msx_module.MAPPER_KONAMI
    return mapper


def load_cart_flash(msx_module, slot, path):
    """Mega ROM load from the "msxcart" flash partition (2026-12-22, see
    src/msx/cart_flash.c): the whole ROM is memory-mapped, so a bank
    switch costs nothing (the page cache refilled from a file on every
    miss — Mega ROMs ran at 31-33 FPS) and no C-heap page cache is
    needed. The first load of a ROM copies it from `path` into the
    partition (a few seconds for 512KB); later loads of the same file
    (same path, size and mtime) skip the copy. Only one ROM is kept.

    Returns False — caller falls back to the page cache — if this
    firmware/partition table has no msxcart partition, the ROM is too
    big for it, or a flash write fails."""
    cap = msx_module.cart_flash_capacity()
    st = uos.stat(path)
    size = st[6]
    if cap == 0 or size > cap:
        return False
    key = "%s|%d|%d" % (path, size, st[8])
    with open(path, 'rb') as f:
        mapper = _detect_mapper_prefix(msx_module, f, size)
        if msx_module.load_cart_flash(slot, key, size, mapper):
            print("Cart in flash (cached):", path)
            return True
        print("Copying %s (%d bytes) to flash..." % (path, size))
        t0 = time.ticks_ms()
        if not msx_module.cart_flash_begin(size):
            return False
        f.seek(0)
        buf = bytearray(_READ_CHUNK)
        mv = memoryview(buf)
        off = 0
        while off < size:
            want = min(_READ_CHUNK, size - off)
            n = readinto_chunked(f, buf, want)
            if n != want:
                print("SD read short at", off)
                return False
            if n < _READ_CHUNK:
                for i in range(n, _READ_CHUNK):
                    buf[i] = 0xFF
            if not msx_module.cart_flash_write(off, mv):
                print("Flash write failed at", off)
                return False
            off += n
        if not msx_module.cart_flash_commit(key, size):
            return False
        print("Copied in %d ms" % time.ticks_diff(time.ticks_ms(), t0))
    return msx_module.load_cart_flash(slot, key, size, mapper)


def load_cart_smart(msx_module, slot, path):
    """Load a cartridge into `slot`, automatically choosing the in-RAM
    (<=32KB) or paged (Mega ROM) path based on file size. Prefer this
    over calling load_cart_simple()/load_cart_paged() directly unless you
    specifically need one or the other.

    Mega ROMs go to the "msxcart" flash partition first
    (load_cart_flash(), 2026-12-22); only if that isn't possible (no
    partition in the flashed table, ROM too big, write error) do they
    fall back to the page cache below.

    Fallback: Mega ROMs on SD are routed through load_cart_paged_cached()
    (internal-flash staging copy + a temporary SD release around the
    C-side cache malloc) — see that function's docstring for why this
    board needs it. A path already outside /sd (e.g. a ROM placed
    directly under FLASH_ROM_CACHE_DIR) skips the staging copy and SD
    release, since neither is needed in that case."""
    size = uos.stat(path)[6]
    if size <= _CART_INRAM_MAX:
        return load_cart_simple(msx_module, slot, path)
    try:
        if load_cart_flash(msx_module, slot, path):
            return True
    except OSError as e:
        print("Flash cart load failed:", e)
    print("Falling back to the page cache")
    if path.startswith('/sd/'):
        return load_cart_paged_cached(msx_module, slot, path)
    return load_cart_paged(msx_module, slot, path)


def list_roms(directory=ROM_DIR, exclude_names=()):
    """List *.ROM/*.rom files in `directory`, excluding any name in
    exclude_names (case-insensitive) — e.g. the BIOS file when picking a
    cartridge."""
    try:
        names = uos.listdir(directory)
    except OSError:
        return []
    exclude = {n.lower() for n in exclude_names}
    return sorted(
        n for n in names
        if n.lower().endswith('.rom') and n.lower() not in exclude
    )
