/*
 * modmsx_display.c — MicroPython C module wrapper for msx_display.c.
 * Exposes the `msxdisp` module to MicroPython.
 *
 * Usage from Python — panel reset+init still goes through
 * mp/st7789_cardputer.py, but its machine.SPI object MUST be .deinit()'d
 * before calling setup_display() below (see msx_display.h for why —
 * both claim the same physical SPI2_HOST peripheral):
 *   from machine import Pin, SPI
 *   spi = SPI(1, baudrate=40000000, sck=Pin(36), mosi=Pin(35))
 *   disp = st7789_cardputer.ST7789Cardputer(spi, Pin(37, Pin.OUT),
 *                                            Pin(34, Pin.OUT), Pin(33, Pin.OUT))
 *   Pin(38, Pin.OUT, value=1)   # backlight
 *   spi.deinit()                # release SPI2_HOST before msxdisp claims it
 *   import msxdisp
 *   msxdisp.setup_display(37, 34, 40000000)  # cs_pin=37, dc_pin=34
 *   while True:
 *       msx.run_frame()
 *       msxdisp.render(msx.get_framebuf_view(), msx.get_palette565_view())
 *
 * Owns the ESP-IDF spi_master bus/device (SPI2_HOST, dedicated to the LCD —
 * see mp/cardputer_gotchas.md's pin table; microSD lives on a separate
 * bus/pins entirely, so this is never shared) for the per-frame blit.
 * Modeled on the sibling PB-1000_emu_cardputer project's modlcd_controller.c.
 */
#include "msx_display.h"
#include "py/runtime.h"
#include "py/obj.h"
#include "py/mpprint.h"
#include "py/mphal.h"
#include "driver/spi_master.h"
#include "driver/gpio.h"

/* Cardputer's built-in ST7789V2 LCD is on fixed board pins (not
 * user-wireable), so MOSI/SCK are hardcoded here rather than threaded
 * through setup_display()'s API — matches modlcd_controller.c's own
 * CARDPUTER_LCD_MOSI/SCK convention. */
#define CARDPUTER_LCD_MOSI 35
#define CARDPUTER_LCD_SCK  36

static spi_device_handle_t g_spi_dev   = NULL;
static bool                g_bus_ready = false;

/* msxdisp.setup_display(cs_pin, dc_pin, baud=40000000) */
static mp_obj_t mod_msxdisp_setup_display(size_t n_args, const mp_obj_t *args) {
    uint8_t  cs_pin = (uint8_t)mp_obj_get_int(args[0]);
    uint8_t  dc_pin = (uint8_t)mp_obj_get_int(args[1]);
    uint32_t baud   = (n_args > 2) ? (uint32_t)mp_obj_get_int(args[2]) : 40000000u;

    if (!g_bus_ready) {
        spi_bus_config_t buscfg = {
            .mosi_io_num     = CARDPUTER_LCD_MOSI,
            .miso_io_num     = -1,
            .sclk_io_num     = CARDPUTER_LCD_SCK,
            .quadwp_io_num   = -1,
            .quadhd_io_num   = -1,
            .max_transfer_sz = MSX_DISPLAY_OUT_W * 20 * 2,
        };
        /* SPI2_HOST (a.k.a. HSPI): dedicated to the LCD, never shared with
         * microSD (separate pins entirely on Cardputer). */
        esp_err_t err = spi_bus_initialize(SPI2_HOST, &buscfg, SPI_DMA_CH_AUTO);
        mp_printf(&mp_plat_print, "[msxdisp] spi_bus_initialize err=%d\n", (int)err);
        if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
            mp_raise_msg_varg(&mp_type_OSError,
                MP_ERROR_TEXT("msxdisp spi_bus_initialize failed: %d"), (int)err);
        }
        g_bus_ready = true;
    }

    if (g_spi_dev != NULL) {
        msx_display_quiesce();   /* no render may be using the old device */
        spi_bus_remove_device(g_spi_dev);
        g_spi_dev = NULL;
    }

    spi_device_interface_config_t devcfg = {
        .clock_speed_hz = (int)baud,
        .mode           = 0,
        .spics_io_num   = cs_pin,
        .queue_size     = 2,     /* msx_display.c ping-pongs two batches */
    };
    esp_err_t err = spi_bus_add_device(SPI2_HOST, &devcfg, &g_spi_dev);
    mp_printf(&mp_plat_print, "[msxdisp] spi_bus_add_device err=%d cs=%u baud=%d dev=%p\n",
              (int)err, (unsigned)cs_pin, devcfg.clock_speed_hz, (void *)g_spi_dev);
    if (err != ESP_OK) {
        mp_raise_msg_varg(&mp_type_OSError,
            MP_ERROR_TEXT("msxdisp spi_bus_add_device failed: %d"), (int)err);
    }

    msx_display_setup((void *)g_spi_dev, dc_pin);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_VAR_BETWEEN(mod_msxdisp_setup_display_obj, 2, 3,
                                            mod_msxdisp_setup_display);

/* msxdisp.render(fb, pal565) — fb: msx.get_framebuf_view() (24576 bytes),
 * pal565: msx.get_palette565_view() (32 bytes). */
static mp_obj_t mod_msxdisp_render(mp_obj_t fb_obj, mp_obj_t pal_obj) {
    mp_buffer_info_t fb_buf, pal_buf;
    mp_get_buffer_raise(fb_obj, &fb_buf, MP_BUFFER_READ);
    mp_get_buffer_raise(pal_obj, &pal_buf, MP_BUFFER_READ);
    if (fb_buf.len < (size_t)(MSX_DISPLAY_SRC_W * MSX_DISPLAY_SRC_H / 2) ||
        pal_buf.len < 32) {
        mp_raise_ValueError(MP_ERROR_TEXT("msxdisp.render: buffer too small"));
    }
    msx_display_render((const uint8_t *)fb_buf.buf, (const uint8_t *)pal_buf.buf);
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_2(mod_msxdisp_render_obj, mod_msxdisp_render);

/* msxdisp.set_auto_render(every: int) -> None
 * Draw every `every`-th emulated frame automatically on CPU core 0, from
 * inside msx.run_frame() (see msx_display.c). 0 = off: the main loop
 * calls render() itself as before. Turn it off while a message drawn
 * into the framebuffer must stay on screen. 2026-12-24. */
static mp_obj_t mod_msxdisp_set_auto_render(mp_obj_t every_obj) {
    mp_int_t every = mp_obj_get_int(every_obj);
    if (every < 0) every = 0;
    if (!msx_display_set_auto((uint32_t)every)) {
        mp_raise_msg(&mp_type_OSError, MP_ERROR_TEXT("msxdisp: render task create failed"));
    }
    return mp_const_none;
}
static MP_DEFINE_CONST_FUN_OBJ_1(mod_msxdisp_set_auto_render_obj, mod_msxdisp_set_auto_render);

/* msxdisp.get_render_stats() -> (rendered, skipped)  cumulative */
static mp_obj_t mod_msxdisp_get_render_stats(void) {
    uint32_t r, s;
    msx_display_get_stats(&r, &s);
    mp_obj_t t[2] = { mp_obj_new_int_from_uint(r), mp_obj_new_int_from_uint(s) };
    return mp_obj_new_tuple(2, t);
}
static MP_DEFINE_CONST_FUN_OBJ_0(mod_msxdisp_get_render_stats_obj, mod_msxdisp_get_render_stats);

static const mp_rom_map_elem_t msxdisp_module_globals_table[] = {
    { MP_ROM_QSTR(MP_QSTR___name__),      MP_ROM_QSTR(MP_QSTR_msxdisp) },
    { MP_ROM_QSTR(MP_QSTR_setup_display), MP_ROM_PTR(&mod_msxdisp_setup_display_obj) },
    { MP_ROM_QSTR(MP_QSTR_render),        MP_ROM_PTR(&mod_msxdisp_render_obj) },
    { MP_ROM_QSTR(MP_QSTR_set_auto_render),  MP_ROM_PTR(&mod_msxdisp_set_auto_render_obj) },
    { MP_ROM_QSTR(MP_QSTR_get_render_stats), MP_ROM_PTR(&mod_msxdisp_get_render_stats_obj) },
};
static MP_DEFINE_CONST_DICT(msxdisp_module_globals, msxdisp_module_globals_table);

const mp_obj_module_t msxdisp_user_cmodule = {
    .base = { &mp_type_module },
    .globals = (mp_obj_dict_t *)&msxdisp_module_globals,
};

MP_REGISTER_MODULE(MP_QSTR_msxdisp, msxdisp_user_cmodule);
