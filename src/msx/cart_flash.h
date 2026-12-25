/* cart_flash.h — Mega ROM resident in the "msxcart" flash partition,
 * read through esp_partition_mmap(). See cart_flash.c. */
#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

/* Largest ROM that fits (0 = no msxcart partition in this build's table). */
uint32_t cart_flash_capacity(void);

/* Mapped pointer to the ROM if the partition already holds a complete
 * copy recorded under (key, size); NULL otherwise. key: any string that
 * identifies the source file (mp/msx_sd.py passes path|size|mtime). */
const uint8_t *cart_flash_lookup(const char *key, size_t key_len, uint32_t size);

/* Copy protocol: begin() (unmaps, invalidates the old copy), write() the
 * ROM in order from offset 0 in multiples of 4KB (pad the last chunk with
 * 0xFF), then commit() (records the header). The caller must eject any
 * cart still pointing into the old mapping before begin(). */
bool cart_flash_begin(uint32_t size);
bool cart_flash_write(uint32_t offset, const uint8_t *buf, size_t len);
bool cart_flash_commit(const char *key, size_t key_len, uint32_t size);
