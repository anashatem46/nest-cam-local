#ifndef NEST_RELAY_H
#define NEST_RELAY_H
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#define NAL_LIMIT 64
#define FRAME_LIMIT (192u * 1024)
#define PACKET_LIMIT 1412
#define AUTH_SPACE 64
typedef struct {
    uint8_t bytes[FRAME_LIMIT], sps[256], pps[256];
    uint32_t offsets[NAL_LIMIT+1], timestamp, ssrc;
    uint16_t expected, nsps, npps;
    unsigned count;
    uint8_t fragment;
    bool initialized, discard, idr;
    uint32_t generation;
} relay_source;

typedef struct {
    uint32_t ssrc, generation;
    uint16_t seq, mtu; /* plaintext RTP bytes, including 12-byte header */
    uint8_t pt;
    bool synced;
} relay_client;

typedef struct {
    uint32_t generation, timestamp, nal_off;
    unsigned nal_idx, last_nal;
    uint16_t mtu;
    uint8_t pt, stage; /* 0=done, 1=sps, 2=pps, 3=nals */
    bool recover, active;
} relay_emit_cursor;

/* Synchronously protect and enqueue without blocking. Return false on failure.
 * Buffer valid only during callback, with AUTH_SPACE bytes of tailroom. */
typedef bool (*relay_output)(void *, uint8_t *, size_t);
typedef enum { LOST=-1, MORE, READY } relay_result;
/* Zero initialize source on each new RTSP connection. On READY call
 * relay_emit (or relay_emit_begin + relay_emit_step until !=0) once per client
 * before the next relay_feed. */
relay_result relay_feed(relay_source *, const uint8_t *, size_t);
bool relay_emit(const relay_source *, relay_client *, relay_output, void *);
bool relay_emit_begin(const relay_source *, relay_client *, relay_emit_cursor *);
/* Emit up to max_packets RTP packets (0 = unlimited) from an active cursor.
 * Returns 1 when AU is complete (c->synced=true), 0 when more packets remain,
 * or -1 on output/state failure (c->synced=false, cursor cleared). */
int relay_emit_step(const relay_source *, relay_client *, relay_emit_cursor *,
                    relay_output, void *, unsigned max_packets, unsigned *emitted_out);
bool motion_parse(const char *, size_t, bool *);
#endif
