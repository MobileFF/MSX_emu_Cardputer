/*
 * modmsx.c — MicroPython C module for MSX1 emulator (M5Stack Cardputer /
 * ESP32-S3 port — see ../../../MSX_emu_pico2 for the original RP2350 build)
 *
 * Exposes the `msx` module to MicroPython.
 *
 * Usage from Python:
 *   import msx
 *   msx.init()
 *   msx.load_bios(bytes_obj)
 *   msx.load_cart(0, bytes_obj)       # slot 0 = cartridge slot 1
 *   msx.reset()
 *   while True:
 *       n_samples = msx.run_frame()
 *       fb  = msx.get_framebuf_view()      # bytearray, 4bpp palette-indexed
 *       pal = msx.get_palette565_view()    # bytearray, 16 x RGB565 (big-endian)
 *       # ... hand fb/pal to the Cardputer display module's blit ...
 *       audio = msx.get_audio_buf(n_samples)
 */

#include "mpconfigport.h"
#include "py/runtime.h"
#include "py/obj.h"
#include "py/objstr.h"
#include "py/mphal.h"
#include "py/stream.h"

#include "msx_core.h"
#include "cart_flash.h"

/* -----------------------------------------------------------------------
 * Single global MSX state (one MSX per Pico)
 * ----------------------------------------------------------------------- */
static msx_state_t msx_state;
static bool msx_global_initialized = false;

/* Save-state header scratch buffer — MSX_SAVE_HDR_SZ (64) bytes only.
 * The ~64KB RAM portion is NOT duplicated here: msx.get_ram_view() hands
 * out a zero-copy view of msx_state.ram directly (that memory already
 * exists as part of the live emulator state). A one-shot ~64KB
 * *contiguous* allocation from MicroPython's non-compacting GC heap
 * reliably fails with MemoryError once the heap has any scattered live
 * objects in it (measured: failed with 100KB+ nominally free after normal
 * gameplay/menu use) — this design avoids ever needing one. */
static uint8_t g_state_hdr_buf[MSX_SAVE_HDR_SZ];

/* -----------------------------------------------------------------------
 * Mega ROM (SD-backed paged cart) support
 *
 * msx.load_cart_paged() keeps an open Python file object per cart slot
 * so msx_core.c's cart_fetch_cb (cart_fetch_from_pyfile below) can seek +
 * read a fresh 8KB page whenever a bank-switch write needs one not
 * already cached. These are declared as MicroPython GC root pointers —
 * without that, the GC would have no other reference to the file object
 * and could collect it out from under this module's raw mp_obj_t copy. */
MP_REGISTER_ROOT_POINTER(mp_obj_t msx_cart_file0);
MP_REGISTER_ROOT_POINTER(mp_obj_t msx_cart_file1);

static mp_obj_t *cart_file_slot(uint8_t slot) {
    return (slot == 0) ? &MP_STATE_VM(msx_cart_file0) : &MP_STATE_VM(msx_cart_file1);
}

static bool cart_fetch_from_pyfile(void *userdata, uint8_t slot,
                                     uint32_t byte_offset, uint8_t *dest) {
    (void)userdata;
    mp_obj_t file_obj = *cart_file_slot(slot);
    if (file_obj == MP_OBJ_NULL || file_obj == mp_const_none) return false;

    int errcode = 0;
    mp_off_t pos = mp_stream_seek(file_obj, (mp_off_t)byte_offset, MP_SEEK_SET, &errcode);
    if (errcode != 0 || pos < 0) return false;

    mp_uint_t n = mp_stream_read_exactly(file_obj, dest, MSX_CART_PAGE_SIZE, &errcode);
    return (errcode == 0 && n == MSX_CART_PAGE_SIZE);
}

/* CALL/RST hook table — see its definition further below (near
 * msx.reset()) for the full comment. Forward-declared here so
 * msx_py_init() can re-link it after msx_init() zeroes msx_state.cpu.
 * call_hook, the same way msx_set_cart_fetch_cb() is re-called below. */
static void call_hook_relink(void);

/* Runtime volume, applied in msx_py_drain_audio_ring() just before the
 * samples go to I2S: out = (sample * audio_volume) >> 8, saturated to
 * int16. 256 = unity. The PSG peaks at ~12240, so gains up to ~2.6x (685)
 * cannot clip. (Until 2026-12-26 nothing on this port read this value.) */
static uint16_t audio_volume = 256;

/* Runtime one-pole IIR low-pass on the raw PSG sample stream, applied
 * BEFORE the volume scale above: state += (sample - state) >> audio_lpf_shift.
 * shift=0 disables it (state tracks sample exactly every tick — identical
 * to the unfiltered original behavior). Higher shift = heavier smoothing
 * (lower cutoff): approx cutoff_hz = (MSX_AUDIO_RATE >> shift) / (2*pi).
 * This can't remove the ~234kHz PWM carrier itself (that's a hardware
 * reconstruction-filter problem — see doc discussion), but it does smooth
 * the actual audio waveform's sample-to-sample jumps, which reduces
 * audible harshness/"stair-stepping" from the 22050 Hz sample-and-hold
 * output — adjustable live via msx.set_audio_filter() without a rebuild. */
static uint8_t audio_lpf_shift = 0;
static int32_t audio_lpf_state = 0;

/* -----------------------------------------------------------------------
 * Audio ring buffer — lock-free single-producer (main) / single-consumer (ISR)
 * Size must be a power of 2 and at least 2× (MSX_AUDIO_RATE / MSX_FPS).
 * ----------------------------------------------------------------------- */
#define AUDIO_RING_SIZE 2048u   /* ~5.6 frames of margin at 22050 Hz, 60 fps */
#define AUDIO_RING_MASK (AUDIO_RING_SIZE - 1u)

static volatile int16_t audio_ring_buf[AUDIO_RING_SIZE];
static volatile uint32_t audio_ring_write = 0; /* written by main loop only */
static volatile uint32_t audio_ring_read  = 0; /* written by the Cardputer
                                                   I2S consumer (not yet
                                                   implemented — see the
                                                   porting plan's Phase 3
                                                   audio step) */

/* -----------------------------------------------------------------------
 * msx.init()
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_init(void) {
    /* Close any cart file object left open by a previous msx.init() call
     * (e.g. re-running the script without a hardware reset in between) —
     * mirrors msx_init()'s own destroy-before-memset fix for the C-heap
     * leak this project hit earlier with the same re-run scenario. */
    for (uint8_t slot = 0; slot < 2; slot++) {
        mp_obj_t *fp = cart_file_slot(slot);
        if (*fp != MP_OBJ_NULL && *fp != mp_const_none) {
            mp_stream_close(*fp);
        }
        *fp = mp_const_none;
    }

    msx_init(&msx_state);
    /* msx_init() zeroes the whole state including cart_fetch_cb and
     * cpu.call_hook, so both must be re-registered every time (harmless/
     * idempotent otherwise). */
    msx_set_cart_fetch_cb(&msx_state, cart_fetch_from_pyfile, NULL);
    call_hook_relink();
    msx_global_initialized = true;
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(msx_py_init_obj, msx_py_init);

/* -----------------------------------------------------------------------
 * msx.load_bios(data: bytes | bytearray) -> bool
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_load_bios(mp_obj_t data_obj) {
    mp_buffer_info_t buf;
    mp_get_buffer_raise(data_obj, &buf, MP_BUFFER_READ);
    bool ok = msx_load_bios(&msx_state, (const uint8_t *)buf.buf,
                             (uint32_t)buf.len);
    return mp_obj_new_bool(ok);
}
static MP_DEFINE_CONST_FUN_OBJ_1(msx_py_load_bios_obj, msx_py_load_bios);

/* -----------------------------------------------------------------------
 * msx.get_bios_view() -> bytearray
 * Zero-copy view of the 32KB BIOS buffer (msx->bios) — always available,
 * whether or not a BIOS has been loaded yet. Pair with f.readinto() to
 * load the BIOS straight from a file without a separate ~32KB scratch
 * buffer, then msx.mark_bios_loaded(n) to validate/finalize. See
 * msx_mark_bios_loaded()'s comment in msx_core.c for why this exists.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_get_bios_view(void) {
    return mp_obj_new_bytearray_by_ref(MSX_BIOS_SIZE, msx_get_bios_ptr(&msx_state));
}
static MP_DEFINE_CONST_FUN_OBJ_0(msx_py_get_bios_view_obj, msx_py_get_bios_view);

/* -----------------------------------------------------------------------
 * msx.mark_bios_loaded(size: int) -> bool
 * Call after writing the BIOS image directly into msx.get_bios_view()
 * (e.g. via f.readinto()) instead of msx.load_bios()'s own copy.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_mark_bios_loaded(mp_obj_t size_obj) {
    bool ok = msx_mark_bios_loaded(&msx_state, (uint32_t)mp_obj_get_int(size_obj));
    return mp_obj_new_bool(ok);
}
static MP_DEFINE_CONST_FUN_OBJ_1(msx_py_mark_bios_loaded_obj, msx_py_mark_bios_loaded);

/* -----------------------------------------------------------------------
 * msx.load_cart(slot: int, data: bytes | bytearray, mapper: int = 0) -> bool
 * slot: 0 = cartridge slot 1, 1 = cartridge slot 2
 * mapper: 0=PLAIN/auto-detect, 1=ASCII8, 2=ASCII16, 3=KONAMI
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_load_cart(size_t n_args, const mp_obj_t *args) {
    uint8_t slot   = (uint8_t)mp_obj_get_int(args[0]);
    mp_buffer_info_t buf;
    mp_get_buffer_raise(args[1], &buf, MP_BUFFER_READ);
    uint8_t mapper = (n_args >= 3) ? (uint8_t)mp_obj_get_int(args[2]) : MSX_MAPPER_PLAIN;
    bool ok = msx_load_cart(&msx_state, slot,
                             (const uint8_t *)buf.buf, (uint32_t)buf.len,
                             mapper);
    return mp_obj_new_bool(ok);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(msx_py_load_cart_obj, 2, 3,
                                            msx_py_load_cart);

/* -----------------------------------------------------------------------
 * msx.cart_alloc(slot: int, size: int) -> bytearray | None
 * Two-phase, zero-copy alternative to msx.load_cart() — see
 * msx_cart_alloc()'s comment in msx_core.c. Mallocs msx->cart[slot] and
 * returns a zero-copy view of it (None on failure) so the caller can
 * f.readinto() the ROM straight into it without a separate scratch
 * buffer; pair with msx.cart_finalize().
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_cart_alloc(mp_obj_t slot_obj, mp_obj_t size_obj) {
    uint8_t slot = (uint8_t)mp_obj_get_int(slot_obj);
    uint32_t size = (uint32_t)mp_obj_get_int(size_obj);
    uint8_t *ptr = msx_cart_alloc(&msx_state, slot, size);
    if (!ptr) return mp_const_none;
    return mp_obj_new_bytearray_by_ref(size, ptr);
}
static MP_DEFINE_CONST_FUN_OBJ_2(msx_py_cart_alloc_obj, msx_py_cart_alloc);

/* -----------------------------------------------------------------------
 * msx.cart_finalize(slot: int, mapper: int = 0) -> bool
 * Call after writing the ROM into msx.cart_alloc()'s returned view —
 * does the mapper-detect/bank-init work msx.load_cart() normally does
 * right after its own copy.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_cart_finalize(size_t n_args, const mp_obj_t *args) {
    uint8_t slot   = (uint8_t)mp_obj_get_int(args[0]);
    uint8_t mapper = (n_args >= 2) ? (uint8_t)mp_obj_get_int(args[1]) : MSX_MAPPER_PLAIN;
    bool ok = msx_cart_finalize(&msx_state, slot, mapper);
    return mp_obj_new_bool(ok);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(msx_py_cart_finalize_obj, 1, 2,
                                            msx_py_cart_finalize);

/* -----------------------------------------------------------------------
 * msx.load_cart_paged(slot: int, file_obj, size: int, mapper: int) -> bool
 *
 * Mega ROM support: load a large (>~64KB) bank-switched cartridge
 * without ever holding the whole ROM in RAM. file_obj must already be
 * open (e.g. open(path, 'rb')) and seekable; this module keeps its own
 * reference to it (rooted against the GC) and reads individual 8KB
 * pages from it on demand as the game bank-switches — only 32KB is ever
 * resident at once, regardless of the ROM's real size. Do not close
 * file_obj yourself; msx.eject_cart() closes it. mapper must be
 * explicit (ASCII8/ASCII16/KONAMI — see msx.detect_mapper()); PLAIN is
 * rejected since paging only makes sense for bank-switched carts.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_load_cart_paged(size_t n_args, const mp_obj_t *args) {
    uint8_t  slot   = (uint8_t)mp_obj_get_int(args[0]);
    mp_obj_t file_obj = args[1];
    uint32_t size   = (uint32_t)mp_obj_get_int(args[2]);
    uint8_t  mapper = (uint8_t)mp_obj_get_int(args[3]);
    (void)n_args;

    if (slot > 1) return mp_obj_new_bool(false);

    /* Store the file reference BEFORE calling msx_load_cart_paged():
     * its initial cache prefill (loading the 4 starting pages) happens
     * synchronously inside that call via the fetch callback, which reads
     * this same reference — setting it afterward left the prefill
     * fetching against no file (silently failing) and the cache holding
     * whatever stale/uninitialized heap bytes happened to be there. */
    *cart_file_slot(slot) = file_obj;

    bool ok = msx_load_cart_paged(&msx_state, slot, size, mapper);
    if (!ok) {
        *cart_file_slot(slot) = mp_const_none;
    }
    return mp_obj_new_bool(ok);
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(msx_py_load_cart_paged_obj, 4, 4,
                                            msx_py_load_cart_paged);

/* -----------------------------------------------------------------------
 * Mega ROM in the "msxcart" flash partition (cart_flash.c, 2026-12-22)
 *
 * msx.cart_flash_capacity() -> int     largest ROM that fits (0 = none)
 * msx.load_cart_flash(slot, key, size, mapper) -> bool
 *     If the partition already holds the ROM recorded under (key, size),
 *     map it and load it into `slot` (no RAM, no page fetches). False if
 *     not there — copy it with the three calls below, then retry.
 * msx.cart_flash_begin(size) -> bool   eject any cart still pointing into
 *     the old copy, then invalidate it
 * msx.cart_flash_write(offset, buf) -> bool   4KB multiples, in order
 * msx.cart_flash_commit(key, size) -> bool    record the header
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_cart_flash_capacity(void) {
    return mp_obj_new_int_from_uint(cart_flash_capacity());
}
static MP_DEFINE_CONST_FUN_OBJ_0(msx_py_cart_flash_capacity_obj, msx_py_cart_flash_capacity);

static void close_cart_file(uint8_t slot) {
    mp_obj_t *fp = cart_file_slot(slot);
    if (*fp != MP_OBJ_NULL && *fp != mp_const_none) {
        mp_stream_close(*fp);
    }
    *fp = mp_const_none;
}

static mp_obj_t msx_py_load_cart_flash(size_t n_args, const mp_obj_t *args) {
    (void)n_args;
    uint8_t  slot = (uint8_t)mp_obj_get_int(args[0]);
    size_t   key_len;
    const char *key = mp_obj_str_get_data(args[1], &key_len);
    uint32_t size   = (uint32_t)mp_obj_get_int(args[2]);
    uint8_t  mapper = (uint8_t)mp_obj_get_int(args[3]);
    if (slot > 1) return mp_const_false;
    const uint8_t *rom = cart_flash_lookup(key, key_len, size);
    if (!rom) return mp_const_false;
    close_cart_file(slot);   /* a previous paged cart's file, if any */
    return mp_obj_new_bool(msx_load_cart_mapped(&msx_state, slot, rom, size, mapper));
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(msx_py_load_cart_flash_obj, 4, 4,
                                            msx_py_load_cart_flash);

static mp_obj_t msx_py_cart_flash_begin(mp_obj_t size_obj) {
    for (uint8_t slot = 0; slot < 2; slot++) {
        if (msx_state.cart_in_flash[slot]) msx_eject_cart(&msx_state, slot);
    }
    return mp_obj_new_bool(cart_flash_begin((uint32_t)mp_obj_get_int(size_obj)));
}
static MP_DEFINE_CONST_FUN_OBJ_1(msx_py_cart_flash_begin_obj, msx_py_cart_flash_begin);

static mp_obj_t msx_py_cart_flash_write(mp_obj_t offset_obj, mp_obj_t buf_obj) {
    mp_buffer_info_t buf;
    mp_get_buffer_raise(buf_obj, &buf, MP_BUFFER_READ);
    return mp_obj_new_bool(cart_flash_write((uint32_t)mp_obj_get_int(offset_obj),
                                            (const uint8_t *)buf.buf, buf.len));
}
static MP_DEFINE_CONST_FUN_OBJ_2(msx_py_cart_flash_write_obj, msx_py_cart_flash_write);

static mp_obj_t msx_py_cart_flash_commit(mp_obj_t key_obj, mp_obj_t size_obj) {
    size_t key_len;
    const char *key = mp_obj_str_get_data(key_obj, &key_len);
    return mp_obj_new_bool(cart_flash_commit(key, key_len,
                                             (uint32_t)mp_obj_get_int(size_obj)));
}
static MP_DEFINE_CONST_FUN_OBJ_2(msx_py_cart_flash_commit_obj, msx_py_cart_flash_commit);

/* -----------------------------------------------------------------------
 * msx.detect_mapper(data: bytes | bytearray) -> int
 * Run the mapper-detection heuristic against a caller-supplied buffer
 * (e.g. just the first 64KB of a large ROM, read separately) — lets
 * Python choose the mapper for msx.load_cart_paged() without needing
 * the whole ROM in RAM.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_detect_mapper(mp_obj_t data_obj) {
    mp_buffer_info_t buf;
    mp_get_buffer_raise(data_obj, &buf, MP_BUFFER_READ);
    uint8_t mapper = msx_detect_mapper((const uint8_t *)buf.buf, (uint32_t)buf.len);
    return mp_obj_new_int(mapper);
}
static MP_DEFINE_CONST_FUN_OBJ_1(msx_py_detect_mapper_obj, msx_py_detect_mapper);

/* -----------------------------------------------------------------------
 * msx.eject_cart(slot: int)
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_eject_cart(mp_obj_t slot_obj) {
    uint8_t slot = (uint8_t)mp_obj_get_int(slot_obj);
    msx_eject_cart(&msx_state, slot);
    if (slot <= 1) {
        mp_obj_t *fp = cart_file_slot(slot);
        if (*fp != MP_OBJ_NULL && *fp != mp_const_none) {
            mp_stream_close(*fp);
        }
        *fp = mp_const_none;
    }
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(msx_py_eject_cart_obj, msx_py_eject_cart);

/* -----------------------------------------------------------------------
 * msx.is_cart_paged(slot: int) -> bool
 * True if the cart in `slot` is SD-backed/paged (Mega ROM) rather than
 * fully in-RAM. Bank-switch fetches for a paged cart read from SD mid-
 * frame, which conflicts with a concurrent display DMA transfer on the
 * shared SPI1 bus — callers should skip the pipelined
 * render-while-computing-next-frame loop ordering when this is true.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_is_cart_paged(mp_obj_t slot_obj) {
    uint8_t slot = (uint8_t)mp_obj_get_int(slot_obj);
    if (slot > 1) return mp_obj_new_bool(false);
    return mp_obj_new_bool(msx_state.cart_paged[slot]);
}
static MP_DEFINE_CONST_FUN_OBJ_1(msx_py_is_cart_paged_obj, msx_py_is_cart_paged);

/* -----------------------------------------------------------------------
 * CALL/RST hook table
 *
 * Lets Python register a callback that fires whenever the Z80 executes a
 * CALL/RST targeting a specific address, in place of the real subroutine
 * — e.g. to replace a piece of the MSX BIOS with a native implementation.
 * The actual interception point lives in z80.c's call() (see z80.h's
 * call_hook comment); this table + dispatcher is the Python-facing half,
 * deliberately kept entirely in this MicroPython binding layer (msx_core.c
 * itself has no notion of hooks, same separation as the rest of this
 * file's C-core/Python-binding split).
 *
 * Same design as the CAL-hook mechanism this project's sibling PB-1000
 * emulator has for its HD61700 CPU core — but the Z80 has real CALL/RST
 * instructions (unlike the HD61700, whose BASIC-level "CALL" is just
 * push+JP with no dedicated opcode), so the hook only needs to run at
 * actual CALL/RST execution rather than being checked before every single
 * instruction fetch.
 * ----------------------------------------------------------------------- */
#define CALL_HOOK_MAX 16
static uint16_t call_hook_addrs[CALL_HOOK_MAX];
static mp_obj_t  call_hook_fns[CALL_HOOK_MAX];  /* static = scanned by conservative GC */
static bool      call_hook_enabled[CALL_HOOK_MAX];
static int       call_hook_count = 0;

static bool c_call_hook_dispatcher(void *userdata, uint16_t addr) {
    (void)userdata;
    for (int i = 0; i < call_hook_count; i++) {
        if (call_hook_addrs[i] == addr && call_hook_enabled[i]) {
            mp_call_function_0(call_hook_fns[i]);
            return true;
        }
    }
    return false;
}

/* Re-link msx_state.cpu.call_hook after anything that re-runs z80_init()
 * (msx_init()/msx_reset()) — that zeroes the field along with the other
 * callback pointers, same reason msx_set_cart_fetch_cb() has to be
 * re-called after msx_init() elsewhere in this file. No-op if no hooks
 * are registered. */
static void call_hook_relink(void) {
    if (call_hook_count > 0) {
        msx_state.cpu.call_hook = c_call_hook_dispatcher;
    }
}

/* -----------------------------------------------------------------------
 * msx.set_call_hook(address: int, callable)
 * Registers (or replaces) the hook for `address`. `callable` is invoked
 * with no arguments each time a CALL/RST targeting `address` would
 * execute; the actual CALL/RST is then skipped (see z80.h's call_hook
 * comment) — the callable is responsible for whatever the replaced
 * subroutine should do (e.g. via msx.get_ram_view(), msx.debug_peek(),
 * future register-access API, etc.).
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_set_call_hook(mp_obj_t addr_obj, mp_obj_t fn_obj) {
    uint16_t addr = (uint16_t)mp_obj_get_int(addr_obj);
    for (int i = 0; i < call_hook_count; i++) {
        if (call_hook_addrs[i] == addr) {
            call_hook_fns[i] = fn_obj;
            call_hook_enabled[i] = true;
            msx_state.cpu.call_hook = c_call_hook_dispatcher;
            return mp_const_none;
        }
    }
    if (call_hook_count >= CALL_HOOK_MAX) {
        mp_raise_ValueError(MP_ERROR_TEXT("too many call hooks"));
    }
    call_hook_addrs[call_hook_count]   = addr;
    call_hook_fns[call_hook_count]     = fn_obj;
    call_hook_enabled[call_hook_count] = true;
    call_hook_count++;
    msx_state.cpu.call_hook = c_call_hook_dispatcher;
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_2(msx_py_set_call_hook_obj, msx_py_set_call_hook);

/* -----------------------------------------------------------------------
 * msx.clear_call_hook(address: int)
 * Unregisters the hook for `address`, if any.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_clear_call_hook(mp_obj_t addr_obj) {
    uint16_t addr = (uint16_t)mp_obj_get_int(addr_obj);
    for (int i = 0; i < call_hook_count; i++) {
        if (call_hook_addrs[i] == addr) {
            call_hook_count--;
            call_hook_addrs[i]   = call_hook_addrs[call_hook_count];
            call_hook_fns[i]     = call_hook_fns[call_hook_count];
            call_hook_enabled[i] = call_hook_enabled[call_hook_count];
            call_hook_fns[call_hook_count] = MP_OBJ_NULL; /* release GC ref */
            break;
        }
    }
    if (call_hook_count == 0) {
        msx_state.cpu.call_hook = NULL;
    }
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(msx_py_clear_call_hook_obj, msx_py_clear_call_hook);

/* -----------------------------------------------------------------------
 * msx.set_call_hook_enabled(address: int, enabled: bool)
 * Enables or disables a registered hook without unregistering it.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_set_call_hook_enabled(mp_obj_t addr_obj, mp_obj_t enabled_obj) {
    uint16_t addr = (uint16_t)mp_obj_get_int(addr_obj);
    bool enabled = mp_obj_is_true(enabled_obj);
    for (int i = 0; i < call_hook_count; i++) {
        if (call_hook_addrs[i] == addr) {
            call_hook_enabled[i] = enabled;
            break;
        }
    }
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_2(msx_py_set_call_hook_enabled_obj, msx_py_set_call_hook_enabled);

/* -----------------------------------------------------------------------
 * msx.reset()
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_reset(void) {
    msx_reset(&msx_state);
    call_hook_relink();
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(msx_py_reset_obj, msx_py_reset);

/* -----------------------------------------------------------------------
 * msx.run_frame() -> int
 * Executes one MSX frame (~59659 Z80 T-states), renders VDP to framebuf,
 * generates PSG audio samples, and pushes them to the audio ring buffer.
 * Returns: number of audio samples pushed this frame.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_run_frame(void) {
    uint32_t n = msx_run_frame(&msx_state);

    /* Push audio samples into ring buffer (non-blocking, drop if full).
     * Producer side is hardware-independent; the Cardputer I2S consumer
     * that drains audio_ring_read is not yet implemented (Phase 3). */
    for (uint32_t i = 0; i < n; i++) {
        uint32_t w = audio_ring_write;
        /* Ring is full when (w - r) >= AUDIO_RING_SIZE */
        if ((w - audio_ring_read) < AUDIO_RING_SIZE) {
            audio_ring_buf[w & AUDIO_RING_MASK] = msx_state.audio_buf[i];
            __sync_synchronize();       /* ensure data visible before pointer */
            audio_ring_write = w + 1u;
        }
        /* If full, silently drop — prevents lag if display is slow */
    }

    return mp_obj_new_int((mp_int_t)n);
}
static MP_DEFINE_CONST_FUN_OBJ_0(msx_py_run_frame_obj, msx_py_run_frame);

/* -----------------------------------------------------------------------
 * msx.set_joystick(port, state)
 * port: 0=JOY1, 1=JOY2. state: active-low bitmask — bit0 Up, bit1 Down,
 * bit2 Left, bit3 Right, bit4 TriggerA, bit5 TriggerB (0=pressed).
 * Call once per frame from the Python GPIO poll.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_set_joystick(mp_obj_t port_obj, mp_obj_t state_obj) {
    uint8_t port  = (uint8_t)mp_obj_get_int(port_obj);
    uint8_t state = (uint8_t)mp_obj_get_int(state_obj);
    msx_set_joystick(&msx_state, port, state);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_2(msx_py_set_joystick_obj, msx_py_set_joystick);

/* -----------------------------------------------------------------------
 * msx.get_framebuf_view() -> bytearray
 * Zero-copy view of the 4bpp palette-indexed framebuffer (MSX_FRAMEBUF_SIZE
 * = 24576 bytes, 2 pixels/byte — see msx_core.h). For the Cardputer display
 * module's blit (256x192 -> 240x135 downscale + RGB565 conversion via
 * msx.get_palette565_view()), not for direct display.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_get_framebuf_view(void) {
    return mp_obj_new_bytearray_by_ref(
        MSX_FRAMEBUF_SIZE, msx_get_framebuf_ptr(&msx_state));
}
static MP_DEFINE_CONST_FUN_OBJ_0(msx_py_get_framebuf_view_obj, msx_py_get_framebuf_view);

/* -----------------------------------------------------------------------
 * msx.get_palette565_view() -> bytearray
 * Zero-copy view of the 16-entry TMS9918 palette, pre-converted to RGB565
 * (big-endian, 32 bytes total) — index with the 4-bit nibbles from
 * msx.get_framebuf_view() to get each pixel's display color.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_get_palette565_view(void) {
    return mp_obj_new_bytearray_by_ref(
        16 * sizeof(uint16_t), (void *)msx_get_palette565_ptr(&msx_state));
}
static MP_DEFINE_CONST_FUN_OBJ_0(msx_py_get_palette565_view_obj, msx_py_get_palette565_view);

/* -----------------------------------------------------------------------
 * msx.get_audio_buf(n: int) -> memoryview
 * Returns a view of the first n audio samples (int16_t) from this frame.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_get_audio_buf(mp_obj_t n_obj) {
    uint32_t n = (uint32_t)mp_obj_get_int(n_obj);
    if (n > MSX_AUDIO_BUF_SIZE) n = MSX_AUDIO_BUF_SIZE;
    return mp_obj_new_bytearray_by_ref(n * sizeof(int16_t),
                                        msx_state.audio_buf);
}
static MP_DEFINE_CONST_FUN_OBJ_1(msx_py_get_audio_buf_obj, msx_py_get_audio_buf);

/* -----------------------------------------------------------------------
 * msx.set_key_matrix(row: int, col_mask: int)
 * Set one row of the MSX keyboard matrix.
 * col_mask is active-low: 0 = key pressed, 1 = key released (per bit).
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_set_key_matrix(mp_obj_t row_obj, mp_obj_t mask_obj) {
    uint8_t row  = (uint8_t)mp_obj_get_int(row_obj);
    uint8_t mask = (uint8_t)mp_obj_get_int(mask_obj);
    msx_set_key_matrix(&msx_state, row, mask);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_2(msx_py_set_key_matrix_obj,
                                   msx_py_set_key_matrix);

/* -----------------------------------------------------------------------
 * msx.clear_keys()
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_clear_keys(void) {
    msx_clear_keys(&msx_state);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_0(msx_py_clear_keys_obj, msx_py_clear_keys);

/* -----------------------------------------------------------------------
 * msx.set_audio_volume(level: int)
 * level: 0 = silent, 256 = unity (default). Higher values amplify; above
 * ~685 loud passages may saturate. Applied by drain_audio_ring(), so it
 * takes effect on the next call.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_set_audio_volume(mp_obj_t level_obj) {
    mp_int_t level = mp_obj_get_int(level_obj);
    if (level < 0) level = 0;
    if (level > 0xFFFF) level = 0xFFFF;
    audio_volume = (uint16_t)level;
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(msx_py_set_audio_volume_obj,
                                   msx_py_set_audio_volume);

/* -----------------------------------------------------------------------
 * msx.set_audio_filter(shift: int)
 * shift: 0 disables the low-pass (default, original unfiltered sound).
 * 1-6 apply progressively heavier one-pole IIR smoothing on the raw PSG
 * sample stream (approx cutoff_hz = (22050 >> shift) / (2*pi) — e.g.
 * shift=2 -> ~877Hz, shift=1 -> ~1755Hz). Smooths sample-to-sample jumps
 * to reduce harshness/crackle on a passive piezo buzzer; trades away some
 * high-frequency clarity. Takes effect immediately, no reinit needed.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_set_audio_filter(mp_obj_t shift_obj) {
    mp_int_t shift = mp_obj_get_int(shift_obj);
    if (shift < 0) shift = 0;
    if (shift > 15) shift = 15;
    audio_lpf_shift = (uint8_t)shift;
    audio_lpf_state = 0;
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(msx_py_set_audio_filter_obj,
                                   msx_py_set_audio_filter);

/* -----------------------------------------------------------------------
 * msx.get_audio_volume() -> int / msx.get_audio_filter() -> int
 * Read back the current runtime audio settings (e.g. for a settings menu
 * to display current values before adjusting them).
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_get_audio_volume(void) {
    return mp_obj_new_int(audio_volume);
}
static MP_DEFINE_CONST_FUN_OBJ_0(msx_py_get_audio_volume_obj,
                                   msx_py_get_audio_volume);

static mp_obj_t msx_py_get_audio_filter(void) {
    return mp_obj_new_int(audio_lpf_shift);
}
static MP_DEFINE_CONST_FUN_OBJ_0(msx_py_get_audio_filter_obj,
                                   msx_py_get_audio_filter);

/* -----------------------------------------------------------------------
 * msx.get_audio_ring_level() -> int
 * Returns: number of samples currently queued in the audio ring buffer.
 * Useful for monitoring lag / underrun from Python.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_get_audio_ring_level(void) {
    uint32_t level = audio_ring_write - audio_ring_read;
    return mp_obj_new_int((mp_int_t)level);
}
static MP_DEFINE_CONST_FUN_OBJ_0(msx_py_get_audio_ring_level_obj,
                                   msx_py_get_audio_ring_level);

/* -----------------------------------------------------------------------
 * msx.drain_audio_ring(n: int) -> bytes
 * Pops up to n samples (int16, native-endian, mono), scaled by
 * set_audio_volume(), from the audio ring
 * buffer — fed every msx.run_frame() call — for the caller to write to
 * machine.I2S (see mp/cardputer_audio.py). Never blocks: returns fewer
 * than n samples' worth (possibly zero bytes) if that many aren't queued
 * yet, rather than waiting. Static scratch buffer sized to the ring
 * itself, so a single call can never be asked to drain more than exists.
 * ----------------------------------------------------------------------- */
static int16_t audio_drain_scratch[AUDIO_RING_SIZE];

static mp_obj_t msx_py_drain_audio_ring(mp_obj_t n_obj) {
    uint32_t want = (uint32_t)mp_obj_get_int(n_obj);
    uint32_t avail = audio_ring_write - audio_ring_read;
    if (want > avail) want = avail;
    if (want > AUDIO_RING_SIZE) want = AUDIO_RING_SIZE;

    uint32_t r = audio_ring_read;
    int32_t vol = audio_volume;
    for (uint32_t i = 0; i < want; i++) {
        /* int64: audio_volume can be up to 0xFFFF */
        int32_t s = (int32_t)(((int64_t)audio_ring_buf[(r + i) & AUDIO_RING_MASK] * vol) >> 8);
        if (s > 32767) s = 32767;
        if (s < -32768) s = -32768;
        audio_drain_scratch[i] = (int16_t)s;
    }
    __sync_synchronize();  /* ensure reads above complete before publishing r */
    audio_ring_read = r + want;

    return mp_obj_new_bytes((const byte *)audio_drain_scratch,
                             want * sizeof(int16_t));
}
static MP_DEFINE_CONST_FUN_OBJ_1(msx_py_drain_audio_ring_obj,
                                   msx_py_drain_audio_ring);

/* -----------------------------------------------------------------------
 * msx.get_cart_fetch_stats() -> (bankswitch_count, fetch_count)
 * Cumulative since boot — see msx_get_cart_fetch_stats()'s comment.
 * bankswitch_count: every bank-select register write for a paged
 * (megarom) cart. fetch_count: the subset that missed the 32KB resident
 * cache and paid a synchronous flash-file read, stalling that frame.
 * Sample the delta over a known interval (e.g. every N frames) to get a
 * fetches/sec figure comparable against the FPS drop on megarom titles.
 * Always (0, 0) for non-paged (plain ROM) carts.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_get_cart_fetch_stats(void) {
    uint32_t bankswitch_count, fetch_count;
    msx_get_cart_fetch_stats(&msx_state, &bankswitch_count, &fetch_count);
    mp_obj_t items[2] = {
        mp_obj_new_int_from_uint(bankswitch_count),
        mp_obj_new_int_from_uint(fetch_count),
    };
    return mp_obj_new_tuple(2, items);
}
static MP_DEFINE_CONST_FUN_OBJ_0(msx_py_get_cart_fetch_stats_obj,
                                   msx_py_get_cart_fetch_stats);

/* -----------------------------------------------------------------------
 * msx.is_ready() -> bool
 * Returns True if init() and load_bios() have been called.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_is_ready(void) {
    return mp_obj_new_bool(msx_global_initialized && msx_state.bios_loaded);
}
static MP_DEFINE_CONST_FUN_OBJ_0(msx_py_is_ready_obj, msx_py_is_ready);

/* -----------------------------------------------------------------------
 * msx.get_vdp_reg(reg: int) -> int
 * Read a TMS9918A register value (0–7) for debugging.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_get_vdp_reg(mp_obj_t reg_obj) {
    uint8_t reg = (uint8_t)mp_obj_get_int(reg_obj);
    if (!msx_state.vdp || reg >= TMS_NUM_REGISTERS) return mp_obj_new_int(0);
    return mp_obj_new_int(vrEmuTms9918RegValue(msx_state.vdp,
                                                (vrEmuTms9918Register)reg));
}
static MP_DEFINE_CONST_FUN_OBJ_1(msx_py_get_vdp_reg_obj, msx_py_get_vdp_reg);

/* -----------------------------------------------------------------------
 * msx.get_ram_view() -> bytearray
 * Zero-copy view of the live 64KB MSX RAM (msx_state.ram) — for
 * save-state, f.write() this directly; for load-state, f.readinto() this
 * directly. No allocation at all: this is memory the emulator already
 * has, whether or not save-state is ever used.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_get_ram_view(void) {
    return mp_obj_new_bytearray_by_ref(MSX_RAM_SIZE, msx_state.ram);
}
static MP_DEFINE_CONST_FUN_OBJ_0(msx_py_get_ram_view_obj, msx_py_get_ram_view);

/* -----------------------------------------------------------------------
 * msx.get_vram_view() -> bytearray
 * Zero-copy view of the live 16KB VDP VRAM (pattern/name/color tables,
 * sprites) — same rationale as get_ram_view(). Save/restoring this too
 * (in addition to RAM + registers) means the screen is correct
 * immediately after loading a save-state instead of looking corrupted
 * until the game's own code next redraws it.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_get_vram_view(void) {
    uint8_t *vram = msx_get_vram_ptr(&msx_state);
    if (!vram) return mp_const_false;
    return mp_obj_new_bytearray_by_ref(MSX_VRAM_SIZE, vram);
}
static MP_DEFINE_CONST_FUN_OBJ_0(msx_py_get_vram_view_obj, msx_py_get_vram_view);

/* -----------------------------------------------------------------------
 * msx.get_state_header() -> bytearray
 * Serializes everything BUT ram[] (CPU/VDP/mapper registers etc, 64
 * bytes total — see MSX_SAVE_HDR_SZ) into a small static buffer and
 * returns a zero-copy view of it. Pair with get_ram_view() for the full
 * save-state; splitting it this way means save/load never needs a large
 * (~64KB) contiguous allocation (see g_state_hdr_buf's comment for why
 * that reliably fails with MemoryError under normal use).
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_get_state_header(void) {
    if (!msx_save_state_header(&msx_state, g_state_hdr_buf, sizeof(g_state_hdr_buf))) {
        return mp_const_false;
    }
    return mp_obj_new_bytearray_by_ref(sizeof(g_state_hdr_buf), g_state_hdr_buf);
}
static MP_DEFINE_CONST_FUN_OBJ_0(msx_py_get_state_header_obj, msx_py_get_state_header);

/* -----------------------------------------------------------------------
 * msx.set_state_header(data: bytes | bytearray) -> bool
 * Applies a header previously returned by get_state_header() (CPU/VDP/
 * mapper registers). Call this, then f.readinto(msx.get_ram_view()), to
 * fully restore a save-state.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_set_state_header(mp_obj_t data_obj) {
    mp_buffer_info_t buf;
    mp_get_buffer_raise(data_obj, &buf, MP_BUFFER_READ);
    bool ok = msx_load_state_header(&msx_state, buf.buf, buf.len);
    return mp_obj_new_bool(ok);
}
static MP_DEFINE_CONST_FUN_OBJ_1(msx_py_set_state_header_obj, msx_py_set_state_header);

/* -----------------------------------------------------------------------
 * Debug: msx.debug_step(n) -> pc
 * Executes exactly n raw Z80 instructions (no VDP/audio/frame timing).
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_debug_step(mp_obj_t n_obj) {
    uint32_t n = (uint32_t)mp_obj_get_int(n_obj);
    uint16_t pc = msx_debug_step(&msx_state, n);
    return mp_obj_new_int(pc);
}
static MP_DEFINE_CONST_FUN_OBJ_1(msx_py_debug_step_obj, msx_py_debug_step);

/* -----------------------------------------------------------------------
 * Debug: msx.debug_cpu() ->
 *   (pc, sp, a, f, bc, de, hl, ix, iy, cyc, halted, iff1, int_mode)
 * The first 9 fields are exactly msx.debug_set_cpu()'s argument list, in
 * the same order — read, tweak what you need, write back.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_debug_cpu(void) {
    msx_debug_cpu_t c;
    msx_debug_get_cpu(&msx_state, &c);
    mp_obj_t items[13] = {
        mp_obj_new_int(c.pc),
        mp_obj_new_int(c.sp),
        mp_obj_new_int(c.a),
        mp_obj_new_int(c.f),
        mp_obj_new_int(c.bc),
        mp_obj_new_int(c.de),
        mp_obj_new_int(c.hl),
        mp_obj_new_int(c.ix),
        mp_obj_new_int(c.iy),
        mp_obj_new_int(c.cyc),
        mp_obj_new_bool(c.halted),
        mp_obj_new_bool(c.iff1),
        mp_obj_new_int(c.int_mode),
    };
    return mp_obj_new_tuple(13, items);
}
static MP_DEFINE_CONST_FUN_OBJ_0(msx_py_debug_cpu_obj, msx_py_debug_cpu);

/* -----------------------------------------------------------------------
 * Debug: msx.debug_set_cpu(pc, sp, a, f, bc, de, hl, ix, iy)
 * Writes registers back into the live CPU. Meant to be called from
 * inside a msx.set_call_hook() callback (which otherwise has no way to
 * see or affect the registers of the CALL/RST it just replaced) to leave
 * behind whatever result the real subroutine would have — e.g. a return
 * value in HL, a status flag in F. cyc/halted/iff1/int_mode are not
 * settable here; see the interrupt-vector caveat in doc/extension_api.md.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_debug_set_cpu(size_t n_args, const mp_obj_t *args) {
    (void)n_args; /* fixed at 9 via MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN below */
    msx_debug_set_cpu(&msx_state,
        (uint16_t)mp_obj_get_int(args[0]),  /* pc */
        (uint16_t)mp_obj_get_int(args[1]),  /* sp */
        (uint8_t) mp_obj_get_int(args[2]),  /* a  */
        (uint8_t) mp_obj_get_int(args[3]),  /* f  */
        (uint16_t)mp_obj_get_int(args[4]),  /* bc */
        (uint16_t)mp_obj_get_int(args[5]),  /* de */
        (uint16_t)mp_obj_get_int(args[6]),  /* hl */
        (uint16_t)mp_obj_get_int(args[7]),  /* ix */
        (uint16_t)mp_obj_get_int(args[8])); /* iy */
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(msx_py_debug_set_cpu_obj, 9, 9,
                                            msx_py_debug_set_cpu);

/* -----------------------------------------------------------------------
 * Debug: msx.debug_peek(addr) -> byte
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_debug_peek(mp_obj_t addr_obj) {
    uint16_t addr = (uint16_t)mp_obj_get_int(addr_obj);
    return mp_obj_new_int(msx_debug_peek(&msx_state, addr));
}
static MP_DEFINE_CONST_FUN_OBJ_1(msx_py_debug_peek_obj, msx_py_debug_peek);

/* -----------------------------------------------------------------------
 * Debug: msx.debug_poke(addr, value) — writes one byte through the
 * current slot mapping (same path as a Z80 write instruction). No-op if
 * the mapped-in slot at that page is ROM (cartridge/BIOS), same as real
 * hardware. Pairs with msx.debug_peek(); together they let a test script
 * plant a tiny machine-code snippet directly into MSX RAM.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_debug_poke(mp_obj_t addr_obj, mp_obj_t value_obj) {
    uint16_t addr = (uint16_t)mp_obj_get_int(addr_obj);
    uint8_t value = (uint8_t)mp_obj_get_int(value_obj);
    msx_mem_write(&msx_state, addr, value);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_2(msx_py_debug_poke_obj, msx_py_debug_poke);

/* -----------------------------------------------------------------------
 * Debug: msx.debug_get_slot() -> int / msx.debug_set_slot(value: int)
 * Direct access to the PPI port A slot-select register (2 bits per 16KB
 * page, page 0 = bits 0-1 .. page 3 = bits 6-7; 3 = RAM in this emulator,
 * see MSX_RAM_SIZE's comment in msx_core.h). Right after msx.reset() this
 * is 0 (every page mapped to BIOS ROM, matching real MSX cold-boot
 * state) — BIOS itself maps RAM into page 3 during its own startup, but
 * a test script driving the CPU directly via msx.debug_set_cpu()/
 * msx.debug_step() without going through a real boot needs to do that
 * itself before RAM (via debug_poke/get_ram_view) is reachable as code.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_debug_get_slot(void) {
    return mp_obj_new_int(msx_state.slot_select);
}
static MP_DEFINE_CONST_FUN_OBJ_0(msx_py_debug_get_slot_obj, msx_py_debug_get_slot);

static mp_obj_t msx_py_debug_set_slot(mp_obj_t value_obj) {
    msx_state.slot_select = (uint8_t)mp_obj_get_int(value_obj);
    msx_rmap_update(&msx_state);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(msx_py_debug_set_slot_obj, msx_py_debug_set_slot);

/* -----------------------------------------------------------------------
 * Debug: msx.debug_run_line(line, do_video, do_audio, do_int)
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_debug_run_line(size_t n_args, const mp_obj_t *args) {
    uint32_t line     = (uint32_t)mp_obj_get_int(args[0]);
    bool do_video = mp_obj_is_true(args[1]);
    bool do_audio = mp_obj_is_true(args[2]);
    bool do_int   = mp_obj_is_true(args[3]);
    msx_debug_run_line(&msx_state, line, do_video, do_audio, do_int);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(msx_py_debug_run_line_obj, 4, 4,
                                            msx_py_debug_run_line);

/* -----------------------------------------------------------------------
 * Debug: msx.debug_psg() -> (quality, clk, rate, base_incr, realstep,
 *                             psgtime, psgstep, freq_limit, env_ptr,
 *                             env_pause, env_continue, env_face,
 *                             env_freq, env_count, freq0, count0)
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_debug_psg(void) {
    msx_debug_psg_t p;
    msx_debug_get_psg(&msx_state, &p);
    mp_obj_t items[16] = {
        mp_obj_new_int(p.quality),
        mp_obj_new_int(p.clk),
        mp_obj_new_int(p.rate),
        mp_obj_new_int(p.base_incr),
        mp_obj_new_int(p.realstep),
        mp_obj_new_int(p.psgtime),
        mp_obj_new_int(p.psgstep),
        mp_obj_new_int(p.freq_limit),
        mp_obj_new_int(p.env_ptr),
        mp_obj_new_int(p.env_pause),
        mp_obj_new_int(p.env_continue),
        mp_obj_new_int(p.env_face),
        mp_obj_new_int(p.env_freq),
        mp_obj_new_int(p.env_count),
        mp_obj_new_int(p.freq0),
        mp_obj_new_int(p.count0),
    };
    return mp_obj_new_tuple(16, items);
}
static MP_DEFINE_CONST_FUN_OBJ_0(msx_py_debug_psg_obj, msx_py_debug_psg);

/* -----------------------------------------------------------------------
 * Debug: msx.debug_psg_calc(n) -> last sample
 * Calls PSG_calc() exactly n times; used to bisect audio-path hangs.
 * ----------------------------------------------------------------------- */
static mp_obj_t msx_py_debug_psg_calc(mp_obj_t n_obj) {
    uint32_t n = (uint32_t)mp_obj_get_int(n_obj);
    int16_t last = msx_debug_psg_calc_n(&msx_state, n);
    return mp_obj_new_int(last);
}
static MP_DEFINE_CONST_FUN_OBJ_1(msx_py_debug_psg_calc_obj, msx_py_debug_psg_calc);

/* -----------------------------------------------------------------------
 * Module table
 * ----------------------------------------------------------------------- */
static const mp_rom_map_elem_t msx_module_globals_table[] = {
    { MP_ROM_QSTR(MP_QSTR___name__),               MP_ROM_QSTR(MP_QSTR_msx) },
    /* Lifecycle */
    { MP_ROM_QSTR(MP_QSTR_init),                   MP_ROM_PTR(&msx_py_init_obj) },
    { MP_ROM_QSTR(MP_QSTR_reset),                  MP_ROM_PTR(&msx_py_reset_obj) },
    { MP_ROM_QSTR(MP_QSTR_is_ready),               MP_ROM_PTR(&msx_py_is_ready_obj) },
    /* CALL/RST hooks */
    { MP_ROM_QSTR(MP_QSTR_set_call_hook),          MP_ROM_PTR(&msx_py_set_call_hook_obj) },
    { MP_ROM_QSTR(MP_QSTR_clear_call_hook),        MP_ROM_PTR(&msx_py_clear_call_hook_obj) },
    { MP_ROM_QSTR(MP_QSTR_set_call_hook_enabled),  MP_ROM_PTR(&msx_py_set_call_hook_enabled_obj) },
    /* ROM management */
    { MP_ROM_QSTR(MP_QSTR_load_bios),              MP_ROM_PTR(&msx_py_load_bios_obj) },
    { MP_ROM_QSTR(MP_QSTR_get_bios_view),          MP_ROM_PTR(&msx_py_get_bios_view_obj) },
    { MP_ROM_QSTR(MP_QSTR_mark_bios_loaded),       MP_ROM_PTR(&msx_py_mark_bios_loaded_obj) },
    { MP_ROM_QSTR(MP_QSTR_load_cart),              MP_ROM_PTR(&msx_py_load_cart_obj) },
    { MP_ROM_QSTR(MP_QSTR_cart_alloc),             MP_ROM_PTR(&msx_py_cart_alloc_obj) },
    { MP_ROM_QSTR(MP_QSTR_cart_finalize),          MP_ROM_PTR(&msx_py_cart_finalize_obj) },
    { MP_ROM_QSTR(MP_QSTR_load_cart_paged),        MP_ROM_PTR(&msx_py_load_cart_paged_obj) },
    { MP_ROM_QSTR(MP_QSTR_detect_mapper),          MP_ROM_PTR(&msx_py_detect_mapper_obj) },
    { MP_ROM_QSTR(MP_QSTR_cart_flash_capacity),    MP_ROM_PTR(&msx_py_cart_flash_capacity_obj) },
    { MP_ROM_QSTR(MP_QSTR_load_cart_flash),        MP_ROM_PTR(&msx_py_load_cart_flash_obj) },
    { MP_ROM_QSTR(MP_QSTR_cart_flash_begin),       MP_ROM_PTR(&msx_py_cart_flash_begin_obj) },
    { MP_ROM_QSTR(MP_QSTR_cart_flash_write),       MP_ROM_PTR(&msx_py_cart_flash_write_obj) },
    { MP_ROM_QSTR(MP_QSTR_cart_flash_commit),      MP_ROM_PTR(&msx_py_cart_flash_commit_obj) },
    { MP_ROM_QSTR(MP_QSTR_eject_cart),             MP_ROM_PTR(&msx_py_eject_cart_obj) },
    { MP_ROM_QSTR(MP_QSTR_is_cart_paged),          MP_ROM_PTR(&msx_py_is_cart_paged_obj) },
    /* Emulation */
    { MP_ROM_QSTR(MP_QSTR_run_frame),              MP_ROM_PTR(&msx_py_run_frame_obj) },
    { MP_ROM_QSTR(MP_QSTR_set_joystick),           MP_ROM_PTR(&msx_py_set_joystick_obj) },
    /* Display — zero-copy views for the Cardputer display module's blit
     * (256x192 palette-indexed -> 240x135 RGB565 downscale). See the
     * porting plan's Phase 3 display-blit step; no C-side display/HDMI
     * hardware code remains here (removed — RP2040/ILI9341/ST7796/HDMI-
     * bridge specific, see ../../../MSX_emu_pico2 for that version). */
    { MP_ROM_QSTR(MP_QSTR_get_framebuf_view),      MP_ROM_PTR(&msx_py_get_framebuf_view_obj) },
    { MP_ROM_QSTR(MP_QSTR_get_palette565_view),    MP_ROM_PTR(&msx_py_get_palette565_view_obj) },
    /* Keyboard */
    { MP_ROM_QSTR(MP_QSTR_set_key_matrix),         MP_ROM_PTR(&msx_py_set_key_matrix_obj) },
    { MP_ROM_QSTR(MP_QSTR_clear_keys),             MP_ROM_PTR(&msx_py_clear_keys_obj) },
    /* Audio — ring buffer producer side; Cardputer I2S consumer not yet
     * implemented (Phase 3) — see get_audio_ring_level()/get_audio_buf(). */
    { MP_ROM_QSTR(MP_QSTR_set_audio_volume),       MP_ROM_PTR(&msx_py_set_audio_volume_obj) },
    { MP_ROM_QSTR(MP_QSTR_set_audio_filter),       MP_ROM_PTR(&msx_py_set_audio_filter_obj) },
    { MP_ROM_QSTR(MP_QSTR_get_audio_volume),       MP_ROM_PTR(&msx_py_get_audio_volume_obj) },
    { MP_ROM_QSTR(MP_QSTR_get_audio_filter),       MP_ROM_PTR(&msx_py_get_audio_filter_obj) },
    { MP_ROM_QSTR(MP_QSTR_get_audio_ring_level),   MP_ROM_PTR(&msx_py_get_audio_ring_level_obj) },
    { MP_ROM_QSTR(MP_QSTR_drain_audio_ring),       MP_ROM_PTR(&msx_py_drain_audio_ring_obj) },
    { MP_ROM_QSTR(MP_QSTR_get_cart_fetch_stats),   MP_ROM_PTR(&msx_py_get_cart_fetch_stats_obj) },
    /* State save / load */
    { MP_ROM_QSTR(MP_QSTR_get_ram_view),           MP_ROM_PTR(&msx_py_get_ram_view_obj) },
    { MP_ROM_QSTR(MP_QSTR_get_vram_view),          MP_ROM_PTR(&msx_py_get_vram_view_obj) },
    { MP_ROM_QSTR(MP_QSTR_get_state_header),       MP_ROM_PTR(&msx_py_get_state_header_obj) },
    { MP_ROM_QSTR(MP_QSTR_set_state_header),       MP_ROM_PTR(&msx_py_set_state_header_obj) },
    /* Debug */
    { MP_ROM_QSTR(MP_QSTR_get_audio_buf),          MP_ROM_PTR(&msx_py_get_audio_buf_obj) },
    { MP_ROM_QSTR(MP_QSTR_get_vdp_reg),            MP_ROM_PTR(&msx_py_get_vdp_reg_obj) },
    { MP_ROM_QSTR(MP_QSTR_debug_step),             MP_ROM_PTR(&msx_py_debug_step_obj) },
    { MP_ROM_QSTR(MP_QSTR_debug_cpu),              MP_ROM_PTR(&msx_py_debug_cpu_obj) },
    { MP_ROM_QSTR(MP_QSTR_debug_set_cpu),          MP_ROM_PTR(&msx_py_debug_set_cpu_obj) },
    { MP_ROM_QSTR(MP_QSTR_debug_peek),             MP_ROM_PTR(&msx_py_debug_peek_obj) },
    { MP_ROM_QSTR(MP_QSTR_debug_poke),             MP_ROM_PTR(&msx_py_debug_poke_obj) },
    { MP_ROM_QSTR(MP_QSTR_debug_get_slot),         MP_ROM_PTR(&msx_py_debug_get_slot_obj) },
    { MP_ROM_QSTR(MP_QSTR_debug_set_slot),         MP_ROM_PTR(&msx_py_debug_set_slot_obj) },
    { MP_ROM_QSTR(MP_QSTR_debug_run_line),         MP_ROM_PTR(&msx_py_debug_run_line_obj) },
    { MP_ROM_QSTR(MP_QSTR_debug_psg),              MP_ROM_PTR(&msx_py_debug_psg_obj) },
    { MP_ROM_QSTR(MP_QSTR_debug_psg_calc),         MP_ROM_PTR(&msx_py_debug_psg_calc_obj) },
    /* Constants */
    { MP_ROM_QSTR(MP_QSTR_MAPPER_PLAIN),           MP_ROM_INT(MSX_MAPPER_PLAIN) },
    { MP_ROM_QSTR(MP_QSTR_MAPPER_ASCII8),          MP_ROM_INT(MSX_MAPPER_ASCII8) },
    { MP_ROM_QSTR(MP_QSTR_MAPPER_ASCII16),         MP_ROM_INT(MSX_MAPPER_ASCII16) },
    { MP_ROM_QSTR(MP_QSTR_MAPPER_KONAMI),          MP_ROM_INT(MSX_MAPPER_KONAMI) },
    { MP_ROM_QSTR(MP_QSTR_SCREEN_W),               MP_ROM_INT(MSX_SCREEN_W) },
    { MP_ROM_QSTR(MP_QSTR_SCREEN_H),               MP_ROM_INT(MSX_SCREEN_H) },
    { MP_ROM_QSTR(MP_QSTR_KEY_ROWS),               MP_ROM_INT(MSX_KEY_ROWS) },
    { MP_ROM_QSTR(MP_QSTR_AUDIO_RATE),             MP_ROM_INT(MSX_AUDIO_RATE) },
    { MP_ROM_QSTR(MP_QSTR_RAM_SIZE),               MP_ROM_INT(MSX_RAM_SIZE) },
    { MP_ROM_QSTR(MP_QSTR_VRAM_SIZE),              MP_ROM_INT(MSX_VRAM_SIZE) },
};
static MP_DEFINE_CONST_DICT(msx_module_globals, msx_module_globals_table);

const mp_obj_module_t msx_user_cmodule = {
    .base    = { &mp_type_module },
    .globals = (mp_obj_dict_t *)&msx_module_globals,
};

MP_REGISTER_MODULE(MP_QSTR_msx, msx_user_cmodule);
