/*
 * MSX1 Emulator Core - Header
 * For M5Stack Cardputer (ESP32-S3) + MicroPython
 * (ported from the Raspberry Pi Pico 2 / RP2350 build — see
 * ../../../MSX_emu_pico2 and this project's porting plan)
 *
 * CPU:  Z80 (superzazu/z80, MIT)
 * VDP:  TMS9918A (visrealm/vrEmuTms9918, MIT)
 * PSG:  AY-3-8910 (digital-sound-antiques/emu2149, MIT)
 * PPI:  i8255 (simplified)
 */
#ifndef MSX_CORE_H
#define MSX_CORE_H

#include <stdint.h>
#include <stdbool.h>
#include <string.h>

#include "z80/z80.h"
#include "tms9918/vrEmuTms9918.h"
#include "emu2149/emu2149.h"

/* -----------------------------------------------------------------------
 * Timing constants (NTSC)
 * ----------------------------------------------------------------------- */
#define MSX_CLOCK_HZ        3579545u
#define MSX_FPS             60u
#define MSX_LINES_TOTAL     262u
#define MSX_LINES_ACTIVE    192u
/* T-states per frame: 3579545 / 60 = 59659 */
#define MSX_TCYCLES_FRAME   (MSX_CLOCK_HZ / MSX_FPS)
/* T-states per scanline: 59659 / 262 = 227 (rounded down) */
#define MSX_TCYCLES_LINE    (MSX_TCYCLES_FRAME / MSX_LINES_TOTAL)

/* -----------------------------------------------------------------------
 * Display
 *
 * Cardputer port note: the Pico 2 build's SPI/DMA display code (ILI9341/
 * ST7796 init, 1.5x scaled render path, HDMI bridge output) lived here and
 * in msx_core.c but has been removed entirely — Cardputer's own display
 * (240x135 ST7789, full-screen downscale from this 256x192 source) is
 * driven from a separate Cardputer-specific C module that reads the
 * framebuffer below via msx_get_framebuf_ptr(), not from this file. See
 * the porting plan's Phase 3.
 * ----------------------------------------------------------------------- */
#define MSX_SCREEN_W        256
#define MSX_SCREEN_H        192

/* Palette-indexed framebuffer, 4 bits/pixel (2 pixels/byte, high nibble =
 * even pixel, low nibble = odd pixel) — replaces the Pico 2 build's
 * uint16_t RGB565 double-buffer (framebuf[2][256*192] = ~192KB), which
 * doesn't fit the Cardputer's PSRAM-less ESP32-S3 (see the porting plan's
 * "メモリ予算" section — validated against real MicroPython heap via
 * src/msx/modmsxmemtest.c in Phase 2). Single-buffered: msx_run_frame()
 * writes it directly and the Cardputer display module reads it after each
 * frame completes (no async DMA overlap like the Pico 2 build had —
 * simpler, and no longer needed once display isn't the per-frame
 * bottleneck it was on RP2040's shared SPI1 bus).
 * RGB565 conversion (via msx->palette565[], still present below) happens
 * only at display-blit time, in the Cardputer display module. */
#define MSX_FRAMEBUF_SIZE   (MSX_SCREEN_W * MSX_SCREEN_H / 2u)  /* 24576 = 24KB */

/* -----------------------------------------------------------------------
 * Memory layout
 * ----------------------------------------------------------------------- */
#define MSX_BIOS_SIZE       0x8000u   /* 32KB BIOS/BASIC in slot 0 */
#define MSX_RAM_SIZE        0x10000u  /* 64KB RAM in slot 3 */
#define MSX_CART_MAX_SIZE   0x80000u  /* 512KB max cart ROM */
#define MSX_VRAM_SIZE       0x4000u   /* 16KB TMS9918A VRAM (vrEmuTms9918's own buffer) */

/* -----------------------------------------------------------------------
 * Cart ROM mapper types
 * ----------------------------------------------------------------------- */
#define MSX_MAPPER_PLAIN    0   /* linear, no banking (≤48KB) */
#define MSX_MAPPER_ASCII8   1   /* 8KB pages, selectors at 0x6000/0x6800/0x7000/0x7800 */
#define MSX_MAPPER_ASCII16  2   /* 16KB pages, selectors at 0x6000/0x7000 */
#define MSX_MAPPER_KONAMI   3   /* 8KB pages, selectors written to 0x6000/0x8000/0xA000 */

/* -----------------------------------------------------------------------
 * Mega ROM (SD-backed, lazily-paged) cart support
 *
 * msx_load_cart() copies the whole ROM into a heap buffer — fine for
 * small carts, but Mega ROMs (128KB-1MB, ASCII-8/ASCII-16/KONAMI) don't
 * fit in this board's RAM budget. msx_load_cart_paged() instead keeps
 * only a handful of 8KB pages resident and fetches a fresh page on
 * demand — via a caller-registered callback — whenever a mapper write
 * bank-switches a window to a page not already cached. In practice the
 * callback reads from an open file on SD or internal flash.
 *
 * There are 4 logical *windows* (fixed 8KB CPU address ranges,
 * 0x4000-0x5FFF/0x6000-0x7FFF/0x8000-0x9FFF/0xA000-0xBFFF), but only
 * MSX_CART_CACHE_BUFS physical buffers to back them — see
 * msx_load_cart_paged()'s comment for why this board (ESP32-S3, no
 * PSRAM) can't reliably fit 4 (real-hardware measurement: this board's
 * usable contiguous C-heap tops out around 31-32KB no matter what else
 * is freed elsewhere, and 4x8KB=32KB doesn't leave enough margin — 3
 * fits comfortably). Buffers are shared across windows LRU-style (see
 * cart_page_refill()/cart_page_ptr()): a window keeps its buffer as
 * long as nothing else needs it, and only pays an eviction + re-fetch
 * when a 4th distinct window is accessed while all 3 buffers are busy. */
#define MSX_CART_PAGE_SIZE   0x2000u  /* 8KB cache granularity (windows) */
#define MSX_CART_CACHE_BUFS  3        /* physical page buffers per slot (< 4 windows, LRU-shared) */

/* byte_offset/dest are always MSX_CART_PAGE_SIZE-aligned/sized. Return
 * true on success (dest fully filled); false leaves dest untouched
 * (stale cache content persists — a visible/audible glitch, not a
 * crash) and the fetch will be retried next time this bank is selected. */
typedef bool (*msx_cart_fetch_fn)(void *userdata, uint8_t slot,
                                    uint32_t byte_offset, uint8_t *dest);

/* -----------------------------------------------------------------------
 * Keyboard
 * ----------------------------------------------------------------------- */
#define MSX_KEY_ROWS        11

/* Row indices (matches standard MSX keyboard matrix) */
#define MSX_KEY_ROW_DIGIT   0   /* 0-7: digit row */
#define MSX_KEY_ROW_MISC    1   /* ; ] [ \ = - 9 8 */
#define MSX_KEY_ROW_ALPHA1  2   /* B A ~ ` / . , M */
#define MSX_KEY_ROW_ALPHA2  3   /* J I H G F E D C */
#define MSX_KEY_ROW_ALPHA3  4   /* R Q P O N M L K */
#define MSX_KEY_ROW_ALPHA4  5   /* Z Y X W V U T S */
#define MSX_KEY_ROW_CTRL    6   /* F3 F2 F1 CODE CAPS GRAPH CTRL SHIFT */
#define MSX_KEY_ROW_FUNC    7   /* RET SEL BS STOP TAB ESC F5 F4 */
#define MSX_KEY_ROW_ARROW   8   /* RIGHT DOWN UP LEFT DEL INS HOME SPACE */
#define MSX_KEY_ROW_NUM1    9   /* NUM4 NUM3 NUM2 NUM1 NUM0 / + * */
#define MSX_KEY_ROW_NUM2    10  /* . , - 9 8 7 6 5 (numpad) */

/* -----------------------------------------------------------------------
 * Audio
 * ----------------------------------------------------------------------- */
#define MSX_AUDIO_RATE      22050u
/* samples per frame = 22050 / 60 = 367; buffer with margin */
#define MSX_AUDIO_BUF_SIZE  512u

/* -----------------------------------------------------------------------
 * MSX system state
 * ----------------------------------------------------------------------- */
typedef struct {
    /* Z80 CPU */
    z80  cpu;

    /* VDP: TMS9918A */
    VrEmuTms9918 *vdp;

    /* PSG: AY-3-8910 */
    PSG *psg;

    /* Memory */
    uint8_t  bios[MSX_BIOS_SIZE];        /* slot 0 (32KB) */
    uint8_t  ram[MSX_RAM_SIZE];          /* slot 3 (64KB) */
    uint8_t *cart[2];                    /* slot 1, slot 2 (heap-allocated, full-ROM mode) */
    uint32_t cart_size[2];
    uint8_t  cart_type[2];               /* MSX_MAPPER_* */
    uint8_t  cart_bank[2][4];            /* active 8KB-page per window (ASCII8/Konami) */

    /* Mega ROM (SD-backed, lazily-paged) mode — see MSX_CART_PAGE_SIZE
     * above. cart_size[]/cart_type[]/cart_bank[] above are shared with
     * the full-ROM path; these are additional. */
    bool      cart_paged[2];             /* true = paged mode (cart[]/malloc unused) */
    /* true = cart[] points into memory-mapped flash (msx_load_cart_mapped()),
     * not a malloc()'d copy: eject must not free() it. */
    bool      cart_in_flash[2];
    /* LRU page-buffer pool — see MSX_CART_CACHE_BUFS's comment above. */
    uint8_t  *cart_cache[2][MSX_CART_CACHE_BUFS];      /* physical buffers (one malloc() each) */
    int32_t   cart_cache_buf_page[2][MSX_CART_CACHE_BUFS]; /* ROM page resident in each buffer, -1=empty */
    int8_t    cart_cache_win_buf[2][4];  /* physical buffer index (0..BUFS-1) currently
                                             backing each of the 4 logical windows, -1=evicted */
    uint32_t  cart_cache_lru[2][MSX_CART_CACHE_BUFS]; /* last-used tick per buffer, for eviction */
    uint32_t  cart_cache_tick[2];        /* monotonic per-slot counter driving the above */
    msx_cart_fetch_fn cart_fetch_cb;     /* set once via msx_set_cart_fetch_cb() */
    void     *cart_fetch_userdata;

    /* I/O chip state */
    uint8_t  slot_select;                /* PPI port A: slot select per 16KB page */
    uint8_t  key_matrix[MSX_KEY_ROWS];  /* keyboard rows, active-low */
    uint8_t  key_row;                    /* currently selected matrix row (PPI port C[3:0]) */
    uint8_t  ppi_c;                      /* PPI port C mirror */
    uint8_t  psg_reg;                    /* PSG selected register index */

    /* Palette-indexed framebuffer — see MSX_FRAMEBUF_SIZE comment above. */
    uint8_t  framebuf_idx[MSX_FRAMEBUF_SIZE];

    /* Pre-computed TMS9918 palette → RGB565 (big-endian) */
    uint16_t palette565[16];

    /* Per-scanline pixel row buffer (reused each scanline) */
    uint8_t  scanline_buf[MSX_SCREEN_W];

    /* Timing */
    uint32_t frame_tcycles;              /* T-states elapsed in current frame */
    uint8_t  current_line;              /* scanline counter (0–261) */

    /* Audio sample ring buffer (int16_t, one channel) */
    int16_t  audio_buf[MSX_AUDIO_BUF_SIZE];
    uint32_t audio_write_pos;           /* producer index */
    uint32_t audio_samples_per_frame;   /* pre-computed: MSX_AUDIO_RATE / MSX_FPS */
    uint32_t audio_acc;                 /* sample-rate accumulator, see audio_generate_scanline() */
    int32_t  psg_dc;                    /* PSG DC-blocker state, Q8 */

    /* Joystick (PSG I/O Port A/B, register 14/15): joy_state[0]=JOY1,
     * [1]=JOY2, active-low bitmask (bit0 Up,1 Down,2 Left,3 Right,
     * 4 TriggerA,5 TriggerB, bits 6-7 unused=1). joy_select tracks the
     * port last selected via a register-15 write (bit 6). */
    uint8_t  joy_state[2];
    uint8_t  joy_select;

    /* Flags */
    bool     bios_loaded;
    bool     initialized;
} msx_state_t;

/* -----------------------------------------------------------------------
 * Save-state layout (binary blob, ~64 KB)
 *
 * Captures: Z80 registers, RAM, mapper bank registers, I/O state, VDP regs.
 * VRAM is NOT saved (programs redraw every frame; this keeps the blob small).
 * ----------------------------------------------------------------------- */
#define MSX_SAVE_MAGIC   "MSX1SAV1"   /* 8 bytes, last byte = version */
#define MSX_SAVE_HDR_SZ  64u          /* fixed header, padded to 64 bytes */

typedef struct __attribute__((packed)) {
    char     magic[8];          /* "MSX1SAV1"                           */
    /* Z80 main registers */
    uint16_t pc, sp, ix, iy;
    uint8_t  a,  f;             /* f = packed flags (S Z Y H X P N C)  */
    uint8_t  b,  c, d, e, h, l;
    /* Z80 alternate registers */
    uint8_t  a_, f_, b_, c_, d_, e_, h_, l_;
    /* Z80 special */
    uint8_t  i,  r;
    uint8_t  iff1, iff2;
    uint8_t  int_mode;
    uint8_t  halted;
    /* I/O */
    uint8_t  slot_select;
    uint8_t  psg_reg;
    uint8_t  key_row;
    uint8_t  ppi_c;
    /* VDP registers (R0–R7) */
    uint8_t  vdp_regs[8];
    /* Mapper bank registers: [slot 0..1][page 0..3] */
    uint8_t  cart_bank[2][4];
    /* Reserved / padding to 80 bytes */
    uint8_t  _pad[6];
    /* RAM image (64 KB) */
    uint8_t  ram[MSX_RAM_SIZE];
} msx_save_t;

/* -----------------------------------------------------------------------
 * Public API
 * ----------------------------------------------------------------------- */

/* Initialize MSX state (does not start emulation). */
void msx_init(msx_state_t *msx);

/* Load 32KB MSX BIOS/BASIC ROM into slot 0. */
bool msx_load_bios(msx_state_t *msx, const uint8_t *data, uint32_t size);

/* Direct pointer to the 32KB BIOS buffer (msx->bios) plus a matching
 * "mark loaded" call, for zero-copy loading (e.g. reading straight from
 * SD into this buffer instead of a separate ~32KB scratch buffer) — see
 * msx_mark_bios_loaded()'s comment in msx_core.c. Always valid once
 * msx_init() has run. */
uint8_t *msx_get_bios_ptr(msx_state_t *msx);
bool msx_mark_bios_loaded(msx_state_t *msx, uint32_t size);

/* Load cartridge ROM into slot (0=slot1, 1=slot2).
 * data must remain valid for the lifetime of the emulator.
 * mapper: MSX_MAPPER_* (use MSX_MAPPER_PLAIN for auto-detect). */
bool msx_load_cart(msx_state_t *msx, uint8_t slot, const uint8_t *data,
                   uint32_t size, uint8_t mapper);

/* Two-phase, zero-copy alternative to msx_load_cart() — see
 * msx_cart_finalize()'s comment in msx_core.c. msx_cart_alloc() mallocs
 * msx->cart[slot] and returns it (NULL on failure) so the caller can
 * write the ROM directly into that memory; msx_cart_finalize() then does
 * the mapper-detect/bank-init work msx_load_cart() normally does right
 * after its memcpy. */
uint8_t *msx_cart_alloc(msx_state_t *msx, uint8_t slot, uint32_t size);
bool msx_cart_finalize(msx_state_t *msx, uint8_t slot, uint8_t mapper);

/* Register the callback used to fetch an 8KB page from backing storage
 * for paged/Mega-ROM carts (see msx_load_cart_paged()). One callback
 * serves both cart slots; it receives the slot number on each call.
 * Call once at startup (idempotent — safe to call again after msx_init()
 * re-zeroes the state, since that wipes this pointer too). */
void msx_set_cart_fetch_cb(msx_state_t *msx, msx_cart_fetch_fn cb, void *userdata);

/* Cumulative counts since boot, for measuring megarom bank-switch/cache-miss
 * frequency on real hardware: bankswitch_count is every bank-select
 * register write for a paged cart (hit or miss); fetch_count is the
 * subset that missed the cache and paid a synchronous backing-storage
 * read. Either output pointer may be NULL to skip it. */
void msx_get_cart_fetch_stats(msx_state_t *msx, uint32_t *bankswitch_count,
                               uint32_t *fetch_count);

/* Load a cartridge in "paged" mode: the ROM stays in backing storage and
 * only the 4 currently bank-switched-in 8KB windows are kept resident
 * (32KB total, regardless of the ROM's real size) — see the Mega ROM
 * comment block above. Requires msx_set_cart_fetch_cb() to have been
 * called first. mapper must be an explicit MSX_MAPPER_* (ASCII-8/
 * ASCII-16/KONAMI — MSX_MAPPER_PLAIN is rejected, paging only makes
 * sense for bank-switched carts). Use msx_detect_mapper() beforehand to
 * choose it from a prefix of the ROM without loading the whole thing. */
bool msx_load_cart_paged(msx_state_t *msx, uint8_t slot, uint32_t total_size,
                          uint8_t mapper);

/* Run the same mapper-detection heuristic msx_load_cart() uses
 * internally against a caller-supplied buffer (e.g. just the first 64KB
 * of a large ROM) — lets the caller pick a mapper for
 * msx_load_cart_paged() without needing the whole ROM in RAM. */
uint8_t msx_detect_mapper(const uint8_t *data, uint32_t size);

/* Eject cartridge. */
void msx_eject_cart(msx_state_t *msx, uint8_t slot);

/* Hard reset (re-runs BIOS boot sequence). */
void msx_reset(msx_state_t *msx);

/* Set joystick port state. port: 0=JOY1, 1=JOY2. state: active-low
 * bitmask — bit0 Up, bit1 Down, bit2 Left, bit3 Right, bit4 TriggerA,
 * bit5 TriggerB (0=pressed, 1=released); bits 6-7 ignored (forced to 1).
 * Call once per frame (or on change) from the Python GPIO poll. */
void msx_set_joystick(msx_state_t *msx, uint8_t port, uint8_t state);

/* Execute one full video frame (~59659 T-states).
 * Renders 192 VDP scanlines into framebuf_idx and generates audio samples.
 * Returns the number of audio samples written to audio_buf this frame. */
uint32_t msx_run_frame(msx_state_t *msx);

/* Direct pointer to the palette-indexed framebuffer (msx->framebuf_idx,
 * MSX_FRAMEBUF_SIZE bytes — see its comment above) and the 16-entry
 * TMS9918 palette pre-converted to RGB565 (msx->palette565), for the
 * Cardputer display module's zero-copy blit. Always valid once msx_init()
 * has run. */
uint8_t       *msx_get_framebuf_ptr(msx_state_t *msx);
const uint16_t *msx_get_palette565_ptr(msx_state_t *msx);

/* Set a keyboard matrix row value (active-low: 0 = key pressed).
 * row: 0–10, col_mask: bit per column (bit 0 = col 0). */
void msx_set_key_matrix(msx_state_t *msx, uint8_t row, uint8_t col_mask);

/* Clear all keys (release everything). */
void msx_clear_keys(msx_state_t *msx);

/* Free heap resources (cart ROM buffers, VDP, PSG). */
void msx_destroy(msx_state_t *msx);

/* Direct pointer to the VDP's 16KB VRAM buffer (MSX_VRAM_SIZE), for
 * zero-copy save-state read/write. NULL if the VDP isn't initialized. */
uint8_t *msx_get_vram_ptr(msx_state_t *msx);

/* Save/restore emulator state.
 * buf must be at least sizeof(msx_save_t) bytes.
 * msx_save_state_size() returns that exact size. */
size_t msx_save_state_size(void);
bool   msx_save_state(const msx_state_t *msx, void *buf, size_t buf_size);
bool   msx_load_state(msx_state_t *msx, const void *buf, size_t buf_size);

/* Header-only (everything but the 64KB ram[]) variants — MSX_SAVE_HDR_SZ
 * (64) bytes, small enough to never risk a GC/heap allocation failure.
 * Pair with a direct, zero-copy view of msx->ram for the RAM portion
 * (see modmsx.c's msx.get_ram_view()) instead of a second ~64KB buffer. */
size_t msx_save_state_header_size(void);
bool   msx_save_state_header(const msx_state_t *msx, void *buf, size_t buf_size);
bool   msx_load_state_header(msx_state_t *msx, const void *buf, size_t buf_size);

/* -----------------------------------------------------------------------
 * Internal helpers (used by modmsx.c)
 * ----------------------------------------------------------------------- */
uint8_t msx_mem_read(void *userdata, uint16_t addr);

/* Rebuild the Z80 direct-read map (z80.h rmap[]) from the current slot
 * select / cart state — call after changing slot_select or cart state
 * from outside msx_core.c (e.g. modmsx.c's debug_set_slot). */
void msx_rmap_update(msx_state_t *msx);

/* Called from msx_run_frame() right after the last visible line (191) is
 * in framebuf_idx — i.e. the moment the picture is complete, before the
 * vblank lines run. NULL (default) = nothing. The Cardputer's msxdisp
 * sets it to hand the frame to its render task on the other CPU core;
 * rendering top-down from here stays ahead of the next frame overwriting
 * the buffer from row 0 (see msx_display.c). 2026-12-24. */
extern void (*msx_frame_hook)(const uint8_t *framebuf_idx, const uint16_t *palette565);

/* Load a cart whose whole image is already readable in memory and stays
 * so until eject — the Cardputer's msxcart flash partition, mapped with
 * esp_partition_mmap() (modmsx.c / cart_flash.c). Runs through the same
 * bank logic as an in-RAM cart (cart_paged stays false), so a bank switch
 * is a pointer change with no fetch. mapper must be explicit (no
 * detection here). The pointer is never free()'d. */
bool msx_load_cart_mapped(msx_state_t *msx, uint8_t slot, const uint8_t *rom,
                          uint32_t size, uint8_t mapper);
void    msx_mem_write(void *userdata, uint16_t addr, uint8_t data);
uint8_t msx_port_read(z80 *cpu, uint8_t port);
void    msx_port_write(z80 *cpu, uint8_t port, uint8_t data);

/* -----------------------------------------------------------------------
 * Debug helpers (bisecting hangs / desyncs between host and target builds)
 * ----------------------------------------------------------------------- */
/* Execute exactly n raw Z80 instructions (no VDP/audio/timing). Returns the
 * PC after the last instruction executed. */
uint16_t msx_debug_step(msx_state_t *msx, uint32_t n);

/* Snapshot of CPU state for debug printing from Python. */
typedef struct {
    uint16_t pc, sp;
    uint8_t  a, f;
    uint16_t bc, de, hl, ix, iy;
    uint32_t cyc;
    uint8_t  halted;
    uint8_t  iff1;
    uint8_t  int_mode;
} msx_debug_cpu_t;
void msx_debug_get_cpu(const msx_state_t *msx, msx_debug_cpu_t *out);

/* Writes pc/sp/a/f/bc/de/hl/ix/iy back into the live CPU — lets a
 * msx.set_call_hook() callback (which runs with no arguments and no
 * access to the interrupted instruction's registers otherwise) leave the
 * machine in whatever state the replaced subroutine should have left it
 * in, e.g. a return value in HL or a status flag in F. cyc/halted/iff1/
 * int_mode are deliberately not settable here — see set_call_hook's
 * interrupt-vector caveat in doc/extension_api.md for why fiddling with
 * interrupt state this way doesn't do what you'd want anyway. */
void msx_debug_set_cpu(msx_state_t *msx, uint16_t pc, uint16_t sp,
                        uint8_t a, uint8_t f, uint16_t bc, uint16_t de,
                        uint16_t hl, uint16_t ix, uint16_t iy);

/* Read one byte of Z80 address space (through the current slot mapping). */
uint8_t msx_debug_peek(msx_state_t *msx, uint16_t addr);

/* Run exactly one scanline's worth of T-states (like msx_run_frame's inner
 * loop for one line), with video/audio/interrupt sub-steps individually
 * toggleable, to bisect hangs between subsystems.
 * line: 0-261 (matches MSX_LINES_TOTAL); used for video active-line test
 * and interrupt-line check, but does NOT persist any frame state. */
void msx_debug_run_line(msx_state_t *msx, uint32_t line,
                         bool do_video, bool do_audio, bool do_int);

/* PSG internal state snapshot, for bisecting audio-path hangs. */
typedef struct {
    uint8_t  quality;
    uint32_t clk, rate, base_incr;
    uint32_t realstep, psgtime, psgstep, freq_limit;
    uint8_t  env_ptr, env_pause, env_continue, env_face;
    uint16_t env_freq;
    uint32_t env_count;
    uint16_t freq0, count0;
} msx_debug_psg_t;
void msx_debug_get_psg(const msx_state_t *msx, msx_debug_psg_t *out);

/* Call PSG_calc() exactly n times in a row; returns the last sample.
 * Used to bisect exactly which call hangs. */
int16_t msx_debug_psg_calc_n(msx_state_t *msx, uint32_t n);

#endif /* MSX_CORE_H */
