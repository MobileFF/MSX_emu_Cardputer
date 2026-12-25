/*
 * cart_flash.c — Mega ROM resident in memory-mapped flash (Cardputer).
 *
 * 2026-12-22, ported idea from MSX_emu_pico2's cart_xip.c (2026-11-10):
 * there, keeping the whole Mega ROM in XIP flash and pointing the bank
 * windows straight into it took NEMESIS2 from 28-53 FPS to a steady
 * 59.8. Here the Mega ROM path used a 3 x 8KB LRU page cache refilled
 * from a file on the internal FAT filesystem: every miss was a VFS
 * seek+read of 8KB in the middle of a frame (31-33 FPS on Mega ROMs vs
 * far more on plain ROMs). With the ROM mapped by esp_partition_mmap(), a
 * bank switch is a pointer change (msx_load_cart_mapped() treats it as an
 * in-RAM cart), and the 24KB page cache malloc() is no longer needed.
 *
 * Where: the "msxcart" data partition (subtype 0x40) placed after vfs in
 * boards/M5STACK_CARDPUTER/partitions.csv — nothing existing moves.
 *
 * Layout: ROM from partition offset 0 (64KB aligned, mapped as is);
 * header in the partition's last 4KB sector (magic, ROM size, key). The
 * header is erased first (begin) and written last (commit), so an
 * interrupted copy is never mistaken for a valid one. The ROM area is
 * erased one 64KB block at a time as write() reaches it, so no single
 * call blocks for long.
 *
 * Only one ROM is kept. A new copy unmaps the old one first (the caller
 * — modmsx.c — ejects any cart that still points into it).
 */
#include "cart_flash.h"

#include <string.h>
#include "esp_partition.h"

#define CF_LABEL      "msxcart"
#define CF_SECTOR     0x1000u
#define CF_BLOCK      0x10000u
#define CF_MAGIC      "MSXCRT01"
#define CF_KEY_MAX    200

typedef struct {
    char     magic[8];
    uint32_t rom_size;
    uint16_t key_len;
    char     key[CF_KEY_MAX];
} cf_hdr_t;

static const esp_partition_t *part;
static bool                   part_looked_up;
static const void            *map_ptr;
static esp_partition_mmap_handle_t map_handle;
static uint32_t               map_len;

static const esp_partition_t *cf_part(void) {
    if (!part_looked_up) {
        part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
                                        ESP_PARTITION_SUBTYPE_ANY, CF_LABEL);
        part_looked_up = true;
    }
    return part;
}

static uint32_t hdr_offset(const esp_partition_t *p) {
    return (uint32_t)(p->size & ~(CF_SECTOR - 1u)) - CF_SECTOR;
}

uint32_t cart_flash_capacity(void) {
    const esp_partition_t *p = cf_part();
    if (!p || p->size < 2u * CF_SECTOR) return 0;
    return hdr_offset(p);
}

static void cf_unmap(void) {
    if (map_ptr) {
        esp_partition_munmap(map_handle);
        map_ptr = NULL;
        map_len = 0;
    }
}

const uint8_t *cart_flash_lookup(const char *key, size_t key_len, uint32_t size) {
    const esp_partition_t *p = cf_part();
    if (!p || key_len > CF_KEY_MAX || size == 0 || size > cart_flash_capacity()) return NULL;
    cf_hdr_t h;
    if (esp_partition_read(p, hdr_offset(p), &h, sizeof(h)) != ESP_OK) return NULL;
    if (memcmp(h.magic, CF_MAGIC, 8) != 0 || h.rom_size != size ||
        h.key_len != key_len || memcmp(h.key, key, key_len) != 0) return NULL;
    uint32_t len = (size + CF_BLOCK - 1u) & ~(CF_BLOCK - 1u);
    if (len > hdr_offset(p)) len = hdr_offset(p);   /* header sector not needed */
    if (map_ptr && map_len >= size) return (const uint8_t *)map_ptr;
    cf_unmap();
    if (esp_partition_mmap(p, 0, len, ESP_PARTITION_MMAP_DATA, &map_ptr, &map_handle) != ESP_OK) {
        map_ptr = NULL;
        return NULL;
    }
    map_len = len;
    return (const uint8_t *)map_ptr;
}

bool cart_flash_begin(uint32_t size) {
    const esp_partition_t *p = cf_part();
    if (!p || size == 0 || size > cart_flash_capacity()) return false;
    cf_unmap();
    return esp_partition_erase_range(p, hdr_offset(p), CF_SECTOR) == ESP_OK;
}

bool cart_flash_write(uint32_t offset, const uint8_t *buf, size_t len) {
    const esp_partition_t *p = cf_part();
    if (!p || (offset & (CF_SECTOR - 1u)) || (len & (CF_SECTOR - 1u)) || len == 0) return false;
    uint32_t limit = hdr_offset(p);
    if (offset >= limit || len > limit - offset) return false;
    /* Erase each 64KB block (cut short before the header sector) when
     * the write first reaches it. Writes arrive in order from 0. */
    for (uint32_t a = offset; a < offset + len; a += CF_SECTOR) {
        if ((a & (CF_BLOCK - 1u)) == 0) {
            uint32_t n = CF_BLOCK;
            if (n > limit - a) n = limit - a;
            if (esp_partition_erase_range(p, a, n) != ESP_OK) return false;
        }
    }
    return esp_partition_write(p, offset, buf, len) == ESP_OK;
}

bool cart_flash_commit(const char *key, size_t key_len, uint32_t size) {
    const esp_partition_t *p = cf_part();
    if (!p || key_len > CF_KEY_MAX || size == 0 || size > cart_flash_capacity()) return false;
    cf_hdr_t h;
    memset(&h, 0xFF, sizeof(h));
    memcpy(h.magic, CF_MAGIC, 8);
    h.rom_size = size;
    h.key_len  = (uint16_t)key_len;
    memcpy(h.key, key, key_len);
    return esp_partition_write(p, hdr_offset(p), &h, sizeof(h)) == ESP_OK;
}
