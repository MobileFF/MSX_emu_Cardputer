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
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "py/mpprint.h"
#include "msx_core.h"   /* msx_frame_hook */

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
 * overhead. 2026-12-24: two half-size buffers (10 rows each, same 9.6KB
 * total as the previous single 20-row buffer) used ping-pong with queued
 * DMA transactions, so converting the next batch overlaps sending this
 * one and the CPU doesn't busy-wait during the transfer. */
#define MSX_DISPLAY_ROW_BATCH 10
static uint8_t dma_buffer[2][MSX_DISPLAY_OUT_W * MSX_DISPLAY_ROW_BATCH * 2];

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

/* Convert output rows [dy0, dy0+rows) into buf; returns bytes written. */
static uint32_t convert_rows(uint8_t *buf, int dy0, int rows,
                             const uint8_t *fb, const uint8_t *pal565) {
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
            buf[buf_idx++] = pal565[idx * 2];
            buf[buf_idx++] = pal565[idx * 2 + 1];
        }
    }
    return buf_idx;
}

/* The render itself. Caller holds g_lock. */
static void render_locked(const uint8_t *fb, const uint8_t *pal565) {
    if (!col_src_ready) build_col_src();

    disp_set_window(MSX_DISPLAY_PANEL_X_OFFSET, MSX_DISPLAY_PANEL_Y_OFFSET,
                     MSX_DISPLAY_PANEL_X_OFFSET + MSX_DISPLAY_OUT_W - 1,
                     MSX_DISPLAY_PANEL_Y_OFFSET + MSX_DISPLAY_OUT_H - 1);
    gpio_set_level((gpio_num_t)g_dc_pin, 1);

    spi_device_handle_t dev = (spi_device_handle_t)g_spi_dev;
    static spi_transaction_t t[2];
    int in_flight = 0;          /* queued transactions not yet collected */
    int b = 0;
    for (int dy0 = 0; dy0 < MSX_DISPLAY_OUT_H; dy0 += MSX_DISPLAY_ROW_BATCH, b ^= 1) {
        int rows = MSX_DISPLAY_OUT_H - dy0;
        if (rows > MSX_DISPLAY_ROW_BATCH) rows = MSX_DISPLAY_ROW_BATCH;
        /* buffer b was last used two batches ago — collect it first */
        if (in_flight == 2) {
            spi_transaction_t *done;
            spi_device_get_trans_result(dev, &done, portMAX_DELAY);
            in_flight--;
        }
        uint32_t n = convert_rows(dma_buffer[b], dy0, rows, fb, pal565);
        memset(&t[b], 0, sizeof(t[b]));
        t[b].length    = n * 8;
        t[b].tx_buffer = dma_buffer[b];
        esp_err_t err = spi_device_queue_trans(dev, &t[b], portMAX_DELAY);
        if (err != ESP_OK) {
            mp_printf(&mp_plat_print, "[msxdisp] render: batch dy0=%d FAILED err=%d\n", dy0, (int)err);
            break;
        }
        in_flight++;
    }
    while (in_flight > 0) {     /* all queued transactions must finish before
                                   the next polling transfer (CASET etc.) */
        spi_transaction_t *done;
        spi_device_get_trans_result(dev, &done, portMAX_DELAY);
        in_flight--;
    }
}

/* -----------------------------------------------------------------------
 * Render task on core 0 (2026-12-24, item 8 of the MSX_emu_pico2 port).
 *
 * MicroPython runs on core 1 (MP_TASK_COREID=1); core 0 was nearly idle.
 * The render (~10ms at 80MHz) used to run synchronously in the main loop,
 * so the loop only drew every 4th frame (RENDER_SKIP=4) to keep the
 * emulation near 60Hz. Now msx_run_frame() calls msx_frame_hook the
 * moment line 191 is done; the hook wakes this task and returns at once.
 *
 * No second framebuffer (C heap too tight for 24KB): the task reads the
 * live framebuf_idx. Core 1 still has to run the 70 vblank lines before
 * the next frame starts rewriting row 0, and the render goes top-down,
 * so it stays ahead of the overwrite unless it is much slower than the
 * emulation (worst case a tear near the bottom, never garbage). The
 * palette is copied at the kick. If the previous render hasn't finished,
 * the frame is simply not drawn (counted in skipped).
 * ----------------------------------------------------------------------- */
static SemaphoreHandle_t g_lock;          /* the SPI device + dma_buffer */
static TaskHandle_t      g_task;
static volatile bool     g_busy;
static const uint8_t    *g_fb;
static uint8_t           g_pal[32];
static volatile uint32_t g_auto_every;    /* 0 = auto render off */
static uint32_t          g_auto_count;
static volatile uint32_t g_rendered, g_skipped;

static void render_task(void *arg) {
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        xSemaphoreTake(g_lock, portMAX_DELAY);
        render_locked(g_fb, g_pal);
        xSemaphoreGive(g_lock);
        g_rendered++;
        g_busy = false;
    }
}

static void frame_hook(const uint8_t *fb, const uint16_t *pal565) {
    uint32_t every = g_auto_every;
    if (every == 0 || !g_ready || !g_task) return;
    if (++g_auto_count < every) return;
    g_auto_count = 0;
    if (g_busy) { g_skipped++; return; }
    g_busy = true;
    g_fb = fb;
    memcpy(g_pal, pal565, sizeof(g_pal));
    xTaskNotifyGive(g_task);
}

static bool ensure_task(void) {
    if (g_task) return true;
    if (!g_lock) g_lock = xSemaphoreCreateMutex();
    if (!g_lock) return false;
    /* Priority 1: above core 0's idle task only, so system tasks there
     * (esp_timer, IPC, USB) always preempt it. */
    if (xTaskCreatePinnedToCore(render_task, "msxdisp", 3072, NULL, 1,
                                &g_task, 0) != pdPASS) {
        g_task = NULL;
        return false;
    }
    return true;
}

bool msx_display_set_auto(uint32_t every) {
    if (every && !ensure_task()) return false;
    g_auto_count = 0;
    g_auto_every = every;
    msx_frame_hook = every ? frame_hook : NULL;
    return true;
}

void msx_display_quiesce(void) {
    msx_display_set_auto(0);
    if (g_lock) {
        xSemaphoreTake(g_lock, portMAX_DELAY);
        xSemaphoreGive(g_lock);
    }
}

void msx_display_get_stats(uint32_t *rendered, uint32_t *skipped) {
    *rendered = g_rendered;
    *skipped  = g_skipped;
}

void msx_display_render(const uint8_t *fb, const uint8_t *pal565) {
    if (!g_ready) return;
    if (!g_lock) g_lock = xSemaphoreCreateMutex();
    if (!g_lock) return;
    /* Waits for an auto render in progress, so this frame (e.g. a SAVED
     * message drawn into the framebuffer) is the last one sent. */
    xSemaphoreTake(g_lock, portMAX_DELAY);
    render_locked(fb, pal565);
    xSemaphoreGive(g_lock);
}
