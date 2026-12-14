/* A few checked VZIP ranges from the user's own game, prepared by native_debug_rows.py. */
#ifndef SAR_MISSION_ROW_DATA_H
#define SAR_MISSION_ROW_DATA_H

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct { uint64_t start; uint32_t length, payload, checksum, replaces; } SarRowRange;
typedef struct { char magic[8]; uint64_t original_size; uint32_t count, reserved; } SarRowHeader;
_Static_assert(sizeof(SarRowHeader) == 24 && sizeof(SarRowRange) == 24, "mission row file format");

static unsigned char *row_data;
static uint64_t row_archive_size, row_virtual_size;

static uint32_t row_crc32(const unsigned char *data, size_t length) {
    uint32_t crc = UINT32_MAX;
    for (size_t i = 0; i < length; i++) {
        crc ^= data[i];
        for (unsigned b = 0; b < 8; b++) crc = (crc >> 1) ^ (0xedb88320u & (0u-(crc & 1u)));
    }
    return ~crc;
}

static int row_mount(const char *sidecar, int fd, uint64_t archive_base, uint64_t archive_size) {
    free(row_data);
    row_data = NULL;
    row_archive_size = row_virtual_size = 0;
    if (!sidecar) return 0;
    FILE *fp = fopen(sidecar, "rb");
    if (!fp) return 0;
    struct stat st;
    unsigned char *data = NULL;
    int ok = 0;
    if (fstat(fileno(fp), &st) != 0 || st.st_size < 24 || st.st_size > 2*1024*1024) goto done;
    size_t bytes = (size_t)st.st_size;
    data = malloc(bytes);
    if (!data || fread(data, 1, bytes, fp) != bytes) goto done;
    const SarRowHeader *h = (const SarRowHeader *)data;
    if (memcmp(h->magic, "BRROWS1", 8) || !h->count || h->count > 32 ||
        sizeof(*h) + h->count * sizeof(SarRowRange) > bytes) goto done;
    if (fd < 0 || archive_size != h->original_size) goto done;
    uint64_t end = 0, virtual_size = h->original_size;
    const SarRowRange *ranges = (const SarRowRange *)(h+1);
    for (unsigned i = 0; i < h->count; i++) {
        const SarRowRange *r = &ranges[i];
        if (!r->length || r->start < end || r->start > UINT64_MAX - r->length ||
            r->payload < sizeof(*h) + h->count * sizeof(*r) ||
            r->payload > bytes || r->length > bytes - r->payload) goto done;
        end = r->start + r->length;
        if (r->replaces == 1 && end <= h->original_size) {
            unsigned char *original = malloc(r->length);
            if (!original) goto done;
            int matches = pread(fd, original, r->length, (off_t)(archive_base + r->start)) == (ssize_t)r->length &&
                          row_crc32(original, r->length) == r->checksum;
            free(original);
            if (!matches) goto done;
        } else if (r->replaces == 0 && r->start == virtual_size) {
            virtual_size = end;
        } else goto done;
    }
    row_archive_size = h->original_size;
    row_virtual_size = virtual_size;
    row_data = data;
    data = NULL;
    ok = 1;
done:
    free(data);
    fclose(fp);
    return ok ? 1 : -1;
}

static int row_read(int fd, uint64_t archive_base, void *output, uint64_t off, uint32_t length) {
    if (off >= row_virtual_size) return 0;
    if (length > row_virtual_size - off) length = (uint32_t)(row_virtual_size - off);
    uint32_t base = off >= row_archive_size ? 0 :
                    (uint32_t)(row_archive_size - off < length ? row_archive_size - off : length);
    if (base && pread(fd, output, base, (off_t)(archive_base + off)) != (ssize_t)base) return -1;
    const SarRowHeader *h = (const SarRowHeader *)row_data;
    const SarRowRange *ranges = (const SarRowRange *)(h+1);
    for (unsigned i = 0; i < h->count; i++) {
        const SarRowRange *r = &ranges[i];
        if (r->start >= off + length) break;
        uint64_t finish = r->start + r->length;
        if (finish <= off) continue;
        uint64_t left = off > r->start ? off : r->start;
        uint64_t right = finish < off + length ? finish : off + length;
        memcpy((unsigned char *)output + (left-off), row_data + r->payload + (left-r->start), right-left);
    }
    return (int)length;
}
#endif
