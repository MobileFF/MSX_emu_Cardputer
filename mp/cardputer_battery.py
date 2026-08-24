"""
Cardputer battery level, read via GPIO10's ADC (BAT_ADC in this project's
esp32_board_backup/M5STACK_CARDPUTER/pins.csv) — Cardputer has no PMIC
(AXP192/2101), just a plain resistor-divided ADC pin, same as how
M5Unified's Power_Class handles board_M5Cardputer (_batAdcPin=10,
_adc_ratio=2.0f).

Uses ADC.read_uv() (ports/esp32/adc.c's madcblock_read_uv_helper(), which
runs the reading through ESP-IDF's adc_cali_create_scheme_curve_fitting()
calibration) rather than a fixed nominal full-scale voltage, so the
result tracks M5Unified's own calibrated mV instead of a rough linear
guess — a first attempt at a calibration-free read_u16() approximation
used a wrong assumed full-scale voltage and read consistently as 0%.
(An earlier real hang during OPT+P testing turned out to be unrelated to
ADC calibration at all — a stale filesystem-copied cardputer_menu.py left
over from unrelated testing was shadowing the frozen module and crashing
on a signature mismatch — so there was never a reason to avoid read_uv()
here.)

init() is called once at boot (see main_cardputer.py's run()), not lazily
from read_percent() itself, so ADC unit/channel/calibration creation
happens outside toggle_pause()'s call stack (itself reached from
kb.poll(), mid-frame) rather than on the first OPT+P press.
"""
from machine import ADC, Pin

_BAT_PIN = 10
_ADC_RATIO = 2.0
_MV_EMPTY = 3300
_MV_RANGE = 4150 - 3350  # matches m5stack/M5Unified's Power_Class.cpp formula verbatim

_adc = None


def init():
    """Creates the ADC object if not already done. Safe to call more than
    once, and never raises — a driver failure here shouldn't be able to
    take the whole emulator down, so a failed init just leaves _adc None
    and read_percent() returns None."""
    global _adc
    if _adc is not None:
        return
    try:
        adc = ADC(Pin(_BAT_PIN))
        adc.atten(ADC.ATTN_11DB)
        _adc = adc
    except Exception:
        pass


def read_percent():
    """Returns an approximate battery charge, 0-100, or None if the ADC
    isn't available (init() wasn't called, or failed)."""
    if _adc is None:
        return None
    try:
        mv = _adc.read_uv() / 1000 * _ADC_RATIO
    except Exception:
        return None
    level = int((mv - _MV_EMPTY) * 100 / _MV_RANGE)
    return max(0, min(100, level))
