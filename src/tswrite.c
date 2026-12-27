/*
 * Dependent-view TS repacketizer.
 *
 * Source packets are read one at a time from the clip extents.  Packets of
 * the selected PID are grouped from one PUSI to the next; packets of every
 * other PID keep their place. A group whose callback returns 0 keeps its TS
 * payload. A rewritten group keeps the original PES header, PTS/DTS,
 * TP_extra_header and adaptation fields where they fit, and renumbers the
 * continuity counter. Arrival timestamps are shifted when expansion would
 * otherwise make the output M2TS clock run backward.
 */
#include "tswrite.h"
#include "pf.h"

#include <limits.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#define TS_EXTRA   4
#define TS_HEADER  4
#define READ_CHUNK (1024u * 1024u)
#define ATC_MASK   UINT32_C(0x3fffffff)
#define ATC_HALF   UINT32_C(0x20000000)
/* Arrival distance of packets at 48 Mbit/s, the fastest a clip may run. */
#define ATC_MIN_STEP UINT32_C(846)

typedef struct {
    PfFile   f;
    uint64_t size;
    uint64_t off;
    uint8_t *buf;
    size_t   len;
    size_t   pos;
} TsReader;

typedef struct {
    uint8_t *data;
    size_t   n;
    size_t   cap;
} PktVec;

typedef struct {
    uint32_t last;
    uint32_t flags;             /* copy-permission bits of the last packet */
    int      have_last;
    const PfTsChunks *chunks;
    size_t   chunk;             /* chunk being written */
    uint64_t chunk_end;         /* its end in input packets */
    uint64_t chunk_start;       /* its start in output packets */
} AtcState;

static void set_err(char *err, size_t cap, const char *fmt, ...)
{
    if (!err || cap == 0)
        return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err, cap, fmt, ap);
    va_end(ap);
}

static void *xmalloc(size_t n)
{
    void *p = malloc(n ? n : 1);
    if (!p)
        pf_fatal("out of memory");
    return p;
}

static void *xrealloc(void *p, size_t n)
{
    void *q = realloc(p, n ? n : 1);
    if (!q)
        pf_fatal("out of memory");
    return q;
}

static int extent_compare(const void *a, const void *b)
{
    const PfExtent *x = (const PfExtent *)a;
    const PfExtent *y = (const PfExtent *)b;
    if (x->logical < y->logical)
        return -1;
    if (x->logical > y->logical)
        return 1;
    return 0;
}

/* ── source-packet reader ──────────────────────────────────────────── */

static int reader_open(TsReader *r, PfImage *img, const PfExtent *extents,
                       size_t count, uint64_t size, char *err, size_t errcap)
{
    memset(r, 0, sizeof(*r));
    if (count == 0) {
        set_err(err, errcap, "clip has no extents");
        return -1;
    }
    PfExtent *ext = (PfExtent *)xmalloc(count * sizeof(*ext));
    memcpy(ext, extents, count * sizeof(*ext));
    qsort(ext, count, sizeof(*ext), extent_compare);

    uint64_t end = ext[count - 1].logical + ext[count - 1].len;
    if (size == 0 || size > end)
        size = end;
    if (size % PF_TS_SRC_PACKET != 0) {
        free(ext);
        set_err(err, errcap, "clip size is not a multiple of %d",
                PF_TS_SRC_PACKET);
        return -1;
    }

    pf_file_set(&r->f, img, ext, (int)count, size);
    r->size = size;
    r->buf = (uint8_t *)xmalloc(READ_CHUNK);
    return 0;
}

static void reader_close(TsReader *r)
{
    free(r->f.ext);
    free(r->buf);
    memset(r, 0, sizeof(*r));
}

/* 1 packet, 0 end, -1 error. */
static int reader_next(TsReader *r, uint8_t *pkt, char *err, size_t errcap)
{
    if (r->pos + PF_TS_SRC_PACKET > r->len) {
        if (r->off >= r->size)
            return 0;
        uint64_t left = r->size - r->off;
        size_t n = left < READ_CHUNK ? (size_t)left : READ_CHUNK;
        n -= n % PF_TS_SRC_PACKET;
        if (n == 0)
            return 0;
        if (pf_file_read(&r->f, r->off, r->buf, n) != 0) {
            set_err(err, errcap, "cannot read the clip at byte %llu",
                    (unsigned long long)r->off);
            return -1;
        }
        r->off += n;
        r->len = n;
        r->pos = 0;
    }
    memcpy(pkt, r->buf + r->pos, PF_TS_SRC_PACKET);
    r->pos += PF_TS_SRC_PACKET;
    return 1;
}

/* ── packet helpers ────────────────────────────────────────────────── */

static uint16_t packet_pid(const uint8_t *pkt)
{
    const uint8_t *ts = pkt + TS_EXTRA;
    return (uint16_t)(((ts[1] & 0x1f) << 8) | ts[2]);
}

static int packet_pusi(const uint8_t *pkt)
{
    return (pkt[TS_EXTRA + 1] & 0x40) != 0;
}

static int packet_has_payload(const uint8_t *pkt)
{
    return ((pkt[TS_EXTRA + 3] >> 4) & 1) != 0;
}

/* Payload after the adaptation field.  Returns 0 when the packet has none. */
static size_t packet_payload(const uint8_t *pkt, const uint8_t **data)
{
    const uint8_t *ts = pkt + TS_EXTRA;
    unsigned afc = (ts[3] >> 4) & 3;
    size_t off;

    if (!(afc & 1))
        return 0;
    if (afc & 2) {
        if (5u + ts[4] > PF_TS_PACKET)
            return 0;
        off = 5u + ts[4];
    } else {
        off = TS_HEADER;
    }
    *data = ts + off;
    return PF_TS_PACKET - off;
}

static uint32_t read_u32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | p[3];
}

static void write_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static uint64_t read_timestamp(const uint8_t *p)
{
    return ((uint64_t)((p[0] >> 1) & 0x07) << 30) |
           ((uint64_t)p[1] << 22) |
           ((uint64_t)((p[2] >> 1) & 0x7f) << 15) |
           ((uint64_t)p[3] << 7) |
           ((uint64_t)(p[4] >> 1) & 0x7f);
}

typedef struct {
    int flags;
    uint64_t pts, dts;
} PesTime;

static int valid_timestamp(const uint8_t *p, unsigned prefix)
{
    return (p[0] >> 4) == prefix && (p[0] & 1) &&
           (p[2] & 1) && (p[4] & 1);
}

static int next_pes_time(TsReader *reader, uint16_t pid, PesTime *time,
                         char *err, size_t errcap)
{
    uint8_t pkt[PF_TS_SRC_PACKET], header[19];
    size_t have = 0, need = 9;
    int pending = 0;
    for (;;) {
        int rc = reader_next(reader, pkt, err, errcap);
        if (rc <= 0) {
            if (rc == 0 && pending) {
                set_err(err, errcap, "truncated PES header on PID 0x%04x", pid);
                return -1;
            }
            return rc;
        }
        const uint8_t *ts = pkt + TS_EXTRA;
        if (ts[0] != 0x47) {
            set_err(err, errcap, "invalid transport sync byte");
            return -1;
        }
        if ((((uint16_t)ts[1] & 0x1f) << 8 | ts[2]) != pid)
            continue;
        if ((ts[1] & 0x80) || (ts[3] & 0xc0)) {
            set_err(err, errcap, "damaged or scrambled PID 0x%04x", pid);
            return -1;
        }
        unsigned afc = (ts[3] >> 4) & 3;
        if (!afc) {
            set_err(err, errcap, "invalid adaptation control on PID 0x%04x", pid);
            return -1;
        }
        size_t off = TS_HEADER;
        if (afc & 2) {
            off += 1 + ts[4];
            if (off > PF_TS_PACKET) {
                set_err(err, errcap, "invalid adaptation field on PID 0x%04x", pid);
                return -1;
            }
        }
        if (!(afc & 1) || off == PF_TS_PACKET)
            continue;
        if (ts[1] & 0x40) {
            if (pending) {
                set_err(err, errcap, "incomplete PES header on PID 0x%04x", pid);
                return -1;
            }
            pending = 1;
            have = 0;
            need = 9;
        }
        if (!pending)
            continue;
        while (off < PF_TS_PACKET && have < need)
            header[have++] = ts[off++];
        if (have < need)
            continue;
        if (need == 9) {
            unsigned flags = (header[7] >> 6) & 3;
            if (header[0] || header[1] || header[2] != 1 ||
                (header[6] & 0xc0) != 0x80 || flags == 1 ||
                (flags == 2 && header[8] < 5) ||
                (flags == 3 && header[8] < 10)) {
                set_err(err, errcap, "invalid PES header on PID 0x%04x", pid);
                return -1;
            }
            need = flags == 3 ? 19 : flags == 2 ? 14 : 9;
            while (off < PF_TS_PACKET && have < need)
                header[have++] = ts[off++];
            if (have < need)
                continue;
        }
        time->flags = (header[7] >> 6) & 3;
        time->pts = time->dts = 0;
        if (time->flags >= 2) {
            if (!valid_timestamp(header + 9, time->flags == 3 ? 3 : 2) ||
                (time->flags == 3 && !valid_timestamp(header + 14, 1))) {
                set_err(err, errcap, "invalid PES timestamp on PID 0x%04x", pid);
                return -1;
            }
            time->pts = read_timestamp(header + 9);
            if (time->flags == 3)
                time->dts = read_timestamp(header + 14);
        }
        return 1;
    }
}

static int validate_comparison(PfImage *left, const PfExtent *left_ext,
                               size_t nleft, uint64_t left_size,
                               PfImage *right, const PfExtent *right_ext,
                               size_t nright, uint64_t right_size,
                               char *err, size_t errcap)
{
    if (!left || !right || !left_ext || !right_ext || !nleft || !nright ||
        nleft > INT_MAX || nright > INT_MAX || !left_size || !right_size) {
        set_err(err, errcap, "invalid PES comparison arguments");
        return -1;
    }
    const PfExtent *lists[] = {left_ext, right_ext};
    size_t counts[] = {nleft, nright};
    uint64_t sizes[] = {left_size, right_size};
    for (int i = 0; i < 2; i++) {
        uint64_t logical = 0;
        for (size_t j = 0; j < counts[i]; j++) {
            const PfExtent *e = &lists[i][j];
            if (e->logical != logical || !e->len || e->phys == UINT64_MAX ||
                e->len > UINT64_MAX - logical ||
                e->len > UINT64_MAX - e->phys) {
                set_err(err, errcap, "invalid PES comparison extents");
                return -1;
            }
            logical += e->len;
        }
        if (logical < sizes[i]) {
            set_err(err, errcap, "PES comparison extents are too short");
            return -1;
        }
    }
    return 0;
}

int pf_ts_compare_pes_times(PfImage *left, const PfExtent *left_ext,
                            size_t nleft, uint64_t left_size,
                            PfImage *right, const PfExtent *right_ext,
                            size_t nright, uint64_t right_size, uint16_t pid,
                            char *err, size_t errcap)
{
    if (validate_comparison(left, left_ext, nleft, left_size,
                            right, right_ext, nright, right_size, err, errcap))
        return -1;
    TsReader a, b;
    if (reader_open(&a, left, left_ext, nleft, left_size, err, errcap))
        return -1;
    if (reader_open(&b, right, right_ext, nright, right_size, err, errcap)) {
        reader_close(&a);
        return -1;
    }
    uint64_t count = 0, timed = 0;
    int result = -1;
    for (;;) {
        PesTime x, y;
        int ar = next_pes_time(&a, pid, &x, err, errcap);
        if (ar < 0) break;
        int br = next_pes_time(&b, pid, &y, err, errcap);
        if (br < 0) break;
        if (ar != br) {
            set_err(err, errcap, "PES count differs on PID 0x%04x", pid);
            break;
        }
        if (!ar) {
            if (!count || !timed)
                set_err(err, errcap, "PID 0x%04x has no timed PES", pid);
            else
                result = 0;
            break;
        }
        if (x.flags != y.flags || x.pts != y.pts || x.dts != y.dts) {
            set_err(err, errcap, "PES timestamp differs on PID 0x%04x at %llu",
                    pid, (unsigned long long)count);
            break;
        }
        count++;
        if (x.flags >= 2) timed++;
    }
    reader_close(&a);
    reader_close(&b);
    return result;
}

typedef struct {
    TsReader reader;
    uint8_t packet[PF_TS_SRC_PACKET];
    uint8_t header[9];
    size_t off, end, header_have, skip;
    uint64_t remaining;
    int active, unbounded, seen;
} PayloadReader;

static int next_payload(PayloadReader *r, uint16_t pid, const uint8_t **data,
                        size_t *length, char *err, size_t errcap)
{
    for (;;) {
        while (r->off < r->end) {
            if (!r->active) {
                r->off = r->end;
                break;
            }
            if (r->header_have < sizeof(r->header)) {
                r->header[r->header_have++] = r->packet[r->off++];
                if (r->header_have == sizeof(r->header)) {
                    unsigned pes_length = ((unsigned)r->header[4] << 8) | r->header[5];
                    unsigned hlen = r->header[8];
                    if (r->header[0] || r->header[1] || r->header[2] != 1 ||
                        (r->header[6] & 0xc0) != 0x80 ||
                        (pes_length && pes_length < 3 + hlen)) {
                        set_err(err, errcap, "invalid PES payload header on PID 0x%04x", pid);
                        return -1;
                    }
                    r->skip = hlen;
                    r->unbounded = pes_length == 0;
                    r->remaining = r->unbounded ? 0 : pes_length - 3 - hlen;
                }
                continue;
            }
            if (r->skip) {
                size_t skip = r->skip < r->end - r->off ? r->skip : r->end - r->off;
                r->skip -= skip;
                r->off += skip;
                continue;
            }
            if (!r->unbounded && !r->remaining) {
                r->off = r->end;
                break;
            }
            size_t n = r->end - r->off;
            if (!r->unbounded && r->remaining < n)
                n = (size_t)r->remaining;
            *data = r->packet + r->off;
            *length = n;
            r->off += n;
            if (!r->unbounded)
                r->remaining -= n;
            return 1;
        }
        int rc = reader_next(&r->reader, r->packet, err, errcap);
        if (rc <= 0) {
            if (!rc && r->active &&
                (r->header_have < sizeof(r->header) || r->skip ||
                 (!r->unbounded && r->remaining))) {
                set_err(err, errcap, "truncated PES payload on PID 0x%04x", pid);
                return -1;
            }
            return rc;
        }
        const uint8_t *ts = r->packet + TS_EXTRA;
        if (ts[0] != 0x47) {
            set_err(err, errcap, "invalid transport sync byte");
            return -1;
        }
        if (packet_pid(r->packet) != pid)
            continue;
        unsigned afc = (ts[3] >> 4) & 3;
        if ((ts[1] & 0x80) || (ts[3] & 0xc0) || !afc) {
            set_err(err, errcap, "invalid or scrambled packet on PID 0x%04x", pid);
            return -1;
        }
        size_t off = TS_HEADER;
        if (afc & 2) {
            off += 1 + ts[4];
            if (off > PF_TS_PACKET) {
                set_err(err, errcap, "invalid adaptation field on PID 0x%04x", pid);
                return -1;
            }
        }
        if (!(afc & 1) || off == PF_TS_PACKET)
            continue;
        if (packet_pusi(r->packet)) {
            if (r->active && (r->header_have < sizeof(r->header) || r->skip ||
                              (!r->unbounded && r->remaining))) {
                set_err(err, errcap, "incomplete PES payload on PID 0x%04x", pid);
                return -1;
            }
            r->active = r->seen = 1;
            r->header_have = r->skip = 0;
            r->unbounded = 0;
            r->remaining = 0;
        }
        r->off = TS_EXTRA + off;
        r->end = PF_TS_SRC_PACKET;
    }
}

int pf_ts_compare_pes_payload(PfImage *left, const PfExtent *left_ext,
                              size_t nleft, uint64_t left_size,
                              PfImage *right, const PfExtent *right_ext,
                              size_t nright, uint64_t right_size, uint16_t pid,
                              char *err, size_t errcap)
{
    if (validate_comparison(left, left_ext, nleft, left_size,
                            right, right_ext, nright, right_size, err, errcap))
        return -1;
    PayloadReader a = {0}, b = {0};
    if (reader_open(&a.reader, left, left_ext, nleft, left_size, err, errcap))
        return -1;
    if (reader_open(&b.reader, right, right_ext, nright, right_size, err, errcap)) {
        reader_close(&a.reader);
        return -1;
    }
    const uint8_t *x = NULL, *y = NULL;
    size_t nx = 0, ny = 0;
    uint64_t offset = 0;
    int result = -1;
    for (;;) {
        int ar = nx ? 1 : next_payload(&a, pid, &x, &nx, err, errcap);
        if (ar < 0) break;
        int br = ny ? 1 : next_payload(&b, pid, &y, &ny, err, errcap);
        if (br < 0) break;
        if (!ar || !br) {
            if (ar != br || !a.seen || !b.seen || !offset)
                set_err(err, errcap, "PES payload length differs or is empty on PID 0x%04x", pid);
            else
                result = 0;
            break;
        }
        size_t n = nx < ny ? nx : ny;
        if (memcmp(x, y, n)) {
            set_err(err, errcap, "PES payload differs on PID 0x%04x at %llu",
                    pid, (unsigned long long)offset);
            break;
        }
        x += n; y += n; nx -= n; ny -= n; offset += n;
    }
    reader_close(&a.reader);
    reader_close(&b.reader);
    return result;
}

/* ── packet vectors ────────────────────────────────────────────────── */

static void vec_push(PktVec *v, const uint8_t *pkt)
{
    if (v->n == v->cap) {
        v->cap = v->cap ? v->cap * 2 : 512;
        v->data = (uint8_t *)xrealloc(v->data,
                                      v->cap * PF_TS_SRC_PACKET);
    }
    memcpy(v->data + v->n * PF_TS_SRC_PACKET, pkt, PF_TS_SRC_PACKET);
    v->n++;
}

static void vec_free(PktVec *v)
{
    free(v->data);
    memset(v, 0, sizeof(*v));
}

/* Carry packet expansion forward instead of reusing arrival times already passed. */
static void atc_adjust(AtcState *state, uint8_t *pkt)
{
    uint32_t header = read_u32(pkt);
    uint32_t raw = header & ATC_MASK;
    uint8_t *ts = pkt + TS_EXTRA;
    unsigned afc = (ts[3] >> 4) & 3;

    if ((afc & 2) && ts[4] >= 1 && (ts[5] & 0x80))
        state->have_last = 0;

    /* A packet keeps its arrival time.  Only when added packets still occupy
     * that time does it follow them at the highest rate, until the stream has
     * caught up; the delay never carries on through the clip. */
    uint32_t atc = raw;
    if (state->have_last) {
        uint32_t delta = (raw - state->last) & ATC_MASK;
        if (delta < ATC_MIN_STEP || delta >= ATC_HALF)
            atc = (state->last + ATC_MIN_STEP) & ATC_MASK;
    }
    /* A clock reference states its own arrival time, so it moves along. */
    if (atc != raw && (afc & 2) && ts[4] >= 7 && (ts[5] & 0x10)) {
        const uint64_t wrap = (UINT64_C(1) << 33) * 300;
        uint64_t base = ((uint64_t)read_u32(ts + 6) << 1) | (ts[10] >> 7);
        uint64_t pcr = base * 300 + (((ts[10] & 1u) << 8) | ts[11]);
        pcr = (pcr + ((atc - raw) & ATC_MASK)) % wrap;
        base = pcr / 300;
        unsigned extension = (unsigned)(pcr % 300);
        write_u32(ts + 6, (uint32_t)(base >> 1));
        ts[10] = (uint8_t)(((base & 1) << 7) | 0x7e | (extension >> 8));
        ts[11] = (uint8_t)extension;
    }
    state->last = atc;
    state->flags = header & ~ATC_MASK;
    state->have_last = 1;
    write_u32(pkt, state->flags | atc);
}

static int writer_put(FILE *out, const uint8_t *pkt, AtcState *atc,
                      PfTsStats *stats, char *err, size_t errcap)
{
    uint8_t adjusted[PF_TS_SRC_PACKET];
    memcpy(adjusted, pkt, sizeof(adjusted));
    atc_adjust(atc, adjusted);
    if (fwrite(adjusted, 1, sizeof(adjusted), out) != sizeof(adjusted)) {
        set_err(err, errcap, "cannot write the repacketized clip");
        return -1;
    }
    stats->packets_out++;
    return 0;
}

/* ── PES parsing ───────────────────────────────────────────────────── */

typedef struct {
    const uint8_t **targets;
    size_t          ntargets;
    uint8_t        *header;
    size_t          header_len;
    uint8_t        *elementary;
    size_t          elementary_len;
    int             has_pts;
    int             has_dts;
    uint64_t        pts;
    uint64_t        dts;
} ParsedPes;

static void parsed_free(ParsedPes *p)
{
    free(p->targets);
    free(p->header);
    free(p->elementary);
    memset(p, 0, sizeof(*p));
}

/* Build a contiguous PES header and payload from the target packets in one
 * group.  Returns 1 when the group holds a PES, 0 when it does not. */
static int parse_group(const PktVec *group, uint16_t pid, ParsedPes *p,
                       char *err, size_t errcap)
{
    memset(p, 0, sizeof(*p));
    const uint8_t *head = group->data;
    if (group->n == 0 || packet_pid(head) != pid || !packet_pusi(head) ||
        !packet_has_payload(head))
        return 0;

    size_t ntargets = 0;
    for (size_t i = 0; i < group->n; i++) {
        const uint8_t *pkt = group->data + i * PF_TS_SRC_PACKET;
        if (packet_pid(pkt) == pid && packet_has_payload(pkt))
            ntargets++;
    }
    if (ntargets == 0)
        return 0;

    const uint8_t **targets = (const uint8_t **)xmalloc(
        ntargets * sizeof(*targets));
    size_t t = 0, total = 0;
    for (size_t i = 0; i < group->n; i++) {
        const uint8_t *pkt = group->data + i * PF_TS_SRC_PACKET;
        if (packet_pid(pkt) != pid || !packet_has_payload(pkt))
            continue;
        targets[t++] = pkt;
        const uint8_t *data;
        total += packet_payload(pkt, &data);
    }

    const uint8_t *first;
    size_t first_len = packet_payload(targets[0], &first);
    if (first_len < 9 || first[0] != 0 || first[1] != 0 || first[2] != 1) {
        free(targets);
        return 0;
    }
    size_t hlen = 9u + first[8];
    if (hlen > total) {
        free(targets);
        return 0;
    }

    uint8_t *header = (uint8_t *)xmalloc(hlen);
    uint8_t *elem = (uint8_t *)xmalloc(total - hlen + 1);
    size_t hcopy = 0, ecopy = 0;
    for (size_t i = 0; i < ntargets; i++) {
        const uint8_t *data;
        size_t len = packet_payload(targets[i], &data);
        if (hcopy < hlen) {
            size_t take = hlen - hcopy;
            if (take > len)
                take = len;
            memcpy(header + hcopy, data, take);
            hcopy += take;
            data += take;
            len -= take;
        }
        if (len) {
            memcpy(elem + ecopy, data, len);
            ecopy += len;
        }
    }
    if (hcopy != hlen || ecopy != total - hlen) {
        free(targets);
        free(header);
        free(elem);
        set_err(err, errcap, "cannot assemble a PES from the clip");
        return -1;
    }

    unsigned flags = (header[7] >> 6) & 3;
    if (flags != 0 && hlen >= 14)
        p->pts = read_timestamp(header + 9), p->has_pts = 1;
    if (flags == 3 && hlen >= 19)
        p->dts = read_timestamp(header + 14), p->has_dts = 1;

    p->targets = targets;
    p->ntargets = ntargets;
    p->header = header;
    p->header_len = hlen;
    p->elementary = elem;
    p->elementary_len = total - hlen;
    return 1;
}

/* ── packet construction ───────────────────────────────────────────── */

typedef struct {
    uint8_t  *data;
    size_t    n;
    size_t    cap;
} OutVec;

static void out_push(OutVec *v, const uint8_t *pkt)
{
    if (v->n == v->cap) {
        v->cap = v->cap ? v->cap * 2 : 512;
        v->data = (uint8_t *)xrealloc(v->data,
                                      v->cap * PF_TS_SRC_PACKET);
    }
    memcpy(v->data + v->n * PF_TS_SRC_PACKET, pkt, PF_TS_SRC_PACKET);
    v->n++;
}

/* True when a packet's adaptation field holds more than padding. */
static int has_adaptation_data(const uint8_t *pkt)
{
    const uint8_t *ts = pkt + TS_EXTRA;
    return (ts[3] & 0x20) && ts[4] > 0 && ts[5] != 0;
}

static void adaptation_payload(uint8_t *pkt, const uint8_t *orig,
                               size_t take, uint8_t *afc_out)
{
    const uint8_t *ts = orig ? orig + TS_EXTRA : NULL;
    const uint8_t *orig_data = NULL;

    if (ts && has_adaptation_data(orig)) {
        orig_data = ts + 5;
    }

    unsigned afc;
    size_t af_len;
    if (take == 184) {
        afc = 1;
        af_len = 0;
    } else {
        afc = 3;
        af_len = 183 - take;
    }

    uint8_t *out_ts = pkt + TS_EXTRA;
    if (afc & 2) {
        out_ts[4] = (uint8_t)af_len;
        uint8_t *ad = out_ts + 5;
        if (orig_data && ts[4] > 0) {
            size_t copy = ts[4];
            if (copy > af_len)
                copy = af_len;
            memcpy(ad, orig_data, copy);
            if (copy < af_len)
                memset(ad + copy, 0xff, af_len - copy);
        } else if (af_len) {
            ad[0] = 0;
            memset(ad + 1, 0xff, af_len - 1);
        }
    }
    *afc_out = afc;
}

/* Rebuild the target packets for one PES.  Stream bytes first..end get packets
 * of their own with transport_priority set; the packet before each limit is
 * padded.  Without such a range (end is 0) the original bits are kept. */
static void build_pes(ParsedPes *p, uint16_t pid, const uint8_t *stream,
                      size_t stream_len, size_t first, size_t end,
                      uint8_t *cc_next, OutVec *out)
{
    size_t pos = 0, oi = 0;
    int have_atc = 0;
    uint32_t last_atc = 0, last_flags = 0;

    do {
        uint8_t pkt[PF_TS_SRC_PACKET];
        const uint8_t *orig = oi < p->ntargets ? p->targets[oi] : NULL;
        memset(pkt, 0, sizeof(pkt));

        if (orig) {
            memcpy(pkt, orig, TS_EXTRA);
            last_atc = read_u32(orig) & ATC_MASK;
            last_flags = read_u32(orig) & ~ATC_MASK;
            have_atc = 1;
        } else if (have_atc) {
            last_atc = (last_atc + ATC_MIN_STEP) & ATC_MASK;
            write_u32(pkt, last_flags | last_atc);
        }

        size_t remain = stream_len - pos;
        size_t cap = 184;
        if (orig && has_adaptation_data(orig))
            cap = 184u - (1u + orig[TS_EXTRA + 4]);
        size_t take = remain < cap ? remain : cap;
        int priority = pos >= first && pos < end;
        size_t limit = pos < first ? first : end;
        if (pos < limit && take > limit - pos)
            take = limit - pos;
        uint8_t afc = 0;
        adaptation_payload(pkt, orig, take, &afc);

        uint8_t *ts = pkt + TS_EXTRA;
        ts[0] = 0x47;
        uint8_t b1 = orig ? (orig[TS_EXTRA + 1] & 0xa0) : 0;
        if (end)
            b1 = (uint8_t)((b1 & 0x80) | (priority ? 0x20 : 0));
        ts[1] = (uint8_t)(b1 | ((pid >> 8) & 0x1f) |
                          (pos == 0 ? 0x40 : 0));
        ts[2] = (uint8_t)(pid & 0xff);
        uint8_t scr = orig ? (orig[TS_EXTRA + 3] & 0xc0) : 0;
        ts[3] = (uint8_t)(scr | (afc << 4) | *cc_next);
        *cc_next = (uint8_t)((*cc_next + 1) & 0x0f);

        size_t off = TS_HEADER;
        if (afc & 2)
            off += 1u + ts[4];
        memcpy(ts + off, stream + pos, take);
        pos += take;
        oi++;
        out_push(out, pkt);
    } while (pos < stream_len);
}

/* ── group output ──────────────────────────────────────────────────── */

/* True when the input packet starts the next chunk. */
static int at_chunk_end(const AtcState *atc, uint64_t input_packet)
{
    return atc->chunks && atc->chunk + 1 < atc->chunks->n &&
           input_packet == atc->chunk_end;
}

/* Fill and close the current chunk when input_packet starts the next one. */
static int chunk_step(FILE *out, AtcState *atc, uint64_t input_packet,
                      PfTsStats *stats, char *err, size_t errcap)
{
    if (!at_chunk_end(atc, input_packet))
        return 0;
    while (stats->packets_out % 32) {
        uint8_t null[PF_TS_SRC_PACKET];
        memset(null, 0xff, sizeof(null));
        write_u32(null, atc->flags | atc->last);
        null[4] = 0x47;
        null[5] = 0x1f;
        null[7] = 0x10;
        if (writer_put(out, null, atc, stats, err, errcap) != 0)
            return -1;
    }
    uint64_t len = stats->packets_out - atc->chunk_start;
    if (len > UINT32_MAX) {
        set_err(err, errcap, "a rebuilt chunk is too large");
        return -1;
    }
    atc->chunks->new_len[atc->chunk++] = (uint32_t)len;
    atc->chunk_start = stats->packets_out;
    atc->chunk_end += atc->chunks->old_len[atc->chunk];
    return 0;
}

static int write_group_unchanged(FILE *out, const PktVec *group, uint16_t pid,
                                 uint8_t *cc_next, int *cc_known,
                                 AtcState *atc, PfTsStats *stats, char *err,
                                 size_t errcap, uint64_t packet_index)
{
    for (size_t i = 0; i < group->n; i++) {
        if (chunk_step(out, atc, packet_index + i, stats, err, errcap) != 0)
            return -1;
        const uint8_t *pkt = group->data + i * PF_TS_SRC_PACKET;
        if (packet_pid(pkt) == pid) {
            uint8_t copy[PF_TS_SRC_PACKET];
            memcpy(copy, pkt, sizeof(copy));
            unsigned afc = (copy[TS_EXTRA + 3] >> 4) & 3;
            uint8_t cc = copy[TS_EXTRA + 3] & 0x0f;
            if (afc & 1) {
                if (!*cc_known) {
                    *cc_next = cc;
                    *cc_known = 1;
                }
                copy[TS_EXTRA + 3] = (uint8_t)((copy[TS_EXTRA + 3] & 0xf0) |
                                               *cc_next);
                *cc_next = (uint8_t)((*cc_next + 1) & 0x0f);
            } else if (*cc_known) {
                copy[TS_EXTRA + 3] =
                    (uint8_t)((copy[TS_EXTRA + 3] & 0xf0) |
                              ((*cc_next + 15) & 0x0f));
            }
            if (writer_put(out, copy, atc, stats, err, errcap) != 0)
                return -1;
        } else {
            if (writer_put(out, pkt, atc, stats, err, errcap) != 0)
                return -1;
        }
    }
    return 0;
}

static int write_group_changed(FILE *out, const PktVec *group, uint16_t pid,
                               ParsedPes *p, const uint8_t *elem, size_t elen,
                               PfTsRange range,
                               uint8_t *cc_next, int *cc_known,
                               AtcState *atc, PfTsStats *stats, char *err,
                               size_t errcap, uint64_t packet_index)
{
    if (!*cc_known) {
        const uint8_t *ts = p->targets[0] + TS_EXTRA;
        *cc_next = ts[3] & 0x0f;
        *cc_known = 1;
    }

    uint8_t *header = (uint8_t *)xmalloc(p->header_len);
    memcpy(header, p->header, p->header_len);
    unsigned old_len = ((unsigned)header[4] << 8) | header[5];
    if (old_len) {
        uint64_t len = (uint64_t)p->header_len - 6 + elen;
        if (len > 0xffff) {
            header[4] = 0;
            header[5] = 0;
        } else {
            header[4] = (uint8_t)(len >> 8);
            header[5] = (uint8_t)len;
        }
    }

    size_t stream_len = p->header_len + elen;
    uint8_t *stream = (uint8_t *)xmalloc(stream_len);
    memcpy(stream, header, p->header_len);
    if (elen)
        memcpy(stream + p->header_len, elem, elen);
    free(header);

    OutVec built;
    memset(&built, 0, sizeof(built));
    size_t first = range.start ? p->header_len + range.start : 0;
    size_t end = range.len ? p->header_len + range.start + range.len : 0;
    build_pes(p, pid, stream, stream_len, end ? first : 0, end, cc_next,
              &built);
    free(stream);

    size_t last_target = 0, ntargets = 0;
    int have_target = 0;
    for (size_t i = 0; i < group->n; i++) {
        const uint8_t *pkt = group->data + i * PF_TS_SRC_PACKET;
        if (packet_pid(pkt) == pid && packet_has_payload(pkt)) {
            last_target = i;
            ntargets++;
            have_target = 1;
        }
    }

    size_t next = 0;
    size_t extra = built.n > ntargets ? built.n - ntargets : 0;
    int emitted = 0;
    for (size_t i = 0; i < group->n; i++) {
        /* A PES that runs across a chunk end grows before that end, so its
         * remaining bytes stay in the next chunk. */
        if (at_chunk_end(atc, packet_index + i) && next && i <= last_target)
            for (; extra; extra--, next++)
                if (writer_put(out, built.data + next * PF_TS_SRC_PACKET,
                               atc, stats, err, errcap) != 0) {
                    free(built.data);
                    return -1;
                }
        if (chunk_step(out, atc, packet_index + i, stats, err, errcap) != 0) {
            free(built.data);
            return -1;
        }
        const uint8_t *pkt = group->data + i * PF_TS_SRC_PACKET;
        if (packet_pid(pkt) == pid && packet_has_payload(pkt)) {
            if (next < built.n) {
                if (writer_put(out, built.data + next * PF_TS_SRC_PACKET,
                               atc, stats, err, errcap) != 0) {
                    free(built.data);
                    return -1;
                }
                emitted = 1;
            }
            next++;
            if (have_target && i == last_target) {
                while (next < built.n) {
                    if (writer_put(out, built.data + next * PF_TS_SRC_PACKET,
                                   atc, stats, err, errcap) != 0) {
                        free(built.data);
                        return -1;
                    }
                    next++;
                    emitted = 1;
                }
            }
        } else if (packet_pid(pkt) == pid) {
            uint8_t copy[PF_TS_SRC_PACKET];
            memcpy(copy, pkt, sizeof(copy));
            if (*cc_known)
                copy[TS_EXTRA + 3] =
                    (uint8_t)((copy[TS_EXTRA + 3] & 0xf0) |
                              ((*cc_next + 15) & 0x0f));
            if (writer_put(out, copy, atc, stats, err, errcap) != 0) {
                free(built.data);
                return -1;
            }
        } else if (writer_put(out, pkt, atc, stats, err, errcap) != 0) {
            free(built.data);
            return -1;
        }
    }
    free(built.data);
    return emitted ? 0 : -1;
}

static int finish_group(FILE *out, const PktVec *group, uint16_t pid,
                        PfTsTransform transform, void *ctx, uint8_t *cc_next,
                        int *cc_known, AtcState *atc, PfTsStats *stats,
                        char *err, size_t errcap, uint64_t packet_index,
                        PfTsPositionMap position_map, void *position_ctx)
{
    if (position_map)
        position_map(packet_index, stats->packets_out, position_ctx);

    ParsedPes pes;
    int parsed = parse_group(group, pid, &pes, err, errcap);
    if (parsed < 0)
        return -1;
    if (parsed == 0)
        return write_group_unchanged(out, group, pid, cc_next, cc_known,
                                     atc, stats, err, errcap, packet_index);

    stats->pes_seen++;
    uint8_t *new_elem = NULL;
    size_t new_len = 0;
    PfTsRange range = {0, 0};
    int changed = transform ? transform(&(PfTsPes){
        .pid = pid,
        .elementary = pes.elementary,
        .elementary_len = pes.elementary_len,
        .packet_index = packet_index,
        .has_pts = pes.has_pts,
        .has_dts = pes.has_dts,
        .pts = pes.pts,
        .dts = pes.dts,
        .priority = &range,
    }, &new_elem, &new_len, ctx) : 0;

    int rc;
    if (changed < 0) {
        set_err(err, errcap, "PES transform failed");
        rc = -1;
    } else if (changed == 0) {
        free(new_elem);
        rc = write_group_unchanged(out, group, pid, cc_next, cc_known,
                                   atc, stats, err, errcap, packet_index);
    } else {
        stats->pes_changed++;
        rc = write_group_changed(out, group, pid, &pes, new_elem, new_len,
                                 range, cc_next, cc_known, atc, stats, err, errcap,
                                 packet_index);
        free(new_elem);
    }
    parsed_free(&pes);
    return rc;
}

/* ── public entry point ────────────────────────────────────────────── */

int pf_ts_repacketize(PfImage *img, const PfExtent *extents, size_t count,
                      uint64_t size, uint16_t pid, FILE *out,
                      PfTsTransform transform, void *ctx,
                      PfTsPositionMap position_map, void *position_ctx,
                      const PfTsChunks *chunks,
                      PfTsStats *stats, char *err, size_t errcap)
{
    if (!img || !out || pid > 0x1fff) {
        set_err(err, errcap, "invalid repacketizer arguments");
        return -1;
    }
    if (err && errcap)
        err[0] = '\0';

    TsReader reader;
    if (reader_open(&reader, img, extents, count, size, err, errcap) != 0)
        return -1;

    PfTsStats local;
    if (!stats)
        stats = &local;
    memset(stats, 0, sizeof(*stats));

    PktVec group;
    memset(&group, 0, sizeof(group));
    int started = 0;
    int cc_known = 0;
    uint8_t cc_next = 0;
    int rc = 0;
    uint64_t index = 0;
    uint64_t group_start = 0;
    AtcState atc;
    memset(&atc, 0, sizeof(atc));
    if (chunks && chunks->n) {
        atc.chunks = chunks;
        atc.chunk_end = chunks->old_len[0];
    }

    for (;;) {
        uint8_t pkt[PF_TS_SRC_PACKET];
        int r = reader_next(&reader, pkt, err, errcap);
        if (r < 0) {
            rc = -1;
            break;
        }
        if (r == 0)
            break;
        stats->packets_in++;

        if (!started) {
            if (packet_pid(pkt) == pid && packet_pusi(pkt)) {
                started = 1;
                group_start = index;
                vec_push(&group, pkt);
            } else if (chunk_step(out, &atc, index, stats, err,
                                  errcap) != 0 ||
                       writer_put(out, pkt, &atc, stats, err, errcap) != 0) {
                rc = -1;
                break;
            }
        } else if (packet_pid(pkt) == pid && packet_pusi(pkt)) {
            if (finish_group(out, &group, pid, transform, ctx, &cc_next,
                             &cc_known, &atc, stats, err, errcap, group_start,
                             position_map, position_ctx) != 0) {
                rc = -1;
                break;
            }
            group.n = 0;
            group_start = index;
            vec_push(&group, pkt);
        } else {
            vec_push(&group, pkt);
        }
        index++;
    }

    if (rc == 0 && started &&
        finish_group(out, &group, pid, transform, ctx, &cc_next, &cc_known,
                     &atc, stats, err, errcap, group_start, position_map,
                     position_ctx) != 0)
        rc = -1;

    vec_free(&group);
    reader_close(&reader);
    if (rc == 0 && atc.chunks && atc.chunk + 1 != chunks->n) {
        set_err(err, errcap, "the chunk table does not match the clip");
        rc = -1;
    }
    if (rc == 0 && fflush(out) != 0) {
        set_err(err, errcap, "cannot flush the repacketized clip");
        rc = -1;
    }
    return rc;
}

/* ── SSIF interleave ───────────────────────────────────────────────── */

static uint64_t extents_total(const PfExtent *ext, size_t count)
{
    uint64_t total = 0;

    for (size_t i = 0; i < count; i++)
        total += ext[i].len;
    return total;
}

static uint16_t source_pid(const uint8_t *pkt)
{
    return (uint16_t)(((pkt[5] & 0x1f) << 8) | pkt[6]);
}

void pf_ssif_plan_free(PfSsifPlan *plan)
{
    if (!plan)
        return;
    free(plan->chunks);
    memset(plan, 0, sizeof(*plan));
}

int pf_ssif_plan_build(const uint32_t *base_packets, size_t nbase,
                       const uint32_t *dependent_packets, size_t ndependent,
                       char first, PfSsifPlan *out, char *err, size_t errcap)
{
    uint64_t *base_off, *dep_off;
    size_t paired, extra, count, at = 0;
    uint64_t base_bytes = 0, dep_bytes = 0;

    if (!out) {
        set_err(err, errcap, "missing SSIF plan");
        return -1;
    }
    memset(out, 0, sizeof(*out));

    if (!base_packets || !dependent_packets || nbase == 0 || ndependent == 0) {
        set_err(err, errcap, "empty CLPI interleaving table");
        return -1;
    }
    if (first != 'B' && first != 'D') {
        set_err(err, errcap, "invalid SSIF chunk order");
        return -1;
    }
    if (nbase != ndependent && nbase != 1 && ndependent != 1) {
        set_err(err, errcap, "unsupported CLPI tables (%zu base, %zu "
                             "dependent chunks)", nbase, ndependent);
        return -1;
    }

    paired = nbase < ndependent ? nbase : ndependent;
    extra = nbase == ndependent ? 0
                                : (nbase > ndependent ? nbase : ndependent) - 1;
    count = paired * 2 + extra;

    base_off = (uint64_t *)xmalloc(nbase * sizeof(*base_off));
    dep_off = (uint64_t *)xmalloc(ndependent * sizeof(*dep_off));
    for (size_t i = 0; i < nbase; i++) {
        if (base_packets[i] == 0) {
            set_err(err, errcap, "zero-length base chunk");
            free(base_off);
            free(dep_off);
            return -1;
        }
        base_off[i] = base_bytes;
        base_bytes += (uint64_t)base_packets[i] * PF_TS_SRC_PACKET;
    }
    for (size_t i = 0; i < ndependent; i++) {
        if (dependent_packets[i] == 0) {
            set_err(err, errcap, "zero-length dependent chunk");
            free(base_off);
            free(dep_off);
            return -1;
        }
        dep_off[i] = dep_bytes;
        dep_bytes += (uint64_t)dependent_packets[i] * PF_TS_SRC_PACKET;
    }

    out->chunks = (PfSsifChunk *)xmalloc(count * sizeof(*out->chunks));
    out->count = count;
    out->base_bytes = base_bytes;
    out->dependent_bytes = dep_bytes;
    out->first = first;

    char other = first == 'B' ? 'D' : 'B';
    for (size_t i = 0; i < paired; i++) {
        char order[2] = { first, other };
        for (int k = 0; k < 2; k++) {
            PfSsifChunk *c = &out->chunks[at++];
            c->view = order[k];
            c->index = (uint32_t)i;
            if (c->view == 'B') {
                c->offset = base_off[i];
                c->bytes = (uint64_t)base_packets[i] * PF_TS_SRC_PACKET;
            } else {
                c->offset = dep_off[i];
                c->bytes = (uint64_t)dependent_packets[i] * PF_TS_SRC_PACKET;
            }
        }
    }
    if (extra) {
        char only = nbase > ndependent ? 'B' : 'D';
        size_t total = only == 'B' ? nbase : ndependent;
        for (size_t i = 1; i < total; i++) {
            PfSsifChunk *c = &out->chunks[at++];
            c->view = only;
            c->index = (uint32_t)i;
            if (only == 'B') {
                c->offset = base_off[i];
                c->bytes = (uint64_t)base_packets[i] * PF_TS_SRC_PACKET;
            } else {
                c->offset = dep_off[i];
                c->bytes = (uint64_t)dependent_packets[i] * PF_TS_SRC_PACKET;
            }
        }
    }

    free(base_off);
    free(dep_off);
    return 0;
}

#define SSIF_PROBE_PACKETS 32

static size_t read_probe(PfImage *img, const PfExtent *ext, size_t count,
                         uint8_t *buf, char *err, size_t errcap,
                         const char *which)
{
    PfFile file;
    uint64_t size = extents_total(ext, count);
    size_t len = size < SSIF_PROBE_PACKETS * PF_TS_SRC_PACKET
                     ? (size_t)size
                     : SSIF_PROBE_PACKETS * PF_TS_SRC_PACKET;

    pf_file_set(&file, img, (PfExtent *)ext, (int)count, size);
    if (pf_file_read(&file, 0, buf, len) != 0) {
        set_err(err, errcap, "cannot read the first %s packets", which);
        return 0;
    }
    return len / PF_TS_SRC_PACKET;
}

char pf_ssif_detect_order(PfImage *img, const PfExtent *ssif_ext, size_t nssif,
                          const PfExtent *base_ext, size_t nbase,
                          const PfExtent *dependent_ext, size_t ndependent,
                          char *err, size_t errcap)
{
    uint8_t s[SSIF_PROBE_PACKETS * PF_TS_SRC_PACKET];
    uint8_t b[SSIF_PROBE_PACKETS * PF_TS_SRC_PACKET];
    uint8_t d[SSIF_PROBE_PACKETS * PF_TS_SRC_PACKET];
    size_t ns, nb, nd, n, base_match = 0, dep_match = 0;

    if (!img || !ssif_ext || !base_ext || !dependent_ext ||
        nssif == 0 || nbase == 0 || ndependent == 0) {
        set_err(err, errcap, "invalid SSIF order arguments");
        return 0;
    }
    ns = read_probe(img, ssif_ext, nssif, s, err, errcap, "SSIF");
    nb = read_probe(img, base_ext, nbase, b, err, errcap, "base");
    nd = read_probe(img, dependent_ext, ndependent, d, err, errcap,
                    "dependent");
    if (!ns || !nb || !nd)
        return 0;

    n = ns < nb ? ns : nb;
    if (nd < n)
        n = nd;
    for (size_t i = 0; i < n; i++) {
        const uint8_t *ps = s + i * PF_TS_SRC_PACKET;
        const uint8_t *pb = b + i * PF_TS_SRC_PACKET;
        const uint8_t *pd = d + i * PF_TS_SRC_PACKET;

        if (ps[TS_EXTRA] != 0x47)
            break;
        if (pb[TS_EXTRA] == 0x47 && source_pid(ps) == source_pid(pb))
            base_match++;
        if (pd[TS_EXTRA] == 0x47 && source_pid(ps) == source_pid(pd))
            dep_match++;
    }

    if (base_match > dep_match)
        return 'B';
    if (dep_match > base_match)
        return 'D';

    set_err(err, errcap, "SSIF packet order matches neither view");
    return 0;
}

static void ext_append(PfExtent **out, size_t *count, size_t *cap,
                       uint64_t logical, uint64_t phys, uint64_t len)
{
    PfExtent *v = *out;

    if (*count && v[*count - 1].phys + v[*count - 1].len == phys) {
        v[*count - 1].len += len;
        return;
    }
    if (*count == *cap) {
        *cap = *cap ? *cap * 2 : 16;
        v = (PfExtent *)xrealloc(v, *cap * sizeof(*v));
        *out = v;
    }
    v[*count].logical = logical;
    v[*count].phys = phys;
    v[*count].len = len;
    (*count)++;
}

/* Append the physical ranges that back [off, off+len) of a view stream. */
static int ext_slice(const PfExtent *ext, size_t n, uint64_t off, uint64_t len,
                     uint64_t logical, PfExtent **out, size_t *count,
                     size_t *cap, char *err, size_t errcap)
{
    uint64_t end = off + len, done = 0;

    if (end < off) {
        set_err(err, errcap, "view range overflow");
        return -1;
    }
    for (size_t i = 0; i < n && done < len; i++) {
        uint64_t begin = ext[i].logical;
        uint64_t stop = begin + ext[i].len;
        uint64_t first, last;

        if (stop <= off || begin >= end)
            continue;
        if (ext[i].phys == UINT64_MAX) {
            set_err(err, errcap, "view stream has a hole at %llu",
                    (unsigned long long)begin);
            return -1;
        }
        first = off > begin ? off : begin;
        last = end < stop ? end : stop;
        ext_append(out, count, cap, logical + (first - off),
                   ext[i].phys + (first - begin), last - first);
        done += last - first;
    }
    if (done != len) {
        set_err(err, errcap, "view extent does not cover %llu bytes at %llu",
                (unsigned long long)len, (unsigned long long)off);
        return -1;
    }
    return 0;
}

int pf_ssif_extents(const PfSsifPlan *plan, const PfExtent *base_ext,
                    size_t nbase, const PfExtent *dependent_ext,
                    size_t ndependent, PfExtent **out, size_t *nout,
                    char *err, size_t errcap)
{
    PfExtent *ext = NULL;
    size_t count = 0, cap = 0;
    uint64_t logical = 0;

    if (out)
        *out = NULL;
    if (nout)
        *nout = 0;
    if (!plan || !base_ext || !dependent_ext || !out || !nout) {
        set_err(err, errcap, "invalid SSIF extent arguments");
        return -1;
    }

    for (size_t i = 0; i < plan->count; i++) {
        const PfSsifChunk *c = &plan->chunks[i];
        int rc;

        if (c->view == 'B') {
            rc = ext_slice(base_ext, nbase, c->offset, c->bytes, logical, &ext,
                           &count, &cap, err, errcap);
        } else if (c->view == 'D') {
            rc = ext_slice(dependent_ext, ndependent, c->offset, c->bytes,
                           logical, &ext, &count, &cap, err, errcap);
        } else {
            set_err(err, errcap, "invalid SSIF chunk view");
            rc = -1;
        }
        if (rc != 0) {
            free(ext);
            return -1;
        }
        logical += c->bytes;
    }

    if (logical != plan->base_bytes + plan->dependent_bytes) {
        set_err(err, errcap, "SSIF length does not match the view streams");
        free(ext);
        return -1;
    }
    *out = ext;
    *nout = count;
    return 0;
}

static int extent_phys_compare(const void *a, const void *b)
{
    const PfExtent *left = (const PfExtent *)a;
    const PfExtent *right = (const PfExtent *)b;
    return (left->phys > right->phys) - (left->phys < right->phys);
}

static int validate_ssif_extents(const PfExtent *ext, size_t count,
                                 uint64_t *size, PfExtent **physical,
                                 char *err, size_t errcap)
{
    if (!ext || !count || count > SIZE_MAX / sizeof(*ext)) {
        set_err(err, errcap, "empty or oversized SSIF extent list");
        return -1;
    }
    PfExtent *sorted = (PfExtent *)malloc(count * sizeof(*sorted));
    if (!sorted) {
        set_err(err, errcap, "cannot allocate SSIF extent index");
        return -1;
    }
    uint64_t logical = 0;
    for (size_t i = 0; i < count; i++) {
        if (!ext[i].len || ext[i].logical != logical ||
            ext[i].len > UINT64_MAX - logical ||
            ext[i].phys == UINT64_MAX ||
            ext[i].len > UINT64_MAX - ext[i].phys) {
            set_err(err, errcap, "invalid SSIF extent at index %zu", i);
            free(sorted);
            return -1;
        }
        logical += ext[i].len;
        sorted[i] = ext[i];
    }
    qsort(sorted, count, sizeof(*sorted), extent_phys_compare);
    for (size_t i = 1; i < count; i++) {
        if (sorted[i - 1].phys + sorted[i - 1].len > sorted[i].phys) {
            set_err(err, errcap, "overlapping SSIF physical extents");
            free(sorted);
            return -1;
        }
    }
    *size = logical;
    *physical = sorted;
    return 0;
}

int pf_ssif_remap_view(const PfExtent *reference, size_t nreference,
                       const PfExtent *destination, size_t ndestination,
                       const PfExtent *view, size_t nview,
                       PfExtent **out, size_t *nout, char *err, size_t errcap)
{
    PfExtent *source_index = NULL, *destination_index = NULL, *result = NULL;
    size_t count = 0, cap = 0;
    uint64_t source_size = 0, destination_size = 0, logical = 0;
    int rc = -1;

    if (out) *out = NULL;
    if (nout) *nout = 0;
    if (!out || !nout || !view || !nview) {
        set_err(err, errcap, "invalid SSIF view arguments");
        return -1;
    }
    if (validate_ssif_extents(reference, nreference, &source_size,
                              &source_index, err, errcap) ||
        validate_ssif_extents(destination, ndestination, &destination_size,
                              &destination_index, err, errcap))
        goto done;
    if (source_size != destination_size) {
        set_err(err, errcap, "SSIF source and destination sizes differ");
        goto done;
    }
    for (size_t i = 0; i < nview; i++) {
        if (!view[i].len || view[i].logical != logical ||
            view[i].phys == UINT64_MAX ||
            view[i].len > UINT64_MAX - view[i].phys ||
            view[i].len > UINT64_MAX - logical) {
            set_err(err, errcap, "invalid view extent at index %zu", i);
            goto done;
        }
        uint64_t phys = view[i].phys, remaining = view[i].len;
        while (remaining) {
            size_t lo = 0, hi = nreference;
            while (lo < hi) {
                size_t mid = lo + (hi - lo) / 2;
                if (source_index[mid].phys <= phys) lo = mid + 1;
                else hi = mid;
            }
            if (!lo || phys - source_index[lo - 1].phys >=
                           source_index[lo - 1].len) {
                set_err(err, errcap, "view extent is outside the reference SSIF");
                goto done;
            }
            const PfExtent *src = &source_index[lo - 1];
            uint64_t offset = phys - src->phys;
            uint64_t take = src->len - offset;
            if (take > remaining) take = remaining;
            uint64_t target = src->logical + offset;
            lo = 0; hi = ndestination;
            while (lo < hi) {
                size_t mid = lo + (hi - lo) / 2;
                if (destination[mid].logical <= target) lo = mid + 1;
                else hi = mid;
            }
            if (!lo || target - destination[lo - 1].logical >=
                           destination[lo - 1].len) {
                set_err(err, errcap, "view extent is outside the destination SSIF");
                goto done;
            }
            const PfExtent *dst = &destination[lo - 1];
            uint64_t dest_offset = target - dst->logical;
            if (take > dst->len - dest_offset)
                take = dst->len - dest_offset;
            ext_append(&result, &count, &cap, logical,
                       dst->phys + dest_offset, take);
            logical += take;
            phys += take;
            remaining -= take;
        }
    }
    *out = result;
    *nout = count;
    result = NULL;
    rc = 0;
done:
    free(result);
    free(source_index);
    free(destination_index);
    return rc;
}

int pf_ssif_validate_views(const PfExtent *ssif, size_t nssif,
                           const PfExtent *base, size_t nbase,
                           const PfExtent *dependent, size_t ndependent,
                           char *err, size_t errcap)
{
    PfExtent *ssif_index = NULL, *base_index = NULL, *dependent_index = NULL;
    PfExtent *views = NULL;
    uint64_t ssif_size, base_size, dependent_size;
    int rc = -1;

    if (validate_ssif_extents(ssif, nssif, &ssif_size, &ssif_index,
                              err, errcap) ||
        validate_ssif_extents(base, nbase, &base_size, &base_index,
                              err, errcap) ||
        validate_ssif_extents(dependent, ndependent, &dependent_size,
                              &dependent_index, err, errcap))
        goto done;
    if (base_size > UINT64_MAX - dependent_size ||
        base_size + dependent_size != ssif_size ||
        nbase > SIZE_MAX - ndependent ||
        nbase + ndependent > SIZE_MAX / sizeof(*views)) {
        set_err(err, errcap, "SSIF and view sizes do not match");
        goto done;
    }
    size_t nviews = nbase + ndependent;
    views = (PfExtent *)malloc(nviews * sizeof(*views));
    if (!views) {
        set_err(err, errcap, "cannot allocate view extent index");
        goto done;
    }
    memcpy(views, base_index, nbase * sizeof(*views));
    memcpy(views + nbase, dependent_index, ndependent * sizeof(*views));
    qsort(views, nviews, sizeof(*views), extent_phys_compare);
    size_t s = 0, v = 0;
    uint64_t ssif_offset = 0, view_offset = 0;
    while (s < nssif && v < nviews) {
        if (ssif_index[s].phys + ssif_offset != views[v].phys + view_offset) {
            set_err(err, errcap, "view extents do not partition the SSIF");
            goto done;
        }
        uint64_t amount = ssif_index[s].len - ssif_offset;
        if (amount > views[v].len - view_offset)
            amount = views[v].len - view_offset;
        ssif_offset += amount;
        view_offset += amount;
        if (ssif_offset == ssif_index[s].len) { s++; ssif_offset = 0; }
        if (view_offset == views[v].len) { v++; view_offset = 0; }
    }
    if (s != nssif || v != nviews) {
        set_err(err, errcap, "view extents do not cover the SSIF");
        goto done;
    }
    rc = 0;
done:
    free(views);
    free(ssif_index);
    free(base_index);
    free(dependent_index);
    return rc;
}
