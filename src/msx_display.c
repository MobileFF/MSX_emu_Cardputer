/*
 * msx_display.c — see msx_display.h for design notes.
 *
 * ESP32-only (Cardputer-only project — no RP2040/unix stub path needed,
 * unlike msx_core.c's HAVE_PICO_SDK split).
 */
#include "msx_display.h"
#include <string.h>
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "py/mpprint.h"

static void   *g_spi_dev = NULL;  /* spi_device_handle_t, owned by modmsx_display.c */
static uint8_t g_dc_pin  = 0xFF;
static bool    g_ready   = false;

void msx_display_setup(void *spi_dev, uint8_t dc_pin) {
    g_spi_dev = spi_dev;
    g_dc_pin  = dc_pin;
    g_ready   = (spi_dev != NULL);

    gpio_reset_pin((gpio_num_t)dc_pin);
    gpio_set_direction((gpio_num_t)dc_pin, GPIO_MODE_OUTPUT);
    gpio_set_level((gpio_num_t)dc_pin, 0);

    mp_printf(&mp_plat_print, "[msxdisp] msx_display_setup: spi_dev=%p dc_pin=%u ready=%d\n",
              spi_dev, (unsigned)dc_pin, (int)g_ready);
}

static void disp_xfer(const uint8_t *data, size_t len, bool is_data) {
    gpio_set_level((gpio_num_t)g_dc_pin, is_data ? 1 : 0);
    spi_transaction_t t;
    memset(&t, 0, sizeof(t));
    t.length    = len * 8;
    t.tx_buffer = data;
    esp_err_t err = spi_device_polling_transmit((spi_device_handle_t)g_spi_dev, &t);
    if (err != ESP_OK) {
        mp_printf(&mp_plat_print, "[msxdisp] disp_xfer FAILED err=%d is_data=%d len=%u\n",
                  (int)err, (int)is_data, (unsigned)len);
    }
}

static void disp_cmd(uint8_t cmd) { disp_xfer(&cmd, 1, false); }
static void disp_data(const uint8_t *data, size_t len) { disp_xfer(data, len, true); }

static void disp_set_window(uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1) {
    uint8_t buf[4];
    disp_cmd(0x2A); /* CASET */
    buf[0] = (uint8_t)(x0 >> 8); buf[1] = (uint8_t)x0;
    buf[2] = (uint8_t)(x1 >> 8); buf[3] = (uint8_t)x1;
    disp_data(buf, 4);
    disp_cmd(0x2B); /* PASET */
    buf[0] = (uint8_t)(y0 >> 8); buf[1] = (uint8_t)y0;
    buf[2] = (uint8_t)(y1 >> 8); buf[3] = (uint8_t)y1;
    disp_data(buf, 4);
    disp_cmd(0x2C); /* RAMWR */
}

/* Rows are batched per SPI transaction to amortize per-transaction setup
 * overhead (matches the sibling PB-1000 project's proven 240*20*2 buffer
 * size for this same physical panel/bus). */
#define MSX_DISPLAY_ROW_BATCH 20
static uint8_t dma_buffer[MSX_DISPLAY_OUT_W * MSX_DISPLAY_ROW_BATCH * 2];

/* Precomputed output-column -> source-column mapping (avoids a division
 * per pixel in the hot render loop). The scale ratio is fixed at compile
 * time (always 256->240), so this only ever needs computing once. */
static uint16_t col_src[MSX_DISPLAY_OUT_W];
static bool     col_src_ready = false;

static void build_col_src(void) {
    uint32_t step_x_fp = ((uint32_t)MSX_DISPLAY_SRC_W << 16) / MSX_DISPLAY_OUT_W;
    uint32_t sx_fp = 0;
    for (int dx = 0; dx < MSX_DISPLAY_OUT_W; dx++) {
        uint16_t sx = (uint16_t)(sx_fp >> 16);
        if (sx >= MSX_DISPLAY_SRC_W) sx = MSX_DISPLAY_SRC_W - 1;
        col_src[dx] = sx;
        sx_fp += step_x_fp;
    }
    col_src_ready = true;
}

void msx_display_render(const uint8_t *fb, const uint8_t *pal565) {
    if (!g_ready) return;
    if (!col_src_ready) build_col_src();

    disp_set_window(MSX_DISPLAY_PANEL_X_OFFSET, MSX_DISPLAY_PANEL_Y_OFFSET,
                     MSX_DISPLAY_PANEL_X_OFFSET + MSX_DISPLAY_OUT_W - 1,
                     MSX_DISPLAY_PANEL_Y_OFFSET + MSX_DISPLAY_OUT_H - 1);
    gpio_set_level((gpio_num_t)g_dc_pin, 1);

    for (int dy0 = 0; dy0 < MSX_DISPLAY_OUT_H; dy0 += MSX_DISPLAY_ROW_BATCH) {
        int rows = MSX_DISPLAY_OUT_H - dy0;
        if (rows > MSX_DISPLAY_ROW_BATCH) rows = MSX_DISPLAY_ROW_BATCH;

        uint32_t buf_idx = 0;
        for (int r = 0; r < rows; r++) {
            int dy = dy0 + r;
            uint16_t sy = (uint16_t)(((uint32_t)dy * MSX_DISPLAY_SRC_H) / MSX_DISPLAY_OUT_H);
            if (sy >= MSX_DISPLAY_SRC_H) sy = MSX_DISPLAY_SRC_H - 1;
            const uint8_t *src_row = fb + (uint32_t)sy * (MSX_DISPLAY_SRC_W / 2);

            for (int dx = 0; dx < MSX_DISPLAY_OUT_W; dx++) {
                uint16_t sx   = col_src[dx];
                uint8_t  byte = src_row[sx >> 1];
                uint8_t  idx  = (sx & 1) ? (byte & 0x0F) : (byte >> 4);
                dma_buffer[buf_idx++] = pal565[idx * 2];
                dma_buffer[buf_idx++] = pal565[idx * 2 + 1];
            }
        }

        spi_transaction_t t;
        memset(&t, 0, sizeof(t));
        t.length    = buf_idx * 8;
        t.tx_buffer = dma_buffer;
        esp_err_t err = spi_device_polling_transmit((spi_device_handle_t)g_spi_dev, &t);
        if (err != ESP_OK) {
            mp_printf(&mp_plat_print, "[msxdisp] render: batch dy0=%d FAILED err=%d\n", dy0, (int)err);
        }
    }
}
