#pragma once
#include "esp_partition.h"
#include "esp_rom_crc.h"

// Only the two retired 24 KiB NVS partitions may contain data. Check every
// other byte, including the former LittleFS superblocks, before formatting.
static bool can_initialize(const esp_partition_t *p)
{
    const size_t page = 4096;
    uint32_t buf[256];
    if (!p || p->size % page)
        return false;
    for (size_t off = 0; off < p->size; off += sizeof buf) {
        if (esp_partition_read(p, off, buf, sizeof buf) != ESP_OK)
            return false;
        // NVS active/full/freeing pages store the header CRC over bytes 4..27.
        if (p->address == 0x187000 && off < 48 * 1024 && off % page == 0 &&
            (buf[0] == 0xfffffffe || buf[0] == 0xfffffffc || buf[0] == 0xfffffff8) &&
            buf[7] == esp_rom_crc32_le(UINT32_MAX, (const uint8_t *)&buf[1], 24)) {
            off += page - sizeof buf;
            continue;
        }
        for (size_t j = 0; j < sizeof buf / sizeof *buf; j++)
            if (buf[j] != UINT32_MAX)
                return false;
    }
    return true;
}
