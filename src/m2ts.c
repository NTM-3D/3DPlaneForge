/*
 * M2TS source-packet demuxer with physical span mapping.
 *
 * Packets are pulled in chunks through the image extent list.  Only one PID
 * is assembled at a time: transport payload is appended to a byte buffer,
 * PES headers are decoded for PTS/DTS, and Annex-B start codes split the
 * buffer into NAL units.  A span list tracks the physical image range behind
 * every appended byte so a NAL can be mapped back to the disc.
 */
#include "m2ts.h"
#include "pf.h"

#include <stdlib.h>
#include <string.h>

#define M2TS_CHUNK      (M2TS_PACKET_SIZE * 4096u)
#define M2TS_COMPACT    (1u << 20)

typedef struct {
    size_t   boff;      /* offset in the assembled payload buffer */
    size_t   len;
    uint64_t logical;   /* logical stream offset */
    uint64_t phys;      /* physical image offset */
    int      priority;
} BufSpan;

typedef struct {
    size_t   boff;
    int      has_pts;
    int      has_dts;
    uint64_t pts;
    uint64_t dts;
} PesMark;

struct M2ts {
    PfImage  *img;
    PfExtent *ext;
    size_t    next;
    uint64_t  size;

    uint16_t  pid;
    int       have_pid;

    uint8_t  *chunk;
    uint64_t  chunk_off;    /* logical offset of chunk[0] */
    size_t    chunk_len;
    size_t    chunk_pos;
    uint64_t  read_off;
    int       eof;
    int       priority;     /* transport_priority of the current packet */
    size_t    window;       /* read size for header-only access, or 0 */

    uint8_t  *buf;
    size_t    len;
    size_t    cap;
    size_t    pos;          /* start of the next unparsed start code */

    BufSpan  *spans;
    size_t    nspans;
    size_t    span_cap;
    size_t    span_scan;    /* first span that may overlap the next NAL */
    size_t    map_ext;
    size_t    read_ext;

    PesMark  *marks;
    size_t    nmarks;
    size_t    mark_cap;

    M2tsSpan *nal_spans;
    size_t    nal_span_cap;

    int       in_pes;
    int       cc_valid;
    uint8_t   cc_last;

    const char *error;
};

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

/* Return the first extent whose end is beyond logical, or next.  The cursor
 * lets sequential appends and reads skip the earlier extents. */
static size_t locate_ext(const M2ts *m, size_t *cursor, uint64_t logical)
{
    size_t i = *cursor;

    while (i < m->next && m->ext[i].logical + m->ext[i].len <= logical)
        i++;
    *cursor = i;
    return i;
}

/* ── payload buffer, span and PES-marker maintenance ───────────────── */

static void buf_reserve(M2ts *m, size_t extra)
{
    if (extra > SIZE_MAX - m->len)
        pf_fatal("M2TS: payload buffer overflow");
    if (m->len + extra <= m->cap)
        return;
    size_t cap = m->cap ? m->cap : M2TS_CHUNK;
    while (cap < m->len + extra) {
        if (cap > SIZE_MAX / 2)
            pf_fatal("M2TS: payload buffer overflow");
        cap *= 2;
    }
    m->buf = (uint8_t *)xrealloc(m->buf, cap);
    m->cap = cap;
}

static void span_push(M2ts *m, size_t boff, uint64_t logical, uint64_t phys,
                      size_t len)
{
    if (len == 0)
        return;
    if (m->nspans) {
        BufSpan *last = &m->spans[m->nspans - 1];
        if (last->boff + last->len == boff &&
            last->logical + last->len == logical &&
            last->priority == m->priority &&
            ((last->phys == UINT64_MAX && phys == UINT64_MAX) ||
             (last->phys != UINT64_MAX && phys != UINT64_MAX &&
              last->phys + last->len == phys))) {
            last->len += len;
            return;
        }
    }
    if (m->nspans == m->span_cap) {
        m->span_cap = m->span_cap ? m->span_cap * 2 : 1024;
        m->spans = (BufSpan *)xrealloc(m->spans,
                                       m->span_cap * sizeof(*m->spans));
    }
    BufSpan *s = &m->spans[m->nspans++];
    s->boff = boff;
    s->len = len;
    s->logical = logical;
    s->phys = phys;
    s->priority = m->priority;
}

static void map_append(M2ts *m, size_t boff, uint64_t logical, size_t len)
{
    while (len) {
        size_t i = locate_ext(m, &m->map_ext, logical);

        if (i >= m->next) {
            span_push(m, boff, logical, UINT64_MAX, len);
            return;
        }

        const PfExtent *e = &m->ext[i];
        if (logical < e->logical) {
            uint64_t hole = e->logical - logical;
            size_t take = hole < len ? (size_t)hole : len;
            span_push(m, boff, logical, UINT64_MAX, take);
            boff += take;
            logical += take;
            len -= take;
            continue;
        }

        uint64_t within = logical - e->logical;
        uint64_t avail = e->len - within;
        size_t take = avail < len ? (size_t)avail : len;
        span_push(m, boff, logical,
                  e->phys == UINT64_MAX ? UINT64_MAX : e->phys + within,
                  take);
        boff += take;
        logical += take;
        len -= take;
    }
}

static void buf_append(M2ts *m, const uint8_t *src, size_t len,
                       uint64_t logical)
{
    buf_reserve(m, len);
    memcpy(m->buf + m->len, src, len);
    map_append(m, m->len, logical, len);
    m->len += len;
}

static void mark_push(M2ts *m, size_t boff, int has_pts, uint64_t pts,
                      int has_dts, uint64_t dts)
{
    if (m->nmarks == m->mark_cap) {
        m->mark_cap = m->mark_cap ? m->mark_cap * 2 : 256;
        m->marks = (PesMark *)xrealloc(m->marks,
                                       m->mark_cap * sizeof(*m->marks));
    }
    PesMark *k = &m->marks[m->nmarks++];
    k->boff = boff;
    k->has_pts = has_pts;
    k->pts = pts;
    k->has_dts = has_dts;
    k->dts = dts;
}

static void compact(M2ts *m)
{
    size_t drop = m->pos;

    if (drop == 0)
        return;

    memmove(m->buf, m->buf + drop, m->len - drop);
    m->len -= drop;
    m->pos = 0;

    size_t w = 0;
    for (size_t i = 0; i < m->nspans; i++) {
        BufSpan s = m->spans[i];
        if (s.boff + s.len <= drop)
            continue;
        if (s.boff < drop) {
            size_t d = drop - s.boff;
            s.boff = 0;
            s.logical += d;
            if (s.phys != UINT64_MAX)
                s.phys += d;
            s.len -= d;
        } else {
            s.boff -= drop;
        }
        m->spans[w++] = s;
    }
    m->nspans = w;
    m->span_scan = 0;

    PesMark kept;
    int have_keep = 0;
    w = 0;
    for (size_t i = 0; i < m->nmarks; i++) {
        PesMark k = m->marks[i];
        if (k.boff < drop) {
            kept = k;
            have_keep = 1;
            continue;
        }
        k.boff -= drop;
        m->marks[w++] = k;
    }
    if (have_keep) {
        memmove(m->marks + 1, m->marks, w * sizeof(*m->marks));
        kept.boff = 0;
        m->marks[0] = kept;
        w++;
    }
    m->nmarks = w;
}

/* ── stream and packet reading ─────────────────────────────────────── */

static int stream_read(M2ts *m, uint64_t off, uint8_t *dst, size_t len)
{
    while (len) {
        size_t i = locate_ext(m, &m->read_ext, off);

        if (i >= m->next) {
            memset(dst, 0, len);
            return 0;
        }

        const PfExtent *e = &m->ext[i];
        if (off < e->logical) {
            uint64_t hole = e->logical - off;
            size_t take = hole < len ? (size_t)hole : len;
            memset(dst, 0, take);
            dst += take;
            off += take;
            len -= take;
            continue;
        }

        uint64_t within = off - e->logical;
        size_t take = (size_t)(e->len - within);
        if (take > len)
            take = len;
        if (e->phys == UINT64_MAX) {
            memset(dst, 0, take);
        } else if (pf_image_read(m->img, e->phys + within, dst, take) != 0) {
            m->error = "cannot read the stream image";
            return -1;
        }
        dst += take;
        off += take;
        len -= take;
    }
    return 0;
}

static int fill_chunk(M2ts *m)
{
    if (m->chunk_pos < m->chunk_len)
        return 1;
    if (m->read_off >= m->size)
        return 0;

    uint64_t left = m->size - m->read_off;
    size_t want = m->window ? m->window : M2TS_CHUNK;
    size_t n = left < want ? (size_t)left : want;
    n -= n % M2TS_PACKET_SIZE;
    if (n == 0) {
        m->read_off = m->size;
        return 0;
    }
    if (stream_read(m, m->read_off, m->chunk, n) != 0)
        return -1;

    m->chunk_off = m->read_off;
    m->read_off += n;
    m->chunk_len = n;
    m->chunk_pos = 0;
    return 1;
}

static uint64_t read_timestamp(const uint8_t *p)
{
    return ((uint64_t)((p[0] >> 1) & 0x07) << 30) |
           ((uint64_t)p[1] << 22) |
           ((uint64_t)((p[2] >> 1) & 0x7f) << 15) |
           ((uint64_t)p[3] << 7) |
           ((uint64_t)(p[4] >> 1) & 0x7f);
}

static void process_packet(M2ts *m, const uint8_t *pkt, uint64_t logical)
{
    const uint8_t *ts = pkt + 4;

    if (ts[0] != 0x47) {
        m->error = "source packet without a TS sync byte";
        return;
    }

    unsigned pusi = (ts[1] & 0x40) != 0;
    uint16_t pid = (uint16_t)(((ts[1] & 0x1f) << 8) | ts[2]);
    if (!m->have_pid || pid != m->pid)
        return;

    unsigned afc = (ts[3] >> 4) & 3;
    unsigned cc = ts[3] & 0x0f;
    size_t payload;

    if (afc & 2) {
        unsigned af_len = ts[4];
        payload = 5u + af_len;
    } else if (afc == 1) {
        payload = 4;
    } else {
        return;
    }
    if (payload >= M2TS_TS_SIZE)
        return;

    size_t n = M2TS_TS_SIZE - payload;
    if (n == 0)
        return;

    if (m->cc_valid) {
        unsigned expected = (m->cc_last + 1) & 0x0f;
        if (cc != expected)
            m->in_pes = 0;
    }
    m->cc_last = (uint8_t)cc;
    m->cc_valid = 1;

    m->priority = (ts[1] & 0x20) != 0;
    const uint8_t *data = ts + payload;
    uint64_t data_logical = logical + 4 + payload;
    size_t skip = 0;
    int has_pts = 0, has_dts = 0;
    uint64_t pts = 0, dts = 0;

    if (pusi) {
        m->in_pes = 1;
        if (n >= 9 && data[0] == 0 && data[1] == 0 && data[2] == 1) {
            unsigned hdr_len = data[8];
            size_t start = 9u + hdr_len;
            if (start > n) {
                m->in_pes = 0;
                return;
            }
            unsigned flags = (data[7] >> 6) & 3;
            if (flags != 0 && start >= 14) {
                pts = read_timestamp(data + 9);
                has_pts = 1;
            }
            if (flags == 3 && start >= 19) {
                dts = read_timestamp(data + 14);
                has_dts = 1;
            }
            skip = start;
        }
        mark_push(m, m->len + skip, has_pts, pts, has_dts, dts);
    } else if (!m->in_pes) {
        return;
    }

    if (skip < n)
        buf_append(m, data + skip, n - skip, data_logical + skip);
}

static int pump_chunk(M2ts *m)
{
    int r = fill_chunk(m);
    if (r <= 0)
        return r;

    while (m->chunk_pos + M2TS_PACKET_SIZE <= m->chunk_len) {
        process_packet(m, m->chunk + m->chunk_pos,
                       m->chunk_off + m->chunk_pos);
        m->chunk_pos += M2TS_PACKET_SIZE;
    }
    return 1;
}

/* ── Annex-B scanning ──────────────────────────────────────────────── */

static size_t find_sc(const uint8_t *b, size_t pos, size_t n, int *sclen)
{
    size_t i = pos;

    while (i + 2 < n) {
        const uint8_t *z = (const uint8_t *)memchr(b + i, 0, n - 2 - i);
        if (!z)
            return SIZE_MAX;
        size_t zp = (size_t)(z - b);
        if (b[zp + 1] == 0 && b[zp + 2] == 1) {
            if (zp > 0 && b[zp - 1] == 0) {
                if (zp - 1 >= pos) {
                    *sclen = 4;
                    return zp - 1;
                }
                i = zp + 1;
                continue;
            }
            *sclen = 3;
            return zp;
        }
        i = zp + 1;
    }
    return SIZE_MAX;
}

/* ── NAL output ────────────────────────────────────────────────────── */

static void build_nal(M2ts *m, M2tsNal *out, size_t hdr, size_t end)
{
    out->data = m->buf + hdr;
    out->len = end - hdr;
    out->nal_type = out->len ? (out->data[0] & 0x1f) : -1;
    out->stream_offset = UINT64_MAX;
    out->has_pts = 0;
    out->has_dts = 0;
    out->pts = 0;
    out->dts = 0;
    out->nspans = 0;
    out->priority = 1;

    size_t si = m->span_scan;
    while (si < m->nspans) {
        BufSpan *s = &m->spans[si];
        size_t send = s->boff + s->len;

        if (send <= hdr) {
            si++;
            continue;
        }
        if (s->boff >= end)
            break;

        size_t a = s->boff < hdr ? hdr : s->boff;
        size_t b = send > end ? end : send;

        if (out->nspans == 0)
            out->stream_offset = s->logical + (a - s->boff);
        if (out->nspans == m->nal_span_cap) {
            m->nal_span_cap = m->nal_span_cap ? m->nal_span_cap * 2 : 64;
            m->nal_spans = (M2tsSpan *)xrealloc(
                m->nal_spans, m->nal_span_cap * sizeof(*m->nal_spans));
        }
        out->spans = m->nal_spans;
        M2tsSpan *dst = &m->nal_spans[out->nspans++];
        dst->off = a - hdr;
        dst->phys = s->phys == UINT64_MAX ? UINT64_MAX
                                          : s->phys + (a - s->boff);
        dst->len = b - a;
        if (!s->priority)
            out->priority = 0;

        /* A span that crosses end also covers the start of the next NAL, so
         * the cursor must stay on it instead of moving past it. */
        if (send > end)
            break;
        si++;
    }
    m->span_scan = si;

    for (size_t i = m->nmarks; i-- > 0;) {
        if (m->marks[i].boff <= hdr) {
            out->has_pts = m->marks[i].has_pts;
            out->pts = m->marks[i].pts;
            out->has_dts = m->marks[i].has_dts;
            out->dts = m->marks[i].dts;
            break;
        }
    }
}

/* ── public API ────────────────────────────────────────────────────── */

M2ts *m2ts_open(PfImage *img, const PfExtent *extents, size_t count,
                uint64_t size)
{
    M2ts *m = (M2ts *)xmalloc(sizeof(*m));
    memset(m, 0, sizeof(*m));

    m->img = img;
    if (count) {
        m->ext = (PfExtent *)xmalloc(count * sizeof(*m->ext));
        memcpy(m->ext, extents, count * sizeof(*m->ext));
        qsort(m->ext, count, sizeof(*m->ext), extent_compare);
        m->next = count;

        uint64_t end = m->ext[count - 1].logical + m->ext[count - 1].len;
        if (size == 0 || size > end)
            size = end;
    }
    m->size = size;
    m->chunk = (uint8_t *)xmalloc(M2TS_CHUNK);
    m->chunk_len = m->chunk_pos = 0;
    return m;
}

void m2ts_close(M2ts *m)
{
    if (!m)
        return;
    free(m->ext);
    free(m->chunk);
    free(m->buf);
    free(m->spans);
    free(m->marks);
    free(m->nal_spans);
    free(m);
}

int m2ts_set_pid(M2ts *m, uint16_t pid)
{
    if (!m || pid > 0x1fff)
        return -1;
    m->pid = pid;
    m->have_pid = 1;
    return m2ts_seek(m, 0);
}

int m2ts_seek(M2ts *m, uint64_t offset)
{
    if (!m)
        return -1;
    if (offset > m->size)
        offset = m->size;
    offset -= offset % M2TS_PACKET_SIZE;

    m->read_off = offset;
    m->chunk_off = offset;
    m->chunk_len = 0;
    m->chunk_pos = 0;
    m->eof = 0;

    m->len = 0;
    m->pos = 0;
    m->nspans = 0;
    m->span_scan = 0;
    m->map_ext = 0;
    m->read_ext = 0;
    m->nmarks = 0;

    m->in_pes = 0;
    m->cc_valid = 0;
    m->error = NULL;
    return 0;
}

void m2ts_set_window(M2ts *m, size_t bytes)
{
    bytes -= bytes % M2TS_PACKET_SIZE;
    m->window = bytes < M2TS_CHUNK ? bytes : M2TS_CHUNK;
}

int m2ts_next_nal(M2ts *m, M2tsNal *out)
{
    if (!m || !out)
        return -1;
    memset(out, 0, sizeof(*out));
    if (!m->have_pid)
        return 0;

    for (;;) {
        if (m->pos >= M2TS_COMPACT)
            compact(m);

        int sclen = 0;
        size_t sc = find_sc(m->buf, m->pos, m->len, &sclen);

        if (sc == SIZE_MAX) {
            if (m->eof) {
                m->pos = m->len;
                return 0;
            }
            int r = pump_chunk(m);
            if (r < 0)
                return -1;
            if (r == 0)
                m->eof = 1;
            continue;
        }

        size_t hdr = sc + (size_t)sclen;
        if (hdr >= m->len) {
            if (m->eof) {
                m->pos = m->len;
                return 0;
            }
            int r = pump_chunk(m);
            if (r < 0)
                return -1;
            if (r == 0)
                m->eof = 1;
            continue;
        }

        int nsclen = 0;
        size_t nxt = find_sc(m->buf, hdr, m->len, &nsclen);
        if (nxt == SIZE_MAX && !m->eof && m->window && m->len - hdr >= 8 &&
            pf_is_video_slice(m->buf[hdr] & 0x1f)) {
            /* Keep the last bytes: they may begin the next start code. */
            build_nal(m, out, hdr, m->len - 3);
            m->pos = m->len - 3;
            return 1;
        }
        if (nxt == SIZE_MAX && !m->eof) {
            int r = pump_chunk(m);
            if (r < 0)
                return -1;
            if (r == 0)
                m->eof = 1;
            continue;
        }

        size_t end = nxt == SIZE_MAX ? m->len : nxt;
        build_nal(m, out, hdr, end);
        m->pos = end;
        return 1;
    }
}

int m2ts_nal_read(PfImage *img, const M2tsNal *nal, size_t off, void *buf,
                  size_t len)
{    if (!nal || off > nal->len || len > nal->len - off)
        return -1;

    uint8_t *dst = (uint8_t *)buf;
    size_t pos = off;
    size_t left = len;

    for (size_t i = 0; i < nal->nspans && left; i++) {
        const M2tsSpan *s = &nal->spans[i];
        size_t send = s->off + s->len;

        if (send <= pos)
            continue;
        if (s->off >= pos + left)
            break;

        size_t a = s->off < pos ? pos : s->off;
        size_t b = send > pos + left ? pos + left : send;
        size_t n = b - a;

        if (s->phys == UINT64_MAX) {
            memset(dst, 0, n);
        } else if (pf_image_read(img, s->phys + (a - s->off), dst, n) != 0) {
            return -1;
        }
        dst += n;
        left -= n;
        pos = b;
    }
    return left == 0 ? 0 : -1;
}

const char *m2ts_error(const M2ts *m)
{
    return m ? m->error : NULL;
}
