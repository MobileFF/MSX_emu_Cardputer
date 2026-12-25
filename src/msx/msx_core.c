/*
 * MSX1 Emulator Core - Implementation
 *
 * Hardware emulated:
 *   CPU : Z80 @ 3.579545 MHz
 *   VDP : TMS9918A  (vrEmuTms9918, MIT)
 *   PSG : AY-3-8910 (emu2149, MIT)
 *   PPI : i8255 (slot select, keyboard matrix)
 *   ROM : slot 0 (BIOS), slot 1/2 (cartridge, optional mapper)
 *   RAM : slot 3, 64KB
 */

#include "msx_core.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

/* -----------------------------------------------------------------------
 * TMS9918 color palette → RGB565 (big-endian for ILI9341)
 * RGB888 source values from the TMS9918 datasheet / de-facto standard.
 * ----------------------------------------------------------------------- */
static const uint32_t tms_palette_rgb888[16] = {
    0x000000, /* 0: transparent (rendered as background) */
    0x000000, /* 1: black */
    0x21C842, /* 2: medium green */
    0x5EDC78, /* 3: light green */
    0x5455ED, /* 4: dark blue */
    0x7D76FC, /* 5: light blue */
    0xD4524D, /* 6: dark red */
    0x42EBF5, /* 7: cyan */
    0xFC5554, /* 8: medium red */
    0xFF7978, /* 9: light red */
    0xD4C154, /* 10: dark yellow */
    0xE6CE80, /* 11: light yellow */
    0x21B03B, /* 12: dark green */
    0xC95BBB, /* 13: magenta */
    0xCCCCCC, /* 14: gray */
    0xFFFFFF, /* 15: white */
};

/* Convert RGB888 → RGB565 big-endian (byte-swapped) as ILI9341 expects. */
static inline uint16_t rgb888_to_565be(uint32_t rgb888) {
    uint8_t r = (rgb888 >> 16) & 0xFF;
    uint8_t g = (rgb888 >>  8) & 0xFF;
    uint8_t b =  rgb888        & 0xFF;
    uint16_t v = ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3);
    /* byte-swap for SPI big-endian transfer */
    return (uint16_t)((v >> 8) | (v << 8));
}

/* -----------------------------------------------------------------------
 * Cart mapper helpers
 * ----------------------------------------------------------------------- */

/* Scan for known bank-select write patterns (LD (nn),A into the various
 * mapper register address ranges). No size-based shortcut here — callers
 * decide whether/when scanning is worthwhile (see detect_mapper() vs
 * msx_detect_mapper() below). */
static uint8_t scan_mapper_patterns(const uint8_t *data, uint32_t size) {
    uint32_t ascii8_hits = 0, ascii16_hits = 0, konami_hits = 0;
    for (uint32_t i = 0; i + 3 < size; i++) {
        /* LD (nn),A  opcode = 0x32 followed by 16-bit address */
        if (data[i] == 0x32) {
            uint16_t addr = (uint16_t)(data[i+1] | (data[i+2] << 8));
            if (addr >= 0x6000 && addr <= 0x7FFF) {
                if      (addr >= 0x7800) ascii8_hits++;
                else if (addr >= 0x7000) { ascii8_hits++; ascii16_hits++; }
                else if (addr >= 0x6800) ascii8_hits++;
                else                     { ascii8_hits++; ascii16_hits++; }
            }
            if (addr == 0x6000 || addr == 0x8000 || addr == 0xA000) {
                konami_hits++;
            }
        }
    }

    if (konami_hits >= ascii8_hits && konami_hits > 0) return MSX_MAPPER_KONAMI;
    if (ascii16_hits > ascii8_hits / 2)                return MSX_MAPPER_ASCII16;
    if (ascii8_hits > 0)                               return MSX_MAPPER_ASCII8;
    return MSX_MAPPER_PLAIN;
}

/* Detect mapper type from a FULL ROM's size and content (used internally
 * by msx_load_cart()). Heuristic: scan for known bank-select write
 * patterns. ROMs ≤32KB can't be bank-switched at all (they fit in two
 * fixed 16KB pages), so skip scanning and return PLAIN outright. */
static uint8_t detect_mapper(const uint8_t *data, uint32_t size) {
    if (size <= 0x8000) {
        return MSX_MAPPER_PLAIN;  /* fits in two 16KB pages */
    }
    return scan_mapper_patterns(data, size);
}

/* Public: run the same heuristic against a caller-supplied buffer (e.g.
 * just a short prefix of a large ROM read for this purpose) — used by
 * msx_load_cart_paged() callers that don't have the whole ROM in RAM.
 * Deliberately has NO size-based PLAIN shortcut (unlike detect_mapper()
 * above): the caller already knows the ROM as a whole is large enough to
 * need paging, so a small prefix here is just an I/O-size tradeoff, not
 * evidence the ROM itself is unbanked. */
uint8_t msx_detect_mapper(const uint8_t *data, uint32_t size) {
    return scan_mapper_patterns(data, size);
}

/* Instrumentation for measuring megarom bank-switch/cache-miss frequency
 * on real hardware (see msx_get_cart_fetch_stats()) — bankswitch_count
 * counts every cart_page_refill() call (i.e. every bank-select register
 * write for a paged cart, hit or miss); fetch_count counts only the
 * subset that actually missed the cache and paid the synchronous
 * flash-file read in cart_fetch_from_pyfile() (modmsx.c). The gap between
 * the two is the cache hit rate; fetch_count directly correlates with the
 * per-frame stalls responsible for megarom's lower FPS vs. plain ROMs. */
static volatile uint32_t cart_bankswitch_count = 0;
static volatile uint32_t cart_fetch_count = 0;

/* Ensure logical window `win` shows ROM page `rom_page` (in
 * MSX_CART_PAGE_SIZE units), via the registered fetch callback — LRU-
 * shared across MSX_CART_CACHE_BUFS physical buffers (see that macro's
 * comment in msx_core.h). No-op if the window's current buffer already
 * holds that exact page. On fetch failure the stale cache content is
 * left in place (a visible/audible glitch, not a crash) and the
 * buffer's page tag is invalidated so the fetch is retried next access. */
static void cart_page_refill(msx_state_t *msx, uint8_t slot_idx, uint8_t win,
                              uint32_t rom_page) {
    cart_bankswitch_count++;
    uint32_t tick = ++msx->cart_cache_tick[slot_idx];

    int8_t buf = msx->cart_cache_win_buf[slot_idx][win];
    if (buf >= 0 && msx->cart_cache_buf_page[slot_idx][buf] == (int32_t)rom_page) {
        msx->cart_cache_lru[slot_idx][buf] = tick;  /* hit: just mark recently used */
        return;
    }

    if (buf < 0) {
        /* Window has no buffer right now — claim a free one (not
         * currently owned by any of the 4 windows), or if all
         * MSX_CART_CACHE_BUFS are owned, evict whichever was least
         * recently touched. */
        for (uint8_t i = 0; i < MSX_CART_CACHE_BUFS; i++) {
            bool claimed = false;
            for (uint8_t w2 = 0; w2 < 4; w2++) {
                if (msx->cart_cache_win_buf[slot_idx][w2] == (int8_t)i) { claimed = true; break; }
            }
            if (!claimed) { buf = (int8_t)i; break; }
        }
        if (buf < 0) {
            uint32_t oldest = 0xFFFFFFFFu;
            for (uint8_t i = 0; i < MSX_CART_CACHE_BUFS; i++) {
                if (msx->cart_cache_lru[slot_idx][i] < oldest) {
                    oldest = msx->cart_cache_lru[slot_idx][i];
                    buf = (int8_t)i;
                }
            }
            for (uint8_t w2 = 0; w2 < 4; w2++) {
                if (msx->cart_cache_win_buf[slot_idx][w2] == buf) {
                    msx->cart_cache_win_buf[slot_idx][w2] = -1;
                    break;
                }
            }
        }
        msx->cart_cache_win_buf[slot_idx][win] = buf;
    }

    cart_fetch_count++;
    uint32_t total_pages = msx->cart_size[slot_idx] / MSX_CART_PAGE_SIZE;
    if (total_pages == 0) total_pages = 1;
    uint32_t safe_page   = rom_page % total_pages;
    uint32_t byte_offset = safe_page * MSX_CART_PAGE_SIZE;
    uint8_t *dest = msx->cart_cache[slot_idx][buf];

    if (msx->cart_fetch_cb &&
        msx->cart_fetch_cb(msx->cart_fetch_userdata, slot_idx, byte_offset, dest)) {
        msx->cart_cache_buf_page[slot_idx][buf] = (int32_t)rom_page;
        msx->cart_cache_lru[slot_idx][buf] = tick;
    } else {
        msx->cart_cache_buf_page[slot_idx][buf] = -1;  /* retry next access */
    }
    /* A miss can hand another window's buffer to this one (LRU eviction)
     * or leave this one invalid — either way the Z80 direct-read map no
     * longer matches; rebuild it (cheap: 8 entries, no fetches). */
    msx_rmap_update(msx);
}

/* The 8KB ROM page logical window `win` (0-3 = 0x4000/0x6000/0x8000/
 * 0xA000) should show for the current bank registers. ASCII16 keeps 16KB
 * bank numbers in cart_bank[0..1] (one per 16KB window), so each 8KB
 * window is half of one; KONAMI's window 0 is fixed at page 0. Used for
 * the lazy refill and for state load (2026-12-22: the lazy path used
 * cart_bank[win] directly, which loaded the wrong page for ASCII16 once
 * a window's buffer had been evicted). */
static uint32_t cart_win_page(const msx_state_t *msx, uint8_t slot_idx, uint8_t win) {
    const uint8_t *bank = msx->cart_bank[slot_idx];
    switch (msx->cart_type[slot_idx]) {
    case MSX_MAPPER_ASCII16: return (uint32_t)bank[win >> 1] * 2u + (win & 1u);
    case MSX_MAPPER_KONAMI:  return win == 0 ? 0u : bank[win];
    default:                 return bank[win];
    }
}

/* Bank number -> bank actually selected: the cartridge ignores the
 * select bits above its ROM size, so out-of-range numbers wrap — same as
 * the paged path's rom_page % total_pages. Matters since 2026-12-22,
 * when Mega ROMs started running through this in-memory path from the
 * flash partition (msx_load_cart_mapped()). */
static inline uint32_t cart_bank_wrap(uint32_t bank, uint32_t size, uint32_t unit) {
    uint32_t n = size / unit;
    return n ? bank % n : bank;
}

/* Return pointer to the effective 8KB page for a cart slot address.
 * addr: 0x0000–0xFFFF (full Z80 address space). */
static const uint8_t *cart_page_ptr(msx_state_t *msx, uint8_t slot_idx,
                                     uint16_t addr) {
    if (msx->cart_size[slot_idx] == 0) return NULL;

    if (msx->cart_paged[slot_idx]) {
        /* Mega ROM mode: 4 uniform 8KB windows regardless of mapper type
         * (ASCII16's 16KB windows are just two adjacent 8KB cache slots
         * — see cart_mapper_write()'s paged branch), but only
         * MSX_CART_CACHE_BUFS physical buffers back them (LRU-shared —
         * see that macro's comment in msx_core.h). A window can be
         * evicted without an explicit bank-switch write telling us to
         * re-fetch (e.g. KONAMI's window 0 is fixed at page 0 and never
         * gets a write once picked), so this path must lazily refill on
         * a miss using the window's last-known desired page
         * (cart_bank), not assume the buffer is already valid. */
        if (addr < 0x4000 || addr >= 0xC000) return NULL;
        uint8_t win = (uint8_t)((addr - 0x4000) >> 13);  /* 0–3 */
        int8_t buf = msx->cart_cache_win_buf[slot_idx][win];
        if (buf < 0 || msx->cart_cache_buf_page[slot_idx][buf] < 0) {
            cart_page_refill(msx, slot_idx, win, cart_win_page(msx, slot_idx, win));
            buf = msx->cart_cache_win_buf[slot_idx][win];
        }
        if (buf < 0) return NULL;  /* fetch failed */
        return &msx->cart_cache[slot_idx][buf][addr & 0x1FFF];
    }

    if (!msx->cart[slot_idx]) return NULL;

    const uint8_t *rom   = msx->cart[slot_idx];
    uint32_t       size  = msx->cart_size[slot_idx];
    uint8_t        mtype = msx->cart_type[slot_idx];
    uint8_t       *bank  = msx->cart_bank[slot_idx];

    switch (mtype) {
    case MSX_MAPPER_PLAIN: {
        /* An 8KB or 16KB ROM is mirrored through the whole slot
         * (0x0000-0xFFFF), as on a real cartridge whose ROM chip only
         * decodes /SLTSL and the low address lines — ported from
         * MSX_emu_pico2 (2026-11-30). Some games rely on it: Zenji's
         * header sits at 0x4000 but its INIT is 0x06C7 and all its code
         * runs from page 0. Without the mirror, page 0 read 0xFF and the
         * game hung on the MSX logo. A 32KB image whose halves are
         * identical (a 16KB ROM dumped twice) is cut to 16KB at load —
         * see plain_mirror_fixup(). */
        if (size == 0x2000u || size == 0x4000u)
            return rom + (addr & (size - 1u));
        /* Linear mapping: slot starts at 0x4000 (page 1 of the slot).
         * ROM occupies 0x4000–0x4000+size-1.  Reads below or above → NULL. */
        if (addr < 0x4000) return NULL;
        uint32_t offset = addr - 0x4000;
        if (offset >= size) return NULL;
        return rom + offset;
    }
    case MSX_MAPPER_ASCII8: {
        /* Four 8KB windows: 0x4000–0x5FFF, 0x6000–0x7FFF,
         *                   0x8000–0x9FFF, 0xA000–0xBFFF */
        if (addr < 0x4000 || addr >= 0xC000) return NULL;
        uint8_t  win    = (addr - 0x4000) >> 13;  /* 0–3 */
        uint32_t offset = cart_bank_wrap(bank[win], size, 0x2000u) * 0x2000u + (addr & 0x1FFF);
        if (offset >= size) return NULL;
        return rom + offset;
    }
    case MSX_MAPPER_ASCII16: {
        /* Two 16KB windows: 0x4000–0x7FFF (bank[0]), 0x8000–0xBFFF (bank[1]) */
        if (addr < 0x4000 || addr >= 0xC000) return NULL;
        uint8_t  win    = (addr >= 0x8000) ? 1 : 0;
        uint32_t offset = cart_bank_wrap(bank[win], size, 0x4000u) * 0x4000u + (addr & 0x3FFF);
        if (offset >= size) return NULL;
        return rom + offset;
    }
    case MSX_MAPPER_KONAMI: {
        /* Four 8KB windows; page 0 fixed at 0x4000–0x5FFF.
         * Windows: 0x4000 (fixed=0), 0x6000 (bank[1]),
         *          0x8000 (bank[2]), 0xA000 (bank[3]) */
        if (addr < 0x4000 || addr >= 0xC000) return NULL;
        uint8_t win     = (addr - 0x4000) >> 13;  /* 0–3 */
        uint8_t pg      = (win == 0) ? 0 : bank[win];
        uint32_t offset = cart_bank_wrap(pg, size, 0x2000u) * 0x2000u + (addr & 0x1FFF);
        if (offset >= size) return NULL;
        return rom + offset;
    }
    default:
        return NULL;
    }
}

/* Handle writes that update mapper bank registers. */
static void cart_mapper_write(msx_state_t *msx, uint8_t slot_idx,
                               uint16_t addr, uint8_t data) {
    uint8_t mtype = msx->cart_type[slot_idx];
    uint8_t *bank = msx->cart_bank[slot_idx];
    bool     paged = msx->cart_paged[slot_idx];

    switch (mtype) {
    case MSX_MAPPER_ASCII8:
        if      (addr >= 0x6000 && addr <= 0x67FF) {
            bank[0] = data;
            if (paged) cart_page_refill(msx, slot_idx, 0, data);
        } else if (addr >= 0x6800 && addr <= 0x6FFF) {
            bank[1] = data;
            if (paged) cart_page_refill(msx, slot_idx, 1, data);
        } else if (addr >= 0x7000 && addr <= 0x77FF) {
            bank[2] = data;
            if (paged) cart_page_refill(msx, slot_idx, 2, data);
        } else if (addr >= 0x7800 && addr <= 0x7FFF) {
            bank[3] = data;
            if (paged) cart_page_refill(msx, slot_idx, 3, data);
        }
        break;
    case MSX_MAPPER_ASCII16:
        /* Each 16KB logical page = 2 adjacent 8KB physical cache slots. */
        if (addr >= 0x6000 && addr <= 0x67FF) {
            bank[0] = data;
            if (paged) {
                cart_page_refill(msx, slot_idx, 0, (uint32_t)data * 2u);
                cart_page_refill(msx, slot_idx, 1, (uint32_t)data * 2u + 1u);
            }
        } else if (addr >= 0x7000 && addr <= 0x77FF) {
            bank[1] = data;
            if (paged) {
                cart_page_refill(msx, slot_idx, 2, (uint32_t)data * 2u);
                cart_page_refill(msx, slot_idx, 3, (uint32_t)data * 2u + 1u);
            }
        }
        break;
    case MSX_MAPPER_KONAMI:
        if      (addr >= 0x6000 && addr <= 0x6FFF) {
            bank[1] = data;
            if (paged) cart_page_refill(msx, slot_idx, 1, data);
        } else if (addr >= 0x8000 && addr <= 0x8FFF) {
            bank[2] = data;
            if (paged) cart_page_refill(msx, slot_idx, 2, data);
        } else if (addr >= 0xA000 && addr <= 0xAFFF) {
            bank[3] = data;
            if (paged) cart_page_refill(msx, slot_idx, 3, data);
        }
        break;
    default:
        break;
    }
}

/* -----------------------------------------------------------------------
 * Direct-read map — see z80.h's rmap[]. Ported from MSX_emu_pico2
 * (2026-12-22; there it took core0 from ~107% to ~90% busy). The Z80 core
 * reads plain ROM/RAM bytes straight from these pointers instead of
 * calling msx_mem_read() for every opcode/operand byte.
 *
 * Mirrors msx_mem_read() exactly: a page that msx_mem_read() would answer
 * with 0xFF (empty slot, outside the ROM) is left NULL, and so is a
 * megarom window whose cache buffer isn't loaded (its first read then
 * takes msx_mem_read() -> cart_page_ptr()'s lazy refill, which rebuilds
 * this map). The paged path deliberately doesn't call cart_page_ptr():
 * building the map must never trigger a flash fetch. Rebuilt on every
 * slot-select write, every cart-area write (mapper registers), every
 * cache refill miss, cart load/eject/reset/state load, and once per frame
 * as a safety net.
 * ----------------------------------------------------------------------- */
static const uint8_t *rmap_cart(msx_state_t *msx, uint8_t idx, uint8_t p) {
    if (msx->cart_size[idx] == 0) return NULL;
    if (msx->cart_paged[idx]) {
        if (p < 2 || p > 5) return NULL;
        int8_t buf = msx->cart_cache_win_buf[idx][p - 2];
        if (buf < 0 || msx->cart_cache_buf_page[idx][buf] < 0) return NULL;
        return msx->cart_cache[idx][buf];
    }
    uint16_t base = (uint16_t)(p * 0x2000u);
    const uint8_t *b = cart_page_ptr(msx, idx, base);
    /* Only when the whole 8KB maps contiguously (a short or odd-sized
     * image falls back to msx_mem_read). */
    if (b && cart_page_ptr(msx, idx, (uint16_t)(base + 0x1FFFu)) != b + 0x1FFF) b = NULL;
    return b;
}

void msx_rmap_update(msx_state_t *msx) {
    z80 *z = &msx->cpu;
    for (uint8_t p = 0; p < 8; p++) {
        uint8_t slot = (msx->slot_select >> ((p >> 1) * 2)) & 0x03;
        const uint8_t *ptr = NULL;
        switch (slot) {
        case 0:
            if (p < MSX_BIOS_SIZE / 0x2000u) ptr = msx->bios + p * 0x2000u;
            break;
        case 1:  ptr = rmap_cart(msx, 0, p); break;
        case 2:  ptr = rmap_cart(msx, 1, p); break;
        default: ptr = msx->ram + p * 0x2000u; break;
        }
        z->rmap[p] = ptr;
        z->rlim[p] = ptr ? 0x2000 : 0;
    }
}

/* -----------------------------------------------------------------------
 * Z80 memory read/write callbacks
 * ----------------------------------------------------------------------- */
uint8_t msx_mem_read(void *userdata, uint16_t addr) {
    msx_state_t *msx = (msx_state_t *)userdata;

    /* Determine which 16KB page and which slot services it */
    uint8_t page = addr >> 14;  /* 0–3 */
    uint8_t slot = (msx->slot_select >> (page * 2)) & 0x03;

    switch (slot) {
    case 0: /* BIOS/BASIC */
        if (addr < MSX_BIOS_SIZE) return msx->bios[addr];
        return 0xFF;

    case 1: /* Cartridge slot 1 */ {
        const uint8_t *p = cart_page_ptr(msx, 0, addr);
        return p ? *p : 0xFF;
    }
    case 2: /* Cartridge slot 2 */ {
        const uint8_t *p = cart_page_ptr(msx, 1, addr);
        return p ? *p : 0xFF;
    }
    case 3: /* RAM */
        return msx->ram[addr];

    default:
        return 0xFF;
    }
}

void msx_mem_write(void *userdata, uint16_t addr, uint8_t data) {
    msx_state_t *msx = (msx_state_t *)userdata;

    uint8_t page = addr >> 14;
    uint8_t slot = (msx->slot_select >> (page * 2)) & 0x03;

    switch (slot) {
    case 0:
        /* BIOS ROM is read-only */
        break;

    case 1:
        cart_mapper_write(msx, 0, addr, data);
        msx_rmap_update(msx);
        break;

    case 2:
        cart_mapper_write(msx, 1, addr, data);
        msx_rmap_update(msx);
        break;

    case 3:
        msx->ram[addr] = data;
        break;
    }
}

/* -----------------------------------------------------------------------
 * Z80 I/O port read/write callbacks
 *
 * superzazu/z80 port callbacks receive z80* (not userdata).
 * We recover the msx_state_t via the cpu field being first in the struct.
 * ----------------------------------------------------------------------- */
uint8_t msx_port_read(z80 *cpu, uint8_t port) {
    msx_state_t *msx = (msx_state_t *)cpu;  /* cpu is first member */

    switch (port) {
    /* VDP data port */
    case 0x98:
        return vrEmuTms9918ReadData(msx->vdp);

    /* VDP status port */
    case 0x99:
        return vrEmuTms9918ReadStatus(msx->vdp);

    /* PSG data read */
    case 0xA2:
        /* Register 14 (I/O Port A) is joystick state on real MSX hardware;
         * emu2149 treats R14/R15 as plain storage (no I/O simulation), so
         * intercept it here and return the port selected by the last
         * register-15 write (bit 6) instead of the stored (stale) value. */
        if (msx->psg_reg == 14) {
            return msx->joy_state[msx->joy_select & 1];
        }
        return PSG_readReg(msx->psg, msx->psg_reg);

    /* PPI port A: slot select */
    case 0xA8:
        return msx->slot_select;

    /* PPI port B: keyboard matrix row */
    case 0xA9:
        return msx->key_matrix[msx->key_row & 0x0F];

    /* PPI port C */
    case 0xAA:
        return msx->ppi_c;

    default:
        return 0xFF;
    }
}

void msx_port_write(z80 *cpu, uint8_t port, uint8_t data) {
    msx_state_t *msx = (msx_state_t *)cpu;

    switch (port) {
    /* VDP data write */
    case 0x98:
        vrEmuTms9918WriteData(msx->vdp, data);
        break;

    /* VDP register/address write */
    case 0x99:
        vrEmuTms9918WriteAddr(msx->vdp, data);
        break;

    /* PSG register select */
    case 0xA0:
        msx->psg_reg = data & 0x0F;
        PSG_writeIO(msx->psg, 0, data);
        break;

    /* PSG data write */
    case 0xA1:
        /* Register 15 (I/O Port B) bit 6 selects which joystick port
         * register 14 reads back on real MSX hardware. */
        if (msx->psg_reg == 15) {
            msx->joy_select = (data >> 6) & 1;
        }
        PSG_writeIO(msx->psg, 1, data);
        break;

    /* PPI port A: slot select (2 bits per page) */
    case 0xA8:
        msx->slot_select = data;
        msx_rmap_update(msx);
        break;

    /* PPI port C: keyboard row select (bits 3:0) + misc */
    case 0xAA:
        msx->ppi_c  = data;
        msx->key_row = data & 0x0F;
        break;

    /* PPI control word (mode set) — accept but ignore */
    case 0xAB:
        break;

    default:
        break;
    }
}

/* -----------------------------------------------------------------------
 * msx_set_joystick
 * ----------------------------------------------------------------------- */
void msx_set_joystick(msx_state_t *msx, uint8_t port, uint8_t state) {
    if (port > 1) return;
    msx->joy_state[port] = state | 0xC0;  /* bits 6-7 always 1 (unused) */
}

/* -----------------------------------------------------------------------
 * VDP interrupt helper
 * ----------------------------------------------------------------------- */
/* TMS9918A INT enable flag is in register 1 bit 5. */
#define TMS_R1_INT_ENABLE 0x20u

static inline bool vdp_int_enabled(msx_state_t *msx) {
    return (vrEmuTms9918RegValue(msx->vdp, TMS_REG_1) & TMS_R1_INT_ENABLE) != 0;
}

/* -----------------------------------------------------------------------
 * Audio: generate PSG samples for one scanline worth of time.
 * Called once per scanline during frame execution.
 * ----------------------------------------------------------------------- */
static void audio_generate_scanline(msx_state_t *msx) {
    /* Exactly MSX_AUDIO_RATE/MSX_FPS samples per emulated frame (22050/60
     * = 367.5, ~1.91 per active line, fraction carried across lines and
     * frames) — ported from MSX_emu_pico2's 2026-11-11 fix. This used to
     * be a fixed 2 per line = 384/frame: PSG_calc() advances the PSG by
     * 1/MSX_AUDIO_RATE s per call, so the PSG ran ~4.5% ahead of the Z80
     * (each emulated 1/60 s frame produced 17.4 ms of sound) and the I2S
     * side (22050 Hz) received more samples than one frame's worth.
     *
     * PSG_calc() is unipolar (0..~12240); its DC is removed with a
     * one-pole high-pass (~3.4 Hz at 22 kHz, Q8 state) so the I2S stream
     * is centered on 0 — no full-scale DC step (click) when output starts,
     * pauses or is muted (cardputer_audio.py writes zeros while muted),
     * and the whole int16 range is available as headroom. Same filter as
     * MSX_emu_pico2. */
    msx->audio_acc += MSX_AUDIO_RATE;
    while (msx->audio_acc >= MSX_FPS * MSX_LINES_ACTIVE) {
        msx->audio_acc -= MSX_FPS * MSX_LINES_ACTIVE;
        if (msx->audio_write_pos < MSX_AUDIO_BUF_SIZE) {
            int32_t psg = PSG_calc(msx->psg);
            msx->psg_dc += ((psg << 8) - msx->psg_dc) >> 10;
            int32_t mix = psg - (msx->psg_dc >> 8);
            if (mix > 32767) mix = 32767;
            if (mix < -32768) mix = -32768;
            msx->audio_buf[msx->audio_write_pos++] = (int16_t)mix;
        }
    }
}

/* -----------------------------------------------------------------------
 * msx_init
 * ----------------------------------------------------------------------- */
void msx_init(msx_state_t *msx) {
    /* Free any VDP/PSG/cart heap allocations from a previous msx_init()
     * call before the memset() below drops those pointers — otherwise
     * every re-init (e.g. re-running the MicroPython script without a
     * hardware reset in between) permanently leaks ~16.8KB from the
     * small (tens of KB) C heap. Safe to call unconditionally: on the
     * very first-ever call, msx is all-zero static/BSS memory already,
     * so vdp/psg/cart are NULL and msx_destroy() is a no-op. */
    msx_destroy(msx);

    memset(msx, 0, sizeof(*msx));

    /* Build RGB565 palette */
    for (int i = 0; i < 16; i++) {
        msx->palette565[i] = rgb888_to_565be(tms_palette_rgb888[i]);
    }

    /* Initialize VDP */
    msx->vdp = vrEmuTms9918New();

    /* Initialize PSG. Real MSX hardware feeds the AY-3-8910/YM2149 with
     * half the Z80 clock (3.579545MHz / 2 = 1.789772MHz) — passing the
     * full Z80 clock here (as emu2149's `clock` parameter, with
     * clk_div left at its default disabled state) doubled every tone
     * generator's computed frequency, making all PSG output sound
     * roughly an octave too high. */
    msx->psg = PSG_new(MSX_CLOCK_HZ / 2, MSX_AUDIO_RATE);
    PSG_setVolumeMode(msx->psg, 1);  /* YM2149 volume table */
    /* quality=1 (emu2149's oversampling rate converter) was tried to
     * reduce aliasing, but its ~20 update_output() calls per PSG_calc()
     * (vs 1 at quality=0) measurably slowed msx_run_frame(), which — since
     * MSX music sequencers are driven by the frame interrupt — was
     * perceived as BGM playing at the wrong tempo. Left at the default 0
     * (nearest-neighbor) to keep emulation speed correct. */

    /* Initialize Z80 */
    z80_init(&msx->cpu);
    msx->cpu.read_byte  = msx_mem_read;
    msx->cpu.write_byte = msx_mem_write;
    msx->cpu.port_in    = msx_port_read;
    msx->cpu.port_out   = msx_port_write;
    msx->cpu.userdata   = msx;

    /* Keyboard all keys released (active-low: 0xFF = no key) */
    memset(msx->key_matrix, 0xFF, sizeof(msx->key_matrix));

    /* Joystick: nothing pressed (active-low: 0xFF = neutral) */
    msx->joy_state[0] = 0xFF;
    msx->joy_state[1] = 0xFF;
    msx->joy_select   = 0;

    /* Default slot layout: BIOS in all pages until BIOS overrides */
    msx->slot_select = 0x00;  /* slot 0 everywhere; BIOS will set up RAM */

    msx->audio_samples_per_frame = MSX_AUDIO_RATE / MSX_FPS;
    msx->initialized = true;
}

/* -----------------------------------------------------------------------
 * msx_load_bios
 * ----------------------------------------------------------------------- */
bool msx_load_bios(msx_state_t *msx, const uint8_t *data, uint32_t size) {
    if (!msx->initialized || !data || size < 0x4000 || size > MSX_BIOS_SIZE) {
        return false;
    }
    memcpy(msx->bios, data, size);
    msx->bios_loaded = true;
    return true;
}

/* Direct pointer to the 32KB BIOS buffer (msx->bios), for zero-copy
 * loading — see msx_mark_bios_loaded()'s comment. Always valid once
 * msx_init() has run (bios[] is part of the static msx_state_t, not
 * separately allocated). */
uint8_t *msx_get_bios_ptr(msx_state_t *msx) {
    return msx->bios;
}

/* Companion to msx_get_bios_ptr(): call after writing the BIOS image
 * directly into that buffer (e.g. via Python's f.readinto(msx.get_bios_
 * view())) instead of going through msx_load_bios()'s own memcpy — same
 * size validation as msx_load_bios(), just without copying data that's
 * already in place. Exists because MicroPython's GC heap on this board is
 * tight enough that even a single ~32KB scratch bytearray for
 * msx_load_bios()'s `data` argument was observed to fail allocation on
 * real hardware; reading straight into msx->bios (already-resident,
 * always-there memory) avoids needing that scratch buffer at all — same
 * zero-copy principle as msx_get_ram_ptr()/msx_get_vram_ptr() for
 * save-states. */
bool msx_mark_bios_loaded(msx_state_t *msx, uint32_t size) {
    if (!msx->initialized || size < 0x4000 || size > MSX_BIOS_SIZE) {
        return false;
    }
    msx->bios_loaded = true;
    return true;
}

/* -----------------------------------------------------------------------
 * msx_load_cart
 * ----------------------------------------------------------------------- */

/* A 32KB PLAIN image whose two halves are identical is a 16KB ROM dumped
 * (or distributed) twice; treat it as 16KB so cart_page_ptr() mirrors it
 * through the whole slot, as on the real cartridge (Zenji's code runs
 * from page 0). The allocation stays 32KB (freed via msx->cart[slot], not
 * by size); only the visible size changes. Ported from MSX_emu_pico2
 * (2026-11-30). */
static void plain_mirror_fixup(msx_state_t *msx, uint8_t slot) {
    if (msx->cart_type[slot] != MSX_MAPPER_PLAIN || msx->cart_paged[slot] ||
        msx->cart_size[slot] != 0x8000u || !msx->cart[slot]) return;
    if (memcmp(msx->cart[slot], msx->cart[slot] + 0x4000, 0x4000) == 0)
        msx->cart_size[slot] = 0x4000u;
}

bool msx_load_cart(msx_state_t *msx, uint8_t slot, const uint8_t *data,
                   uint32_t size, uint8_t mapper) {
    if (!msx->initialized || slot > 1 || !data || size == 0) return false;
    if (size > MSX_CART_MAX_SIZE) return false;

    /* Free previous cart if any */
    msx_eject_cart(msx, slot);

    msx->cart[slot] = (uint8_t *)malloc(size);
    if (!msx->cart[slot]) return false;

    memcpy(msx->cart[slot], data, size);
    msx->cart_size[slot] = size;

    /* Auto-detect mapper if caller requests it */
    msx->cart_type[slot] = (mapper == MSX_MAPPER_PLAIN && size > 0x8000)
                            ? detect_mapper(data, size)
                            : mapper;
    plain_mirror_fixup(msx, slot);

    /* Initialize bank registers: page 0 maps to ROM page 0, etc. */
    msx->cart_bank[slot][0] = 0;
    msx->cart_bank[slot][1] = 1;
    msx->cart_bank[slot][2] = 2;
    msx->cart_bank[slot][3] = 3;

    msx_rmap_update(msx);
    return true;
}

/* -----------------------------------------------------------------------
 * msx_cart_alloc / msx_cart_finalize
 *
 * Two-phase, zero-copy alternative to msx_load_cart() for callers that
 * can't hand over a `data` pointer with the whole cart already in a
 * Python-owned buffer — msx_cart_alloc() mallocs msx->cart[slot] and
 * returns it so the caller can write the ROM directly into that memory
 * (e.g. via Python's f.readinto(memoryview) straight from SD), then
 * msx_cart_finalize() does the mapper-detect/bank-init work
 * msx_load_cart() normally does right after its memcpy. Exists for the
 * same reason as msx_get_bios_ptr()/msx_mark_bios_loaded(): a full-size
 * (up to 32KB) Python scratch bytearray for msx_load_cart()'s `data`
 * argument was observed to fail allocation on this board's GC heap even
 * right after gc.collect(); writing straight into the already-malloc'd
 * msx->cart[slot] avoids needing that scratch buffer at all.
 * ----------------------------------------------------------------------- */
uint8_t *msx_cart_alloc(msx_state_t *msx, uint8_t slot, uint32_t size) {
    if (!msx->initialized || slot > 1 || size == 0 || size > MSX_CART_MAX_SIZE) {
        return NULL;
    }
    msx_eject_cart(msx, slot);
    msx->cart[slot] = (uint8_t *)malloc(size);
    if (!msx->cart[slot]) return NULL;
    msx->cart_size[slot] = size;
    return msx->cart[slot];
}

bool msx_cart_finalize(msx_state_t *msx, uint8_t slot, uint8_t mapper) {
    if (!msx->initialized || slot > 1 || !msx->cart[slot]) return false;
    uint32_t size = msx->cart_size[slot];

    msx->cart_type[slot] = (mapper == MSX_MAPPER_PLAIN && size > 0x8000)
                            ? detect_mapper(msx->cart[slot], size)
                            : mapper;
    plain_mirror_fixup(msx, slot);

    msx->cart_bank[slot][0] = 0;
    msx->cart_bank[slot][1] = 1;
    msx->cart_bank[slot][2] = 2;
    msx->cart_bank[slot][3] = 3;

    msx_rmap_update(msx);
    return true;
}

/* -----------------------------------------------------------------------
 * msx_set_cart_fetch_cb / msx_load_cart_paged
 * ----------------------------------------------------------------------- */
void msx_set_cart_fetch_cb(msx_state_t *msx, msx_cart_fetch_fn cb, void *userdata) {
    msx->cart_fetch_cb       = cb;
    msx->cart_fetch_userdata = userdata;
}

/* See cart_bankswitch_count/cart_fetch_count's comment above
 * cart_page_refill(). Cumulative since boot — callers typically sample
 * the delta over a known interval (e.g. msx_main.py's periodic FPS print)
 * to get a fetches/sec figure comparable against the FPS drop. */
void msx_get_cart_fetch_stats(msx_state_t *msx, uint32_t *bankswitch_count,
                               uint32_t *fetch_count) {
    (void)msx;
    if (bankswitch_count) *bankswitch_count = cart_bankswitch_count;
    if (fetch_count) *fetch_count = cart_fetch_count;
}

bool msx_load_cart_paged(msx_state_t *msx, uint8_t slot, uint32_t total_size,
                          uint8_t mapper) {
    if (!msx->initialized || slot > 1 || total_size == 0) return false;
    if (mapper == MSX_MAPPER_PLAIN) return false;  /* paging needs banking */

    /* Free previous cart if any (either mode) */
    msx_eject_cart(msx, slot);

    /* MSX_CART_CACHE_BUFS (3) independent 8KB allocations, LRU-shared
     * across the 4 logical windows — see that macro's comment in
     * msx_core.h for why not one per window (real-hardware measurement
     * on this no-PSRAM board: usable contiguous C-heap tops out around
     * 31-32KB, not enough margin for 4x8KB=32KB). */
    for (uint8_t buf = 0; buf < MSX_CART_CACHE_BUFS; buf++) {
        msx->cart_cache[slot][buf] = (uint8_t *)malloc(MSX_CART_PAGE_SIZE);
        if (!msx->cart_cache[slot][buf]) {
            for (uint8_t b2 = 0; b2 < buf; b2++) {
                free(msx->cart_cache[slot][b2]);
                msx->cart_cache[slot][b2] = NULL;
            }
            return false;
        }
        msx->cart_cache_buf_page[slot][buf] = -1;
        msx->cart_cache_lru[slot][buf] = 0;
    }
    for (uint8_t win = 0; win < 4; win++) {
        msx->cart_cache_win_buf[slot][win] = -1;
    }
    msx->cart_cache_tick[slot] = 0;

    msx->cart_paged[slot] = true;
    msx->cart_size[slot]  = total_size;
    msx->cart_type[slot]  = mapper;

    /* Same initial bank state as msx_load_cart(): page N maps to ROM
     * page N. Force an initial synchronous fetch for 3 of the 4 windows
     * so the cache holds valid data before the CPU executes anything —
     * the 4th (whichever loses the LRU race here, typically window 0)
     * lazily refills on its first real access via cart_page_ptr(). */
    msx->cart_bank[slot][0] = 0;
    msx->cart_bank[slot][1] = 1;
    msx->cart_bank[slot][2] = 2;
    msx->cart_bank[slot][3] = 3;

    for (uint8_t win = 0; win < 4; win++) {
        cart_page_refill(msx, slot, win, win);
    }

    msx_rmap_update(msx);
    return true;
}

/* -----------------------------------------------------------------------
 * msx_load_cart_mapped — see msx_core.h. Ported idea: MSX_emu_pico2's
 * msx_load_cart_xip() (2026-11-10), where it took NEMESIS2 from 28-53 to
 * a steady 59.8 FPS by ending per-bank-switch page fetches.
 * ----------------------------------------------------------------------- */
bool msx_load_cart_mapped(msx_state_t *msx, uint8_t slot, const uint8_t *rom,
                          uint32_t size, uint8_t mapper) {
    if (!msx->initialized || slot > 1 || !rom || size == 0) return false;
    if (mapper == MSX_MAPPER_PLAIN || mapper > MSX_MAPPER_KONAMI) return false;

    msx_eject_cart(msx, slot);

    msx->cart[slot]          = (uint8_t *)rom;   /* read-only: never written */
    msx->cart_in_flash[slot] = true;
    msx->cart_size[slot]     = size;
    msx->cart_type[slot]     = mapper;
    msx->cart_bank[slot][0] = 0;
    msx->cart_bank[slot][1] = 1;
    msx->cart_bank[slot][2] = 2;
    msx->cart_bank[slot][3] = 3;

    msx_rmap_update(msx);
    return true;
}

/* -----------------------------------------------------------------------
 * msx_eject_cart
 * ----------------------------------------------------------------------- */
void msx_eject_cart(msx_state_t *msx, uint8_t slot) {
    if (slot > 1) return;
    if (!msx->cart_in_flash[slot]) free(msx->cart[slot]);
    msx->cart_in_flash[slot] = false;
    msx->cart[slot]      = NULL;
    for (int i = 0; i < MSX_CART_CACHE_BUFS; i++) {
        free(msx->cart_cache[slot][i]);
        msx->cart_cache[slot][i] = NULL;
        msx->cart_cache_buf_page[slot][i] = -1;
        msx->cart_cache_lru[slot][i] = 0;
    }
    for (int i = 0; i < 4; i++) msx->cart_cache_win_buf[slot][i] = -1;
    msx->cart_cache_tick[slot] = 0;
    msx->cart_paged[slot] = false;
    msx->cart_size[slot] = 0;
    msx->cart_type[slot] = MSX_MAPPER_PLAIN;
    memset(msx->cart_bank[slot], 0, sizeof(msx->cart_bank[slot]));
    msx_rmap_update(msx);
}

/* -----------------------------------------------------------------------
 * msx_reset
 * ----------------------------------------------------------------------- */
void msx_reset(msx_state_t *msx) {
    /* Z80 reset: PC = 0, registers cleared */
    z80_init(&msx->cpu);
    msx->cpu.read_byte  = msx_mem_read;
    msx->cpu.write_byte = msx_mem_write;
    msx->cpu.port_in    = msx_port_read;
    msx->cpu.port_out   = msx_port_write;
    msx->cpu.userdata   = msx;

    vrEmuTms9918Reset(msx->vdp);
    PSG_reset(msx->psg);

    msx->slot_select    = 0x00;
    msx->key_row        = 0;
    msx->ppi_c          = 0;
    msx->psg_reg        = 0;
    msx->frame_tcycles  = 0;
    msx->current_line   = 0;
    msx->audio_write_pos = 0;

    memset(msx->key_matrix, 0xFF, sizeof(msx->key_matrix));

    msx->joy_state[0] = 0xFF;
    msx->joy_state[1] = 0xFF;
    msx->joy_select   = 0;

    msx_rmap_update(msx);   /* z80_init() cleared it; slot_select is 0 again */
}

void (*msx_frame_hook)(const uint8_t *framebuf_idx, const uint16_t *palette565) = NULL;

/* -----------------------------------------------------------------------
 * msx_run_frame
 * Run one complete NTSC frame.
 * Returns: number of audio samples generated this frame.
 * ----------------------------------------------------------------------- */
uint32_t msx_run_frame(msx_state_t *msx) {
    if (!msx->initialized || !msx->bios_loaded) return 0;

    msx->audio_write_pos = 0;  /* reset per-frame audio buffer */
    msx_rmap_update(msx);      /* safety net — see msx_rmap_update() */

    for (uint32_t line = 0; line < MSX_LINES_TOTAL; line++) {
        /* Run Z80 for one scanline worth of T-states */
        unsigned long cycles_before = msx->cpu.cyc;
        while ((msx->cpu.cyc - cycles_before) < MSX_TCYCLES_LINE) {
            z80_step(&msx->cpu);
        }

        /* Render active scanline into framebuf_idx (4bpp packed, 2px/byte —
         * see MSX_FRAMEBUF_SIZE's comment in msx_core.h). scanline_buf[x]
         * holds a palette index (0-15) per pixel; RGB565 conversion is
         * deferred to display-blit time. */
        if (line < MSX_LINES_ACTIVE) {
            vrEmuTms9918ScanLine(msx->vdp, (uint8_t)line, msx->scanline_buf);
            uint8_t *dst = msx->framebuf_idx + line * (MSX_SCREEN_W / 2);
            for (int x = 0; x < MSX_SCREEN_W; x += 2) {
                uint8_t hi = msx->scanline_buf[x]     & 0x0F;
                uint8_t lo = msx->scanline_buf[x + 1] & 0x0F;
                dst[x / 2] = (uint8_t)((hi << 4) | lo);
            }
            /* Generate audio for this active scanline */
            audio_generate_scanline(msx);
            if (line == MSX_LINES_ACTIVE - 1 && msx_frame_hook)
                msx_frame_hook(msx->framebuf_idx, msx->palette565);
        }

        /* Assert VDP interrupt after last active line */
        if (line == MSX_LINES_ACTIVE && vdp_int_enabled(msx)) {
            z80_gen_int(&msx->cpu, 0xFF);
        }
    }

    msx->frame_tcycles = (uint32_t)msx->cpu.cyc;
    return msx->audio_write_pos;
}

uint8_t *msx_get_framebuf_ptr(msx_state_t *msx) {
    return msx->framebuf_idx;
}

const uint16_t *msx_get_palette565_ptr(msx_state_t *msx) {
    return msx->palette565;
}

/* -----------------------------------------------------------------------
 * Debug helpers
 * ----------------------------------------------------------------------- */
uint16_t msx_debug_step(msx_state_t *msx, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) {
        z80_step(&msx->cpu);
    }
    return msx->cpu.pc;
}

void msx_debug_get_cpu(const msx_state_t *msx, msx_debug_cpu_t *out) {
    const z80 *cpu = &msx->cpu;
    out->pc = cpu->pc;
    out->sp = cpu->sp;
    out->a  = cpu->a;
    out->f  = (uint8_t)((cpu->sf << 7) | (cpu->zf << 6) | (cpu->yf << 5) |
                        (cpu->hf << 4) | (cpu->xf << 3) | (cpu->pf << 2) |
                        (cpu->nf << 1) |  cpu->cf);
    out->bc = (uint16_t)((cpu->b << 8) | cpu->c);
    out->de = (uint16_t)((cpu->d << 8) | cpu->e);
    out->hl = (uint16_t)((cpu->h << 8) | cpu->l);
    out->ix = cpu->ix;
    out->iy = cpu->iy;
    out->cyc = (uint32_t)cpu->cyc;
    out->halted = (uint8_t)cpu->halted;
    out->iff1   = (uint8_t)cpu->iff1;
    out->int_mode = cpu->interrupt_mode;
}

uint8_t msx_debug_peek(msx_state_t *msx, uint16_t addr) {
    return msx_mem_read(msx, addr);
}

void msx_debug_run_line(msx_state_t *msx, uint32_t line,
                         bool do_video, bool do_audio, bool do_int) {
    unsigned long cycles_before = msx->cpu.cyc;
    while ((msx->cpu.cyc - cycles_before) < MSX_TCYCLES_LINE) {
        z80_step(&msx->cpu);
    }

    if (line < MSX_LINES_ACTIVE) {
        if (do_video) {
            vrEmuTms9918ScanLine(msx->vdp, (uint8_t)line, msx->scanline_buf);
            uint8_t *dst = msx->framebuf_idx + line * (MSX_SCREEN_W / 2);
            for (int x = 0; x < MSX_SCREEN_W; x += 2) {
                uint8_t hi = msx->scanline_buf[x]     & 0x0F;
                uint8_t lo = msx->scanline_buf[x + 1] & 0x0F;
                dst[x / 2] = (uint8_t)((hi << 4) | lo);
            }
        }
        if (do_audio) {
            audio_generate_scanline(msx);
        }
    }

    if (do_int && line == MSX_LINES_ACTIVE && vdp_int_enabled(msx)) {
        z80_gen_int(&msx->cpu, 0xFF);
    }
}

void msx_debug_get_psg(const msx_state_t *msx, msx_debug_psg_t *out) {
    const PSG *p = msx->psg;
    out->quality  = p->quality;
    out->clk      = p->clk;
    out->rate     = p->rate;
    out->base_incr = p->base_incr;
    out->realstep = p->realstep;
    out->psgtime  = p->psgtime;
    out->psgstep  = p->psgstep;
    out->freq_limit = p->freq_limit;
    out->env_ptr  = p->env_ptr;
    out->env_pause = p->env_pause;
    out->env_continue = p->env_continue;
    out->env_face = p->env_face;
    out->env_freq = p->env_freq;
    out->env_count = p->env_count;
    out->freq0  = p->freq[0];
    out->count0 = p->count[0];
}

int16_t msx_debug_psg_calc_n(msx_state_t *msx, uint32_t n) {
    int16_t last = 0;
    for (uint32_t i = 0; i < n; i++) {
        last = PSG_calc(msx->psg);
    }
    return last;
}

/* -----------------------------------------------------------------------
 * Keyboard
 * ----------------------------------------------------------------------- */
void msx_set_key_matrix(msx_state_t *msx, uint8_t row, uint8_t col_mask) {
    if (row >= MSX_KEY_ROWS) return;
    msx->key_matrix[row] = col_mask;  /* active-low: 0 = pressed */
}

void msx_clear_keys(msx_state_t *msx) {
    memset(msx->key_matrix, 0xFF, sizeof(msx->key_matrix));
}

/* -----------------------------------------------------------------------
 * msx_destroy
 * ----------------------------------------------------------------------- */
void msx_destroy(msx_state_t *msx) {
    for (int i = 0; i < 2; i++) {
        msx_eject_cart(msx, i);
    }
    if (msx->vdp) { vrEmuTms9918Destroy(msx->vdp); msx->vdp = NULL; }
    if (msx->psg) { PSG_delete(msx->psg); msx->psg = NULL; }
    msx->initialized = false;
}

uint8_t *msx_get_vram_ptr(msx_state_t *msx) {
    return msx->vdp ? vrEmuTms9918VramPtr(msx->vdp) : NULL;
}

/* -----------------------------------------------------------------------
 * State save / load
 * ----------------------------------------------------------------------- */

/* Pack Z80 flag bitfields → one byte (S Z Y H X P N C). */
static inline uint8_t _z80_pack_f(const z80 *cpu) {
    return (uint8_t)((cpu->sf << 7) | (cpu->zf << 6) | (cpu->yf << 5) |
                     (cpu->hf << 4) | (cpu->xf << 3) | (cpu->pf << 2) |
                     (cpu->nf << 1) |  cpu->cf);
}

/* Unpack one byte → Z80 flag bitfields. */
static inline void _z80_unpack_f(z80 *cpu, uint8_t f) {
    cpu->sf = (f >> 7) & 1;
    cpu->zf = (f >> 6) & 1;
    cpu->yf = (f >> 5) & 1;
    cpu->hf = (f >> 4) & 1;
    cpu->xf = (f >> 3) & 1;
    cpu->pf = (f >> 2) & 1;
    cpu->nf = (f >> 1) & 1;
    cpu->cf =  f       & 1;
}

void msx_debug_set_cpu(msx_state_t *msx, uint16_t pc, uint16_t sp,
                        uint8_t a, uint8_t f, uint16_t bc, uint16_t de,
                        uint16_t hl, uint16_t ix, uint16_t iy) {
    z80 *cpu = &msx->cpu;
    cpu->pc = pc;
    cpu->sp = sp;
    cpu->a  = a;
    _z80_unpack_f(cpu, f);
    cpu->b = (uint8_t)(bc >> 8); cpu->c = (uint8_t)bc;
    cpu->d = (uint8_t)(de >> 8); cpu->e = (uint8_t)de;
    cpu->h = (uint8_t)(hl >> 8); cpu->l = (uint8_t)hl;
    cpu->ix = ix;
    cpu->iy = iy;
}

size_t msx_save_state_size(void) { return sizeof(msx_save_t); }
size_t msx_save_state_header_size(void) { return MSX_SAVE_HDR_SZ; }

/* Everything in msx_save_t except ram[] — MSX_SAVE_HDR_SZ (64) bytes.
 * Split out so callers can save/load the ~64KB RAM image via a direct,
 * zero-copy view of msx->ram (already-live emulator memory) instead of
 * needing a second ~64KB buffer just for state I/O. */
bool msx_save_state_header(const msx_state_t *msx, void *buf, size_t buf_size) {
    if (!msx->initialized || !msx->bios_loaded) return false;
    if (buf_size < MSX_SAVE_HDR_SZ) return false;

    msx_save_t *s = (msx_save_t *)buf;
    memcpy(s->magic, MSX_SAVE_MAGIC, 8);

    /* Z80 */
    s->pc  = msx->cpu.pc;   s->sp  = msx->cpu.sp;
    s->ix  = msx->cpu.ix;   s->iy  = msx->cpu.iy;
    s->a   = msx->cpu.a;    s->f   = _z80_pack_f(&msx->cpu);
    s->b   = msx->cpu.b;    s->c   = msx->cpu.c;
    s->d   = msx->cpu.d;    s->e   = msx->cpu.e;
    s->h   = msx->cpu.h;    s->l   = msx->cpu.l;
    s->a_  = msx->cpu.a_;   s->f_  = msx->cpu.f_;
    s->b_  = msx->cpu.b_;   s->c_  = msx->cpu.c_;
    s->d_  = msx->cpu.d_;   s->e_  = msx->cpu.e_;
    s->h_  = msx->cpu.h_;   s->l_  = msx->cpu.l_;
    s->i   = msx->cpu.i;    s->r   = msx->cpu.r;
    s->iff1     = (uint8_t)msx->cpu.iff1;
    s->iff2     = (uint8_t)msx->cpu.iff2;
    s->int_mode = msx->cpu.interrupt_mode;
    s->halted   = (uint8_t)msx->cpu.halted;

    /* I/O */
    s->slot_select = msx->slot_select;
    s->psg_reg     = msx->psg_reg;
    s->key_row     = msx->key_row;
    s->ppi_c       = msx->ppi_c;

    /* VDP registers */
    for (int i = 0; i < 8; i++)
        s->vdp_regs[i] = vrEmuTms9918RegValue(msx->vdp, (vrEmuTms9918Register)i);

    /* Mapper banks */
    memcpy(s->cart_bank, msx->cart_bank, sizeof(msx->cart_bank));

    memset(s->_pad, 0, sizeof(s->_pad));
    return true;
}

bool msx_load_state_header(msx_state_t *msx, const void *buf, size_t buf_size) {
    if (buf_size < MSX_SAVE_HDR_SZ) return false;

    const msx_save_t *s = (const msx_save_t *)buf;
    if (memcmp(s->magic, MSX_SAVE_MAGIC, 8) != 0) return false;

    /* Z80 — re-assign callbacks after init */
    z80_init(&msx->cpu);
    msx->cpu.read_byte  = msx_mem_read;
    msx->cpu.write_byte = msx_mem_write;
    msx->cpu.port_in    = msx_port_read;
    msx->cpu.port_out   = msx_port_write;
    msx->cpu.userdata   = msx;

    msx->cpu.pc = s->pc;   msx->cpu.sp = s->sp;
    msx->cpu.ix = s->ix;   msx->cpu.iy = s->iy;
    msx->cpu.a  = s->a;    _z80_unpack_f(&msx->cpu, s->f);
    msx->cpu.b  = s->b;    msx->cpu.c  = s->c;
    msx->cpu.d  = s->d;    msx->cpu.e  = s->e;
    msx->cpu.h  = s->h;    msx->cpu.l  = s->l;
    msx->cpu.a_ = s->a_;   msx->cpu.f_ = s->f_;
    msx->cpu.b_ = s->b_;   msx->cpu.c_ = s->c_;
    msx->cpu.d_ = s->d_;   msx->cpu.e_ = s->e_;
    msx->cpu.h_ = s->h_;   msx->cpu.l_ = s->l_;
    msx->cpu.i  = s->i;    msx->cpu.r  = s->r;
    msx->cpu.iff1           = (bool)s->iff1;
    msx->cpu.iff2           = (bool)s->iff2;
    msx->cpu.interrupt_mode = s->int_mode;
    msx->cpu.halted         = (bool)s->halted;

    /* I/O */
    msx->slot_select = s->slot_select;
    msx->psg_reg     = s->psg_reg;
    msx->key_row     = s->key_row;
    msx->ppi_c       = s->ppi_c;

    /* Mapper banks */
    memcpy(msx->cart_bank, s->cart_bank, sizeof(msx->cart_bank));
    /* A paged (megarom) cart's cache still holds the pre-load pages:
     * re-point every window at the restored banks (2026-12-22 — before,
     * the windows kept showing the old pages after a state load). */
    for (uint8_t sl = 0; sl < 2; sl++) {
        if (!msx->cart_paged[sl]) continue;
        for (uint8_t win = 0; win < 4; win++)
            cart_page_refill(msx, sl, win, cart_win_page(msx, sl, win));
    }
    msx_rmap_update(msx);   /* z80_init() above cleared it */

    /* VDP — soft-reset, then restore R0-R7 via the hardware protocol:
     * send value byte first, then (0x80 | reg_num) to commit.
     * VRAM content is NOT restored (program redraws on next frame). */
    vrEmuTms9918Reset(msx->vdp);
    for (int i = 0; i < 8; i++) {
        vrEmuTms9918WriteAddr(msx->vdp, s->vdp_regs[i]);
        vrEmuTms9918WriteAddr(msx->vdp, (uint8_t)(0x80 | i));
    }

    return true;
}

bool msx_save_state(const msx_state_t *msx, void *buf, size_t buf_size) {
    if (buf_size < sizeof(msx_save_t)) return false;
    if (!msx_save_state_header(msx, buf, buf_size)) return false;
    memcpy(((msx_save_t *)buf)->ram, msx->ram, MSX_RAM_SIZE);
    return true;
}

bool msx_load_state(msx_state_t *msx, const void *buf, size_t buf_size) {
    if (buf_size < sizeof(msx_save_t)) return false;
    if (!msx_load_state_header(msx, buf, buf_size)) return false;
    memcpy(msx->ram, ((const msx_save_t *)buf)->ram, MSX_RAM_SIZE);
    return true;
}
