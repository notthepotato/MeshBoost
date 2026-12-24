#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace meshboost
{

// A held DM as it is kept in flash, so it survives a restart.
struct __attribute__((packed)) OutboxRecord {
    static constexpr uint8_t MAX_TEXT = 233;

    uint32_t dest;
    uint32_t id;
    uint32_t ageSecs;   // time held when the file was written
    uint32_t savedTime; // wall clock at that moment, 0 when it wasn't known
    uint32_t replyId;
    uint32_t emoji;
    uint16_t portnum;
    uint8_t channel;
    uint8_t hopLimit;
    uint8_t pki;
    uint8_t rounds;
    uint8_t handoffs;
    uint8_t refused;
    uint8_t textLen;
    uint8_t text[MAX_TEXT]; // only textLen bytes are written
};

namespace outboxfile
{
static constexpr uint32_t MAGIC = 0x584F424D; // "MBOX" little-endian
static constexpr uint8_t VERSION = 1;
static constexpr size_t RECORD_HEAD = offsetof(OutboxRecord, text);
static constexpr size_t FILE_HEAD = 4 + 1 + 1; // magic, version, record count
static constexpr size_t FILE_TAIL = 4;         // checksum of everything before it

constexpr size_t maxSize(uint8_t records)
{
    return FILE_HEAD + records * sizeof(OutboxRecord) + FILE_TAIL;
}

inline uint32_t checksum(const uint8_t *data, size_t len)
{
    uint32_t h = 2166136261u; // FNV-1a
    for (size_t i = 0; i < len; i++)
        h = (h ^ data[i]) * 16777619u;
    return h;
}

// Returns the size written to `out`, or 0 if it did not fit.
inline size_t encode(const OutboxRecord *records, uint8_t count, uint8_t *out, size_t cap)
{
    size_t len = FILE_HEAD + FILE_TAIL;
    for (uint8_t i = 0; i < count; i++) {
        if (records[i].textLen > OutboxRecord::MAX_TEXT)
            return 0;
        len += RECORD_HEAD + records[i].textLen;
    }
    if (len > cap)
        return 0;
    memcpy(out, &MAGIC, 4);
    out[4] = VERSION;
    out[5] = count;
    size_t at = FILE_HEAD;
    for (uint8_t i = 0; i < count; i++) {
        memcpy(out + at, &records[i], RECORD_HEAD + records[i].textLen);
        at += RECORD_HEAD + records[i].textLen;
    }
    const uint32_t sum = checksum(out, at);
    memcpy(out + at, &sum, 4);
    return len;
}

// Returns the number of records read into `records`, or -1 when the file is damaged or not ours.
inline int decode(const uint8_t *in, size_t len, OutboxRecord *records, uint8_t maxRecords)
{
    if (len < FILE_HEAD + FILE_TAIL || memcmp(in, &MAGIC, 4) != 0 || in[4] != VERSION || in[5] > maxRecords)
        return -1;
    const size_t end = len - FILE_TAIL;
    const uint32_t sum = checksum(in, end);
    if (memcmp(in + end, &sum, 4) != 0)
        return -1;
    size_t at = FILE_HEAD;
    for (uint8_t i = 0; i < in[5]; i++) {
        OutboxRecord &r = records[i];
        memset(&r, 0, sizeof(r));
        if (end - at < RECORD_HEAD)
            return -1;
        memcpy(&r, in + at, RECORD_HEAD);
        at += RECORD_HEAD;
        if (r.textLen > OutboxRecord::MAX_TEXT || end - at < r.textLen)
            return -1;
        memcpy(r.text, in + at, r.textLen);
        at += r.textLen;
    }
    return at == end ? in[5] : -1;
}
} // namespace outboxfile

} // namespace meshboost
