#ifndef Z80_Z80_H_
#define Z80_Z80_H_

#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>

typedef struct z80 z80;
struct z80 {
  uint8_t (*read_byte)(void*, uint16_t);
  void (*write_byte)(void*, uint16_t, uint8_t);
  uint8_t (*port_in)(z80*, uint8_t);
  void (*port_out)(z80*, uint8_t, uint8_t);
  // Optional CALL/RST hook (NULL by default — zero overhead when unused).
  // Called with (userdata, target address) whenever a CALL nn, a
  // conditional CALL cc,nn whose condition is true, or an RST n
  // instruction is about to execute — i.e. every place that would
  // otherwise push the return address and jump. Returning true intercepts
  // the call entirely: the push and jump are both skipped, so execution
  // just continues at the instruction after the CALL/RST, as if the
  // "subroutine" the hook implements had already run and returned.
  // Returning false executes the CALL/RST normally. This is a project
  // addition (not part of upstream superzazu/z80) — see msx's
  // set_call_hook()/clear_call_hook() Python API.
  bool (*call_hook)(void*, uint16_t);
  void* userdata;

  unsigned long cyc; // cycle count (t-states)

  uint16_t pc, sp, ix, iy; // special purpose registers
  uint16_t mem_ptr; // "wz" register
  uint8_t a, b, c, d, e, h, l; // main registers
  uint8_t a_, b_, c_, d_, e_, h_, l_, f_; // alternate registers
  uint8_t i, r; // interrupt vector, memory refresh

  // flags: sign, zero, yf, half-carry, xf, parity/overflow, negative, carry
  bool sf : 1, zf : 1, yf : 1, hf : 1, xf : 1, pf : 1, nf : 1, cf : 1;

  uint8_t iff_delay;
  uint8_t interrupt_mode;
  uint8_t int_data;
  bool iff1 : 1, iff2 : 1;
  bool halted : 1;
  bool int_pending : 1, nmi_pending : 1;

  // Direct-read map, one entry per 8KB page (ported from MSX_emu_pico2,
  // 2026-12-22). rb() reads rmap[p][addr & 0x1FFF] without calling
  // read_byte when rmap[p] != NULL and (addr & 0x1FFF) < rlim[p]; anything
  // else (empty slots, a megarom window whose cache buffer isn't loaded)
  // still goes through read_byte. The owner (msx_core.c's
  // msx_rmap_update()) must rebuild it whenever what read_byte would
  // return for a page can change. z80_init() clears it (= every read via
  // read_byte, as upstream).
  const uint8_t* rmap[8];
  uint16_t rlim[8];
};

void z80_init(z80* const z);
void z80_step(z80* const z);
void z80_debug_output(z80* const z);
void z80_gen_nmi(z80* const z);
void z80_gen_int(z80* const z, uint8_t data);

#endif // Z80_Z80_H_
