#pragma once
// Receiver-local evidence. Kernel timestamps use wall time. Never subtract a
// wall timestamp from a monotonic deadline or log an address / packet body.
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/uio.h>

#define TALK_RX_LIMIT 4u
#define TALK_RX_BUDGET_US 8000u

typedef struct {
    uint64_t kernel_us, wall_us;
    uint32_t overflow;
    bool have_overflow;
} talk_stamp;

typedef struct {
    bool enabled, overflow_enabled;
    uint32_t last_overflow;
    uint64_t last_kernel, last_wall, last_mono;
    uint32_t samples, missing, jumps, drops, max_age_ms, max_kernel_gap_ms;
    uint32_t long_gaps, pre_socket, queued, mixed, unknown;
    uint32_t cb_max_us, yields, beat_late_ms, burst_span, burst_max;
} talk_rx;

static inline void talk_rx_enable(int fd, talk_rx *r) {
    int on = 1;
    r->enabled = setsockopt(fd, SOL_SOCKET, SO_TIMESTAMP, &on, sizeof on) == 0;
#ifdef SO_RXQ_OVFL
    r->overflow_enabled = setsockopt(fd, SOL_SOCKET, SO_RXQ_OVFL, &on, sizeof on) == 0;
#endif
}

static inline uint64_t talk_us(struct timeval tv) {
    if (tv.tv_sec < 0 || tv.tv_usec < 0 || tv.tv_usec >= 1000000) return 0;
    return (uint64_t)tv.tv_sec * 1000000u + (uint64_t)tv.tv_usec;
}

static inline ssize_t talk_recv(int fd, uint8_t *buf, size_t cap, talk_stamp *stamp) {
    union { struct cmsghdr align; unsigned char bytes[128]; } ctrl;
    struct iovec v = {buf, cap};
    struct msghdr msg = {.msg_iov=&v, .msg_iovlen=1, .msg_control=ctrl.bytes,
                         .msg_controllen=sizeof ctrl.bytes};
    ssize_t n = recvmsg(fd, &msg, MSG_DONTWAIT);
    if (n <= 0) return n;
    if (msg.msg_flags & MSG_TRUNC) return 1; // Discard before SRTP processing.
    struct timeval tv;
    if (!gettimeofday(&tv, NULL)) stamp->wall_us = talk_us(tv);
    if (msg.msg_flags & MSG_CTRUNC) return n;
    for (struct cmsghdr *h = CMSG_FIRSTHDR(&msg); h; h = CMSG_NXTHDR(&msg, h)) {
        if (h->cmsg_level != SOL_SOCKET) continue;
        if (h->cmsg_type == SCM_TIMESTAMP && h->cmsg_len >= CMSG_LEN(sizeof tv)) {
            memcpy(&tv, CMSG_DATA(h), sizeof tv);
            stamp->kernel_us = talk_us(tv);
        }
#ifdef SO_RXQ_OVFL
        if (h->cmsg_type == SO_RXQ_OVFL && h->cmsg_len >= CMSG_LEN(sizeof(uint32_t))) {
            memcpy(&stamp->overflow, CMSG_DATA(h), sizeof stamp->overflow);
            stamp->have_overflow = true;
        }
#endif
    }
    return n;
}

static inline void talk_observe(talk_rx *r, talk_stamp s, uint64_t mono) {
    if (s.have_overflow) {
        r->drops += s.overflow - r->last_overflow;
        r->last_overflow = s.overflow;
    }
    uint64_t dt = r->last_mono ? mono - r->last_mono : 0;
    bool gap = dt >= 400000;
    if (gap) r->long_gaps++;
    if (dt >= 12000) r->burst_span = 0;
    if (++r->burst_span > r->burst_max) r->burst_max = r->burst_span;

    bool valid = s.kernel_us && s.wall_us >= s.kernel_us;
    bool pair = valid && r->last_kernel && s.kernel_us >= r->last_kernel;
    if (pair) {
        int64_t clock_error = (int64_t)s.wall_us - (int64_t)r->last_wall - (int64_t)dt;
        if (clock_error < -10000 || clock_error > 10000) {
            r->jumps++;
            pair = false;
            valid = false;
        }
    }
    if (valid) {
        r->samples++;
        uint32_t age = (uint32_t)((s.wall_us - s.kernel_us) / 1000);
        if (age > r->max_age_ms) r->max_age_ms = age;
    } else r->missing++;
    if (pair) {
        uint64_t kd = s.kernel_us - r->last_kernel;
        if (kd/1000 > r->max_kernel_gap_ms) r->max_kernel_gap_ms = (uint32_t)(kd/1000);
        if (gap) {
            // Attribute only a dominant interval, not a specific driver or network.
            if (kd >= dt * 3/4) r->pre_socket++;
            else if (kd <= dt/4) r->queued++;
            else r->mixed++;
        }
    } else if (gap) r->unknown++;
    r->last_kernel = valid ? s.kernel_us : 0;
    r->last_wall = s.wall_us;
    r->last_mono = mono;
}
