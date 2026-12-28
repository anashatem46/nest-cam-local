#include "relay.h"

static void copy_bytes(uint8_t *dst, const uint8_t *src, size_t n) {
    while (n--) *dst++ = *src++;
}

static uint32_t read32(const uint8_t *p) {
    return (uint32_t)p[0]<<24 | (uint32_t)p[1]<<16 | (uint32_t)p[2]<<8 | p[3];
}

static void write32(uint8_t *p, uint32_t x) {
    for (int i=3; i>=0; --i, x>>=8) p[i]=(uint8_t)x;
}

static relay_result lose(relay_source *s) {
    ++s->generation;
    s->discard=true;
    return LOST;
}

relay_result relay_feed(relay_source *s, const uint8_t *p, size_t n) {
    /* nest_rtsp interleaved video only. Never parse arbitrary extensions. */
    if (n<13 || n>PACKET_LIMIT || p[0]!=0x80 || (p[1]&127)!=96)
        return lose(s);
    uint16_t seq=(uint16_t)(p[2]<<8 | p[3]);
    uint32_t ts=read32(p+4), ssrc=read32(p+8);
    if (s->initialized && ssrc!=s->ssrc) return lose(s);
    bool gap=s->initialized && seq!=s->expected;
    s->expected=(uint16_t)(seq+1);
    if (!s->initialized || ts!=s->timestamp) {
        if (s->initialized && !s->discard) ++s->generation; /* missing marker */
        s->initialized=true;
        s->ssrc=ssrc;
        s->timestamp=ts;
        s->count=s->offsets[0]=s->fragment=0;
        s->discard=s->idr=false;
    }
    if (gap) return lose(s);
    if (s->discard) return MORE;
    bool marker=p[1]&128;
    n-=12;
    p+=12;
    uint8_t header=p[0], type=header&31;
    if (header&128) return lose(s);
    bool start=true, end=true;
    if (type==28) {
        if (n<3 || (p[1]&32)) return lose(s);
        start=p[1]&128;
        end=p[1]&64;
        if (start && end) return lose(s);
        type=p[1]&31;
        header=(header&224)|type;
        p+=2;
        n-=2;
    } else {
        ++p;
        --n;
    }
    if (!type || type>23 || (marker && !end)) return lose(s);
    if (start) {
        if (s->fragment || s->count==NAL_LIMIT || s->offsets[s->count]>=FRAME_LIMIT)
            return lose(s);
        uint32_t pos=s->offsets[s->count];
        s->bytes[pos]=header;
        s->offsets[++s->count]=pos+1;
        if (type==5) s->idr=true;
    } else if (s->fragment!=header) return lose(s);
    s->fragment=end ? 0 : header;
    uint32_t *pos=&s->offsets[s->count];
    if (n>FRAME_LIMIT-*pos) return lose(s);
    copy_bytes(s->bytes+*pos,p,n);
    *pos+=(uint32_t)n;
    if (!marker) return MORE;
    for (unsigned i=0;i<s->count;++i) {
        const uint8_t *nal=s->bytes+s->offsets[i];
        size_t len=s->offsets[i+1]-s->offsets[i];
        unsigned kind=*nal&31;
        if (kind!=7 && kind!=8) continue;
        if (len>sizeof s->sps || len<2) {
            s->nsps=s->npps=0;
            return lose(s);
        }
        copy_bytes(kind==7 ? s->sps : s->pps,nal,len);
        if (kind==7) s->nsps=(uint16_t)len;
        else s->npps=(uint16_t)len;
    }
    s->discard=true;
    return READY;
}

static void cursor_skip_nals(const relay_source *s, relay_emit_cursor *cur) {
    while (cur->stage == 3 && cur->nal_idx < cur->last_nal) {
        unsigned type = s->bytes[s->offsets[cur->nal_idx]] & 31;
        if (!cur->recover || (type != 7 && type != 8))
            break;
        ++cur->nal_idx;
        cur->nal_off = 0;
    }
}

static void cursor_advance_nal(const relay_source *s, relay_emit_cursor *cur) {
    cur->nal_off = 0;
    if (cur->stage == 1) {
        cur->stage = 2;
    } else if (cur->stage == 2) {
        cur->stage = 3;
        cur->nal_idx = 0;
        cursor_skip_nals(s, cur);
    } else if (cur->stage == 3) {
        ++cur->nal_idx;
        cursor_skip_nals(s, cur);
    }
}

bool relay_emit_begin(const relay_source *s, relay_client *c, relay_emit_cursor *cur) {
    if (!cur) return false;
    cur->generation = 0;
    cur->timestamp = 0;
    cur->nal_off = 0;
    cur->nal_idx = 0;
    cur->last_nal = 0;
    cur->mtu = 0;
    cur->pt = 0;
    cur->stage = 0;
    cur->recover = false;
    cur->active = false;
    if (!s || !c || c->mtu < 256 || c->mtu > PACKET_LIMIT || c->pt < 96 || c->pt > 127)
        return false;
    bool recover = !c->synced || c->generation != s->generation;
    c->synced = false;
    if (recover && (!s->idr || !s->nsps || !s->npps))
        return false;
    unsigned last = s->count;
    while (recover && last) {
        unsigned t = s->bytes[s->offsets[last - 1]] & 31;
        if (t != 7 && t != 8) break;
        --last;
    }
    cur->generation = s->generation;
    cur->timestamp = s->timestamp;
    cur->mtu = c->mtu;
    cur->pt = c->pt;
    cur->recover = recover;
    cur->last_nal = last;
    cur->nal_idx = 0;
    cur->nal_off = 0;
    cur->stage = recover ? 1 : 3;
    cur->active = true;
    if (cur->stage == 3)
        cursor_skip_nals(s, cur);
    return true;
}

int relay_emit_step(const relay_source *s, relay_client *c, relay_emit_cursor *cur,
                    relay_output out, void *arg, unsigned max_packets, unsigned *emitted_out) {
    if (emitted_out) *emitted_out = 0;
    if (!s || !c || !cur || !out)
        return -1;
    if (!cur->active)
        return 1;
    if (cur->generation != s->generation || cur->timestamp != s->timestamp) {
        cur->active = false;
        cur->stage = 0;
        c->synced = false;
        return -1;
    }

    unsigned emitted = 0;
    uint8_t buf[PACKET_LIMIT + AUTH_SPACE];
    buf[0] = 128;
    write32(buf + 4, cur->timestamp);
    write32(buf + 8, c->ssrc);

    for (;;) {
        if (cur->stage == 3)
            cursor_skip_nals(s, cur);
        if (cur->stage == 0 || (cur->stage == 3 && cur->nal_idx >= cur->last_nal)) {
            cur->stage = 0;
            cur->active = false;
            c->generation = s->generation;
            c->synced = true;
            if (emitted_out) *emitted_out = emitted;
            return 1;
        }
        if (max_packets > 0 && emitted >= max_packets) {
            if (emitted_out) *emitted_out = emitted;
            return 0;
        }

        const uint8_t *p;
        size_t n;
        bool marker;
        if (cur->stage == 1) {
            p = s->sps;
            n = s->nsps;
            marker = false;
        } else if (cur->stage == 2) {
            p = s->pps;
            n = s->npps;
            marker = false;
        } else {
            p = s->bytes + s->offsets[cur->nal_idx];
            n = s->offsets[cur->nal_idx + 1] - s->offsets[cur->nal_idx];
            marker = (cur->nal_idx + 1 == cur->last_nal);
        }

        bool split = n + 12u > cur->mtu;
        if (!split) {
            buf[1] = cur->pt | (marker ? 128 : 0);
            buf[2] = (uint8_t)(c->seq >> 8);
            buf[3] = (uint8_t)c->seq++;
            copy_bytes(buf + 12, p, n);
            if (!out(arg, buf, 12u + n)) {
                cur->active = false;
                cur->stage = 0;
                c->synced = false;
                if (emitted_out) *emitted_out = emitted;
                return -1;
            }
            ++emitted;
            cursor_advance_nal(s, cur);
        } else {
            if (cur->nal_off == 0)
                cur->nal_off = 1;
            bool first = (cur->nal_off == 1);
            size_t rem = n - cur->nal_off;
            size_t max_pay = (size_t)cur->mtu - 14u;
            size_t len = rem > max_pay ? max_pay : rem;
            bool last = (len == rem);
            uint8_t header = p[0];
            buf[1] = cur->pt | ((last && marker) ? 128 : 0);
            buf[2] = (uint8_t)(c->seq >> 8);
            buf[3] = (uint8_t)c->seq++;
            buf[12] = (header & 224) | 28;
            buf[13] = (header & 31) | (first ? 128 : 0) | (last ? 64 : 0);
            copy_bytes(buf + 14, p + cur->nal_off, len);
            if (!out(arg, buf, 14u + len)) {
                cur->active = false;
                cur->stage = 0;
                c->synced = false;
                if (emitted_out) *emitted_out = emitted;
                return -1;
            }
            ++emitted;
            cur->nal_off += (uint32_t)len;
            if (last)
                cursor_advance_nal(s, cur);
        }
    }
}

bool relay_emit(const relay_source *s, relay_client *c, relay_output out, void *arg) {
    relay_emit_cursor cur;
    if (!relay_emit_begin(s, c, &cur))
        return false;
    return relay_emit_step(s, c, &cur, out, arg, 0, NULL) == 1;
}

/* The producer publishes on transitions. Epoch is not a freshness signal. */
bool motion_parse(const char *p, size_t n, bool *active) {
    if (n<4 || n>19 || p[1]!=' ' || p[n-1]!='\n' ||
        (p[0]!='0' && p[0]!='1')) return false;
    for (size_t i=2;i<n-1;++i) if (p[i]<'0' || p[i]>'9') return false;
    *active=p[0]=='1';
    return true;
}
