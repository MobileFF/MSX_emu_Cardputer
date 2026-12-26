"""
Cardputer I2S audio output for the MSX PSG.

Drains msx.drain_audio_ring() (fed every msx.run_frame() call — see
modmsx.c's audio ring buffer, producer side already hardware-independent)
and writes samples to the Cardputer's built-in I2S speaker (NS4168
class-D amp). Call service() once per main loop iteration, the same
cadence as msx.run_frame() — never blocks on the MSX side (drain_audio_ring
returns whatever's ready, possibly nothing); i2s.write() itself may block
briefly if its internal DMA buffer is momentarily full, same as any
bounded-ring consumer.

Pins (see doc/cardputer_gotchas.md): BCLK=41 SDATA=42 LRCLK=43 (LRCLK is
time-shared with the mic clock — irrelevant here, no mic use). Unlike the
Pico 2 build's PWM+piezo output, Cardputer has no piezo GPIO path at all;
I2S is the only audio output.
"""
from machine import I2S, Pin

# Must match msx_core.h's MSX_AUDIO_RATE.
AUDIO_RATE = 22050

# Volume level -> msx.set_audio_volume() gain (256 = unity), 3dB per step.
# The top level is unity, i.e. the loudness before volume control existed
# (user decision: no need to go louder than that), and is the default.
VOLUME_GAINS = (0, 11, 16, 23, 32, 45, 64, 91, 128, 181, 256)
MAX_LEVEL = len(VOLUME_GAINS) - 1
DEFAULT_LEVEL = MAX_LEVEL


class CardputerAudio:
    def __init__(self, msx_module, rate=AUDIO_RATE, chunk=512):
        self._msx = msx_module
        self._chunk = chunk
        self._muted = False
        # Written out instead of real samples while muted, sized to the
        # largest a single drain_audio_ring(chunk) call can return
        # (int16 mono) — zeroed once, sliced per-call, no per-frame
        # allocation. Kept separate from the volume level (set_level()
        # below) so unmuting restores the previous volume.
        self._silence = bytearray(chunk * 2)
        self._i2s = I2S(0, sck=Pin(41), ws=Pin(43), sd=Pin(42),
                         mode=I2S.TX, bits=16, format=I2S.MONO,
                         rate=rate, ibuf=4096)

    def set_muted(self, muted):
        self._muted = bool(muted)

    def set_level(self, level):
        """Set the volume, clamped to 0..MAX_LEVEL. Returns the level used."""
        level = min(MAX_LEVEL, max(0, level))
        self._msx.set_audio_volume(VOLUME_GAINS[level])
        return level

    def service(self):
        """Drain whatever's ready in the ring buffer and write it out
        (or, while muted, write silence of the same length instead —
        still draining the ring keeps it from backing up/dropping
        samples once unmuted)."""
        data = self._msx.drain_audio_ring(self._chunk)
        if not data:
            return
        if self._muted:
            self._i2s.write(memoryview(self._silence)[:len(data)])
        else:
            self._i2s.write(data)

    def deinit(self):
        self._i2s.deinit()
