/*
 * BDMV playlist, clip and subtitle model for Blu-ray images.
 *
 * Playlists and clip information are small metadata files, so they are read
 * in full.  Stream files are only looked up; their contents are never read
 * here.  Every editable playlist field is reported with its absolute MPLS
 * offset, which lets the write path patch bytes in place.
 */
#include "bdmv.h"
#include "pf.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BDMV_META_LIMIT (16u * 1024u * 1024u)

struct Bdmv {
    Udf *udf;

    BdmvPlaylist *playlists;
    size_t        nplaylists;
    size_t        playlist_cap;
    size_t        main_playlist;
    int           playlist_inventory_complete;

    BdmvClip    **clips;
    size_t        nclips;
    size_t        clip_cap;
};

typedef struct {
    BdmvStream *v;
    size_t      n;
    size_t      cap;
} StreamVec;

static void *xmalloc(size_t n)
{
    void *p = malloc(n ? n : 1);
    if (!p)
        pf_fatal("out of memory");
    return p;
}

static void *xcalloc(size_t n, size_t size)
{
    void *p = calloc(n ? n : 1, size ? size : 1);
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

static uint16_t be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static uint32_t be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static int range_ok(size_t off, size_t len, size_t total)
{
    return off <= total && len <= total - off;
}

static void copy_id(char dst[BDMV_ID_LEN], const uint8_t *src)
{
    memcpy(dst, src, 5);
    dst[5] = 0;
}

static void copy_codec(char dst[5], const uint8_t *src)
{
    memcpy(dst, src, 4);
    dst[4] = 0;
}

static int has_suffix(const char *s, const char *suffix)
{
    size_t a = strlen(s), b = strlen(suffix);
    if (a < b)
        return 0;
    for (size_t i = 0; i < b; i++) {
        char x = s[a - b + i], y = suffix[i];
        if (x >= 'A' && x <= 'Z')
            x = (char)(x - 'A' + 'a');
        if (y >= 'A' && y <= 'Z')
            y = (char)(y - 'A' + 'a');
        if (x != y)
            return 0;
    }
    return 1;
}

static int is_video_coding(uint8_t ct)
{
    return ct == 0x01 || ct == 0x02 || ct == 0x1b || ct == 0x20 ||
           ct == 0x24 || ct == 0xea;
}

static int is_audio_coding(uint8_t ct)
{
    return ct == 0x03 || ct == 0x04 ||
           (ct >= 0x80 && ct <= 0x86) || ct == 0xa1 || ct == 0xa2;
}

static BdmvStreamCategory classify_coding(uint8_t ct)
{
    if (is_video_coding(ct))
        return BDMV_STREAM_VIDEO;
    if (is_audio_coding(ct))
        return BDMV_STREAM_AUDIO;
    if (ct == 0x90)
        return BDMV_STREAM_PG;
    if (ct == 0x91)
        return BDMV_STREAM_IG;
    if (ct == 0x92)
        return BDMV_STREAM_TEXTST;
    return BDMV_STREAM_OTHER;
}

const char *bdmv_stream_category_name(BdmvStreamCategory category)
{
    switch (category) {
    case BDMV_STREAM_VIDEO:  return "video";
    case BDMV_STREAM_AUDIO:  return "audio";
    case BDMV_STREAM_PG:     return "pg";
    case BDMV_STREAM_IG:     return "ig";
    case BDMV_STREAM_TEXTST: return "textst";
    default:                 return "other";
    }
}

static void stream_language(char out[4], const uint8_t *body, size_t len,
                            uint8_t coding_type)
{
    size_t off;

    out[0] = 0;
    if (coding_type == 0x90 || coding_type == 0x91)
        off = 0;
    else if (coding_type == 0x92 || is_audio_coding(coding_type))
        off = 1;
    else
        return;
    if (len >= off + 3) {
        memcpy(out, body + off, 3);
        out[3] = 0;
    }
}

static void stream_push(StreamVec *vec, const BdmvStream *stream)
{
    if (vec->n == vec->cap) {
        vec->cap = vec->cap ? vec->cap * 2 : 8;
        vec->v = (BdmvStream *)xrealloc(vec->v, vec->cap * sizeof(*vec->v));
    }
    vec->v[vec->n++] = *stream;
}

/* ── CLPI ─────────────────────────────────────────────────────────── */

static int parse_program(StreamVec *vec, const uint8_t *d, size_t n, size_t off)
{
    uint32_t len;
    size_t end, pos;
    unsigned sequences;

    if (!range_ok(off, 6, n))
        return 0;
    len = be32(d + off);
    if (!range_ok(off + 4, len, n))
        return 0;
    end = off + 4 + len;
    sequences = d[off + 5];
    pos = off + 6;

    for (unsigned s = 0; s < sequences; s++) {
        unsigned streams;

        if (pos + 8 > end)
            return 0;
        streams = d[pos + 6];
        pos += 8;

        for (unsigned i = 0; i < streams; i++) {
            uint8_t coding_len;
            BdmvStream stream;

            if (pos + 3 > end)
                return 0;
            coding_len = d[pos + 2];
            if (pos + 3 + coding_len > end)
                return 0;

            memset(&stream, 0, sizeof(stream));
            stream.pid = be16(d + pos);
            stream.entry_type = 0;
            if (coding_len) {
                stream.coding_type = d[pos + 3];
                stream.category = classify_coding(stream.coding_type);
                stream_language(stream.language, d + pos + 4, coding_len - 1,
                                stream.coding_type);
                if (stream.category == BDMV_STREAM_VIDEO && coding_len > 1)
                    stream.frame_rate = d[pos + 4] & 0x0f;
            } else {
                stream.category = BDMV_STREAM_OTHER;
            }
            stream_push(vec, &stream);
            pos += 3 + coding_len;
        }
    }
    return 1;
}

static int parse_clpi(BdmvClip *clip, const uint8_t *d, size_t n)
{
    uint32_t sequence_addr, program_addr, extension_addr;
    StreamVec streams = {0};
    StreamVec mvc = {0};
    int ok = 1;

    if (n < 60 || memcmp(d, "HDMV", 4) != 0)
        return 0;

    clip->clip_stream_type = d[46];
    clip->application_type = d[47];
    clip->ts_recording_rate = be32(d + 52);
    clip->source_packets = be32(d + 56);
    clip->source_packets_offset = 56;

    sequence_addr = be32(d + 8);
    if (sequence_addr && range_ok(sequence_addr, 6, n)) {
        uint32_t len = be32(d + sequence_addr);
        if (len >= 2 && range_ok(sequence_addr + 4, len, n)) {
            size_t end = sequence_addr + 4 + len;
            unsigned sequences = d[sequence_addr + 5];
            size_t pos = sequence_addr + 6;
            if (sequences && pos + 6 <= end) {
                unsigned stc = d[pos + 4];
                pos += 6;
                if (stc && pos + 14 <= end) {
                    clip->presentation_start = be32(d + pos + 6);
                    clip->presentation_end = be32(d + pos + 10);
                }
            }
        }
    }

    program_addr = be32(d + 12);
    if (program_addr && !parse_program(&streams, d, n, program_addr))
        ok = 0;

    extension_addr = be32(d + 24);
    if (ok && extension_addr && range_ok(extension_addr, 12, n)) {
        uint32_t len = be32(d + extension_addr);
        size_t end = extension_addr + 4 + len;
        unsigned count;

        if (end > n)
            end = n;
        count = d[extension_addr + 11];
        for (unsigned i = 0; i < count; i++) {
            size_t e = extension_addr + 12 + 12u * i;
            uint16_t id1, id2;
            uint32_t addr, data_len;

            if (e + 12 > end)
                break;
            id1 = be16(d + e);
            id2 = be16(d + e + 2);
            addr = be32(d + e + 4);
            data_len = be32(d + e + 8);
            if (addr > end - extension_addr ||
                data_len > end - extension_addr - addr)
                continue;

            if (id1 == 2 && id2 == 4) {
                size_t x = extension_addr + addr;
                uint32_t elen = be32(d + x);
                unsigned entries;

                if (elen < 4 || x + 4 + elen > extension_addr + addr + data_len)
                    continue;
                entries = be16(d + x + 6);
                if (entries > (elen - 4) / 4)
                    continue;
                free(clip->extent_start);
                clip->extent_start = (uint32_t *)xmalloc(
                    (entries ? entries : 1) * sizeof(uint32_t));
                clip->nextent_start = entries;
                clip->extent_start_offset = x + 8;
                for (unsigned k = 0; k < entries; k++)
                    clip->extent_start[k] = be32(d + x + 8 + 4u * k);
            } else if (id1 == 2 && id2 == 5) {
                if (!parse_program(&mvc, d, n, extension_addr + addr))
                    ok = 0;
            }
        }
    }

    if (!ok) {
        free(streams.v);
        free(mvc.v);
        return 0;
    }

    clip->streams = streams.v;
    clip->nstreams = streams.n;
    clip->mvc_streams = mvc.v;
    clip->nmvc_streams = mvc.n;
    return 1;
}

static void free_clip_contents(BdmvClip *clip)
{
    free(clip->streams);
    free(clip->mvc_streams);
    free(clip->extent_start);
}

static BdmvClip *clip_cache_find(Bdmv *b, const char *id)
{
    for (size_t i = 0; i < b->nclips; i++)
        if (strcmp(b->clips[i]->id, id) == 0)
            return b->clips[i];
    return NULL;
}

static BdmvClip *load_clip(Bdmv *b, const char *id)
{
    char path[128];
    UdfNode *node;
    uint64_t size;
    uint8_t *data;
    BdmvClip *clip;

    if (!id || !id[0])
        return NULL;
    clip = clip_cache_find(b, id);
    if (clip)
        return clip;

    snprintf(path, sizeof(path), "BDMV/CLIPINF/%s.clpi", id);
    node = udf_lookup(b->udf, path);
    if (!node)
        return NULL;
    size = udf_node_size(node);
    if (size < 60 || size > BDMV_META_LIMIT) {
        udf_node_free(node);
        return NULL;
    }
    data = (uint8_t *)xmalloc((size_t)size);
    if (udf_node_read(b->udf, node, 0, data, (size_t)size) != 0) {
        free(data);
        udf_node_free(node);
        return NULL;
    }

    clip = (BdmvClip *)xcalloc(1, sizeof(*clip));
    snprintf(clip->id, sizeof(clip->id), "%s", id);
    clip->clpi = node;
    if (!parse_clpi(clip, data, (size_t)size)) {
        free(data);
        free_clip_contents(clip);
        udf_node_free(node);
        free(clip);
        return NULL;
    }
    free(data);

    if (b->nclips == b->clip_cap) {
        b->clip_cap = b->clip_cap ? b->clip_cap * 2 : 8;
        b->clips = (BdmvClip **)xrealloc(b->clips,
                                        b->clip_cap * sizeof(*b->clips));
    }
    b->clips[b->nclips++] = clip;
    return clip;
}

BdmvClip *bdmv_find_clip(Bdmv *b, const char *id)
{
    return load_clip(b, id);
}

size_t bdmv_clip_chunk_count(const BdmvClip *clip)
{
    return clip ? clip->nextent_start : 0;
}

int bdmv_clip_chunk_packets(const BdmvClip *clip, size_t index,
                            uint32_t *packets)
{
    uint32_t start, end;

    if (!clip || index >= clip->nextent_start || !packets)
        return 0;
    start = clip->extent_start[index];
    end = index + 1 < clip->nextent_start ? clip->extent_start[index + 1]
                                          : clip->source_packets;
    if (end <= start || end > clip->source_packets)
        return 0;
    *packets = end - start;
    return 1;
}

/* ── MPLS streams ─────────────────────────────────────────────────── */

typedef struct {
    uint16_t pid;
    uint8_t  entry_type;
    uint8_t  coding_type;
    const uint8_t *body;
    size_t   body_len;
    size_t   next;
} StreamEntry;

static int read_stream_entry(const uint8_t *d, size_t limit, size_t pos,
                             StreamEntry *out)
{
    uint8_t len, attr_len;
    size_t entry_end, attr_end;

    if (pos + 2 > limit)
        return 0;
    len = d[pos];
    entry_end = pos + 1 + len;
    if (entry_end > limit)
        return 0;

    memset(out, 0, sizeof(*out));
    out->entry_type = d[pos + 1];
    if (out->entry_type == 1) {
        if (pos + 4 > entry_end)
            return 0;
        out->pid = be16(d + pos + 2);
    } else if (out->entry_type == 2) {
        if (pos + 6 > entry_end)
            return 0;
        out->pid = be16(d + pos + 4);
    } else if (out->entry_type == 3 || out->entry_type == 4) {
        if (pos + 5 > entry_end)
            return 0;
        out->pid = be16(d + pos + 3);
    }

    if (entry_end + 1 > limit)
        return 0;
    attr_len = d[entry_end];
    attr_end = entry_end + 1 + attr_len;
    if (attr_end > limit)
        return 0;
    if (attr_len) {
        out->coding_type = d[entry_end + 1];
        out->body = d + entry_end + 2;
        out->body_len = attr_len - 1;
    } else {
        out->body = d + entry_end + 1;
        out->body_len = 0;
    }
    out->next = attr_end;
    return 1;
}

static void append_stream(StreamVec *vec, const StreamEntry *entry,
                          BdmvStreamCategory category, int secondary)
{
    BdmvStream stream;

    memset(&stream, 0, sizeof(stream));
    stream.pid = entry->pid;
    stream.entry_type = entry->entry_type;
    stream.coding_type = entry->coding_type;
    stream.is_secondary = secondary ? 1 : 0;
    stream.category = category;
    stream_language(stream.language, entry->body, entry->body_len,
                    entry->coding_type);
    stream_push(vec, &stream);
}

static int skip_reference_list(const uint8_t *d, size_t limit, size_t *pos)
{
    unsigned count;

    if (*pos + 2 > limit)
        return 0;
    count = d[*pos];
    *pos += 2;
    if (count > limit - *pos)
        return 0;
    *pos += count;
    if ((count & 1) != 0) {
        if (*pos >= limit)
            return 0;
        (*pos)++;
    }
    return 1;
}

static int parse_stn(BdmvPlayItem *item, const uint8_t *d, size_t limit,
                     size_t stn)
{
    uint16_t stn_len;
    size_t end, pos;
    unsigned counts[8];
    StreamVec vec = {0};

    if (stn + 16 > limit)
        return 0;
    stn_len = be16(d + stn);
    end = stn + 2 + stn_len;
    if (end > limit)
        return 0;
    for (size_t i = 0; i < 8; i++)
        counts[i] = d[stn + 4 + i];
    pos = stn + 16;

    for (unsigned i = 0; i < counts[0]; i++) {
        StreamEntry entry;
        if (!read_stream_entry(d, end, pos, &entry))
            goto bad;
        append_stream(&vec, &entry, BDMV_STREAM_VIDEO, 0);
        pos = entry.next;
    }
    for (unsigned i = 0; i < counts[1]; i++) {
        StreamEntry entry;
        if (!read_stream_entry(d, end, pos, &entry))
            goto bad;
        append_stream(&vec, &entry, BDMV_STREAM_AUDIO, 0);
        pos = entry.next;
    }
    for (unsigned i = 0; i < counts[2] + counts[6]; i++) {
        StreamEntry entry;
        if (!read_stream_entry(d, end, pos, &entry))
            goto bad;
        append_stream(&vec, &entry, classify_coding(entry.coding_type),
                      i >= counts[2]);
        pos = entry.next;
    }
    for (unsigned i = 0; i < counts[3]; i++) {
        StreamEntry entry;
        if (!read_stream_entry(d, end, pos, &entry))
            goto bad;
        append_stream(&vec, &entry, BDMV_STREAM_IG, 0);
        pos = entry.next;
    }
    for (unsigned i = 0; i < counts[4]; i++) {
        StreamEntry entry;
        if (!read_stream_entry(d, end, pos, &entry))
            goto bad;
        append_stream(&vec, &entry, BDMV_STREAM_AUDIO, 1);
        pos = entry.next;
        if (!skip_reference_list(d, end, &pos))
            goto bad;
    }
    for (unsigned i = 0; i < counts[5]; i++) {
        StreamEntry entry;
        if (!read_stream_entry(d, end, pos, &entry))
            goto bad;
        append_stream(&vec, &entry, BDMV_STREAM_VIDEO, 1);
        pos = entry.next;
        if (!skip_reference_list(d, end, &pos))
            goto bad;
        if (!skip_reference_list(d, end, &pos))
            goto bad;
    }
    for (unsigned i = 0; i < counts[7]; i++) {
        StreamEntry entry;
        if (!read_stream_entry(d, end, pos, &entry))
            goto bad;
        append_stream(&vec, &entry, BDMV_STREAM_VIDEO, 0);
        pos = entry.next;
    }

    item->streams = vec.v;
    item->nstreams = vec.n;
    return 1;

bad:
    free(vec.v);
    return 0;
}

/* ── MPLS extension data ──────────────────────────────────────────── */

static int find_extension(const uint8_t *d, size_t n, size_t ext,
                          uint16_t want1, uint16_t want2,
                          size_t *start, size_t *end)
{
    uint32_t len;
    size_t ext_end;
    unsigned count;

    *start = 0;
    *end = 0;
    if (!ext || ext + 12 > n)
        return 0;
    len = be32(d + ext);
    ext_end = ext + 4 + len;
    if (ext_end > n)
        ext_end = n;
    count = d[ext + 11];
    for (unsigned i = 0; i < count; i++) {
        size_t e = ext + 12 + 12u * i;
        uint16_t id1, id2;
        uint32_t addr, data_len;

        if (e + 12 > ext_end)
            break;
        id1 = be16(d + e);
        id2 = be16(d + e + 2);
        addr = be32(d + e + 4);
        data_len = be32(d + e + 8);
        if (addr > ext_end - ext || data_len > ext_end - ext - addr)
            continue;
        if (id1 == want1 && id2 == want2) {
            *start = ext + addr;
            *end = *start + data_len;
            return 1;
        }
    }
    return 0;
}

static size_t count_primary_video(const BdmvPlayItem *item)
{
    size_t count = 0;
    for (size_t i = 0; i < item->nstreams; i++)
        if (item->streams[i].category == BDMV_STREAM_VIDEO &&
            !item->streams[i].is_secondary &&
            item->streams[i].coding_type != 0x20)
            count++;
    return count;
}

/* The left, right, top and bottom eye entries that follow a PG entry in
 * STN_table_SS are plain stream entries: a length byte and that many bytes,
 * with no stream_attributes block. */
/* An offset sequence of 0xFF marks a stream that is not shown in 3D; it has
 * no plane assignment. */
static int plane_sequence(uint8_t value)
{
    return value == 0xFF ? -1 : (int)value;
}

static int skip_ss_stream_entry(const uint8_t *d, size_t limit, size_t pos,
                                size_t *next)
{
    size_t end;

    if (pos + 1 > limit)
        return 0;
    end = pos + 1 + d[pos];
    if (end > limit)
        return 0;
    *next = end;
    return 1;
}

static void parse_stn_table_ss(BdmvPlaylist *playlist, const uint8_t *d,
                               size_t start, size_t end)
{
    size_t pos = start;
    size_t block = 0;

    while (pos + 2 <= end && block < playlist->nitems) {
        uint16_t len = be16(d + pos);
        size_t total = 2 + len;
        size_t block_end, p;
        BdmvPlayItem *item;

        if (len < 2 || total > end - pos)
            break;
        block_end = pos + total;
        p = pos + 4;
        item = &playlist->items[block];

        size_t videos = count_primary_video(item);
        for (size_t i = 0; i < videos; i++) {
            StreamEntry entry;
            if (!read_stream_entry(d, block_end, p, &entry))
                return;
            p = entry.next;
            if (p + 2 > block_end)
                return;
            {
                int planes = be16(d + p) & 0x3f;
                if (planes > playlist->plane_count)
                    playlist->plane_count = planes;
                playlist->plane_count_offsets = (size_t *)xrealloc(
                    playlist->plane_count_offsets,
                    (playlist->nplane_count_offsets + 1) * sizeof(size_t));
                playlist->plane_count_items = (size_t *)xrealloc(
                    playlist->plane_count_items,
                    (playlist->nplane_count_offsets + 1) * sizeof(size_t));
                playlist->plane_count_items[playlist->nplane_count_offsets] =
                    block;
                playlist->plane_count_offsets[playlist->nplane_count_offsets++] =
                    p;
            }
            p += 2;
        }

        for (size_t i = 0; i < playlist->nsubs; i++) {
            BdmvSubtitle *sub = &playlist->subs[i];
            if (sub->play_item != block || !sub->is_pg)
                continue;
            if (p + 2 > block_end)
                return;

            sub->plane_offset = p;
            sub->offset_sequence = plane_sequence(d[p]);
            sub->stereo = (d[p + 1] & 0x04) != 0;
            sub->top_as = (d[p + 1] & 0x02) != 0;
            sub->bottom_as = (d[p + 1] & 0x01) != 0;
            sub->dialog_region_valid = (d[p + 1] & 0x08) != 0;
            p += 2;

            if (sub->stereo) {
                if (!skip_ss_stream_entry(d, block_end, p, &p))
                    return;
                if (!skip_ss_stream_entry(d, block_end, p, &p))
                    return;
                if (p + 2 > block_end)
                    return;
                sub->ss_plane_offset = p + 1;
                sub->ss_offset_sequence = plane_sequence(d[p + 1]);
                p += 2;
            }
            if (sub->top_as) {
                if (!skip_ss_stream_entry(d, block_end, p, &p))
                    return;
                if (p + 2 > block_end)
                    return;
                sub->top_offset_sequence = plane_sequence(d[p + 1]);
                p += 2;
            }
            if (sub->bottom_as) {
                if (!skip_ss_stream_entry(d, block_end, p, &p))
                    return;
                if (p + 2 > block_end)
                    return;
                sub->bottom_offset_sequence = plane_sequence(d[p + 1]);
                p += 2;
            }
        }

        pos = block_end;
        block++;
    }
}

static void parse_subpath_extension(BdmvPlaylist *playlist, const uint8_t *d,
                                    size_t start, size_t end)
{
    unsigned subpaths;
    size_t pos;

    if (start + 6 > end)
        return;
    subpaths = be16(d + start + 4);
    pos = start + 6;

    for (unsigned i = 0; i < subpaths; i++) {
        uint32_t len;
        size_t sub_end, p;
        uint8_t type;
        unsigned items;

        if (pos + 10 > end)
            return;
        len = be32(d + pos);
        if (len < 6 || len > end - pos - 4)
            return;
        sub_end = pos + 4 + len;
        type = d[pos + 5];
        items = d[pos + 9];
        p = pos + 10;

        for (unsigned k = 0; k < items; k++) {
            uint16_t item_len;
            size_t item_end;

            if (p + 2 > sub_end)
                return;
            item_len = be16(d + p);
            if (item_len < 28 || item_len > sub_end - p - 2)
                return;
            item_end = p + 2 + item_len;

            if (type == 8 || type == 9) {
                unsigned sync = be16(d + p + 24);
                if (sync < playlist->nitems) {
                    BdmvPlayItem *item = &playlist->items[sync];
                    if (!item->dependent_clip[0])
                        copy_id(item->dependent_clip, d + p + 2);
                }
            }
            p = item_end;
        }
        pos = sub_end;
    }
}

/* ── clip pairs ───────────────────────────────────────────────────── */

static int extents_overlap(const PfExtent *a, size_t na,
                           const PfExtent *b, size_t nb)
{
    for (size_t i = 0; i < na; i++) {
        uint64_t a0, a1;
        if (a[i].phys == UINT64_MAX || a[i].len == 0)
            continue;
        a0 = a[i].phys;
        a1 = a0 + a[i].len;
        for (size_t j = 0; j < nb; j++) {
            uint64_t b0, b1;
            if (b[j].phys == UINT64_MAX || b[j].len == 0)
                continue;
            b0 = b[j].phys;
            b1 = b0 + b[j].len;
            if (a0 < b1 && b0 < a1)
                return 1;
        }
    }
    return 0;
}

static UdfNode *lookup_stream(Udf *udf, const char *id, const char *subdir,
                              const char *ext)
{
    char path[160];
    if (!id || !id[0])
        return NULL;
    snprintf(path, sizeof(path), "BDMV/STREAM/%s%s%s", subdir, id, ext);
    return udf_lookup(udf, path);
}

static void build_clip_pairs(Bdmv *b, BdmvPlaylist *playlist)
{
    for (size_t i = 0; i < playlist->nitems; i++) {
        BdmvPlayItem *item = &playlist->items[i];
        size_t index = SIZE_MAX;

        for (size_t k = 0; k < playlist->nclips; k++) {
            BdmvClipPair *pair = &playlist->clips[k];
            if (strcmp(pair->base, item->clip_id) == 0 &&
                strcmp(pair->dependent, item->dependent_clip) == 0) {
                index = k;
                break;
            }
        }
        if (index == SIZE_MAX) {
            BdmvClipPair pair;
            BdmvClip *base_clip, *dep_clip;

            memset(&pair, 0, sizeof(pair));
            snprintf(pair.base, sizeof(pair.base), "%s", item->clip_id);
            snprintf(pair.dependent, sizeof(pair.dependent), "%s",
                     item->dependent_clip);
            pair.base_m2ts = lookup_stream(b->udf, pair.base, "", ".m2ts");
            if (pair.dependent[0])
                pair.dependent_m2ts = lookup_stream(b->udf, pair.dependent, "",
                                                    ".m2ts");
            pair.ssif = lookup_stream(b->udf, pair.base, "SSIF/", ".ssif");
            pair.has_ssif = pair.ssif != NULL;

            base_clip = load_clip(b, pair.base);
            if (base_clip)
                pair.base_packets = base_clip->source_packets;
            dep_clip = load_clip(b, pair.dependent);
            if (dep_clip)
                pair.dependent_packets = dep_clip->source_packets;

            if (pair.dependent_m2ts) {
                if (!pair.ssif) {
                    pair.dependent_separate = 1;
                } else {
                    size_t nd = 0, ns = 0;
                    const PfExtent *de = udf_node_extents(pair.dependent_m2ts,
                                                          &nd);
                    const PfExtent *se = udf_node_extents(pair.ssif, &ns);
                    pair.dependent_separate = !extents_overlap(de, nd, se, ns);
                }
            }

            if (playlist->nclips == 0) {
                playlist->clips = (BdmvClipPair *)xcalloc(1, sizeof(*playlist->clips));
            } else {
                playlist->clips = (BdmvClipPair *)xrealloc(
                    playlist->clips,
                    (playlist->nclips + 1) * sizeof(*playlist->clips));
            }
            index = playlist->nclips++;
            playlist->clips[index] = pair;
        }
        item->clip_index = index;
    }
}

/* ── playlist parsing ─────────────────────────────────────────────── */

static void free_playlist_contents(BdmvPlaylist *playlist)
{
    for (size_t i = 0; i < playlist->nitems; i++)
        free(playlist->items[i].streams);
    for (size_t i = 0; i < playlist->nclips; i++) {
        udf_node_free(playlist->clips[i].base_m2ts);
        udf_node_free(playlist->clips[i].dependent_m2ts);
        udf_node_free(playlist->clips[i].ssif);
    }
    free(playlist->items);
    free(playlist->subs);
    free(playlist->clips);
    free(playlist->plane_count_offsets);
    free(playlist->plane_count_items);
    free(playlist->marks_key);
}

static int build_base_subtitles(BdmvPlaylist *playlist)
{
    size_t count = 0;

    for (size_t i = 0; i < playlist->nitems; i++)
        for (size_t k = 0; k < playlist->items[i].nstreams; k++) {
            const BdmvStream *s = &playlist->items[i].streams[k];
            if (!s->is_secondary &&
                (s->category == BDMV_STREAM_PG ||
                 s->category == BDMV_STREAM_TEXTST))
                count++;
        }

    playlist->subs = (BdmvSubtitle *)xcalloc(count ? count : 1,
                                             sizeof(*playlist->subs));
    playlist->nsubs = 0;
    for (size_t i = 0; i < playlist->nitems; i++) {
        for (size_t k = 0; k < playlist->items[i].nstreams; k++) {
            const BdmvStream *s = &playlist->items[i].streams[k];
            BdmvSubtitle *sub;

            if (s->is_secondary ||
                (s->category != BDMV_STREAM_PG &&
                 s->category != BDMV_STREAM_TEXTST))
                continue;
            sub = &playlist->subs[playlist->nsubs++];
            memset(sub, 0, sizeof(*sub));
            sub->pid = s->pid;
            sub->coding_type = s->coding_type;
            sub->is_pg = s->category == BDMV_STREAM_PG;
            memcpy(sub->language, s->language, sizeof(sub->language));
            sub->play_item = i;
            sub->offset_sequence = -1;
            sub->ss_offset_sequence = -1;
            sub->top_offset_sequence = -1;
            sub->bottom_offset_sequence = -1;
        }
    }
    return 1;
}

size_t bdmv_subtitle_track_count(const BdmvPlaylist *p)
{
    size_t count = 0;

    if (!p)
        return 0;
    for (size_t i = 0; i < p->nsubs; i++) {
        int seen = 0;
        for (size_t k = 0; k < i; k++)
            if (p->subs[k].pid == p->subs[i].pid) {
                seen = 1;
                break;
            }
        if (!seen)
            count++;
    }
    return count;
}

int bdmv_subtitle_track_number(const BdmvPlaylist *p, size_t index)
{
    size_t track = 0;

    if (!p || index >= p->nsubs)
        return -1;
    for (size_t i = 0; i <= index; i++) {
        int seen = 0;
        for (size_t k = 0; k < i; k++)
            if (p->subs[k].pid == p->subs[i].pid) {
                seen = 1;
                break;
            }
        if (seen)
            continue;
        if (p->subs[i].pid == p->subs[index].pid)
            return (int)track;
        track++;
    }
    return -1;
}

int bdmv_subtitle_track_index(const BdmvPlaylist *p, size_t track,
                              size_t *index)
{
    size_t seen = 0;

    if (!p || !index)
        return 0;
    for (size_t i = 0; i < p->nsubs; i++) {
        int duplicate = 0;
        for (size_t k = 0; k < i; k++)
            if (p->subs[k].pid == p->subs[i].pid) {
                duplicate = 1;
                break;
            }
        if (duplicate)
            continue;
        if (seen == track) {
            *index = i;
            return 1;
        }
        seen++;
    }
    return 0;
}

/* The fork compares the play item and time of every chapter mark, not just
 * their count, when it decides whether two copies differ. */
static char *build_marks_key(const uint8_t *d, size_t n, size_t mark_addr,
                             size_t nmarks)
{
    size_t cap = nmarks * 24 + 1;
    char *s = (char *)xmalloc(cap);
    size_t used = 0;

    s[0] = 0;
    for (size_t i = 0; i < nmarks; i++) {
        size_t p = mark_addr + 6 + 14 * i;
        unsigned item;
        uint32_t time;
        int w;

        if (p + 14 > n)
            break;
        item = be16(d + p + 2);
        time = be32(d + p + 4);
        w = snprintf(s + used, cap - used, "%u:%u ", item, time);
        if (w < 0 || (size_t)w >= cap - used)
            break;
        used += (size_t)w;
    }
    return s;
}

static int parse_playlist(Bdmv *b, BdmvPlaylist *playlist,
                          const uint8_t *d, size_t n)
{
    uint32_t playlist_addr, extension_addr, mark_addr;
    size_t playlist_end;
    unsigned items;
    size_t pos;
    size_t stn_ss_start = 0, stn_ss_end = 0;
    size_t subpath_start = 0, subpath_end = 0;

    if (n < 20 || memcmp(d, "MPLS", 4) != 0)
        return 0;

    playlist_addr = be32(d + 8);
    mark_addr = be32(d + 12);
    extension_addr = be32(d + 16);
    if (!range_ok(playlist_addr, 10, n))
        return 0;
    {
        uint32_t len = be32(d + playlist_addr);
        if (!range_ok(playlist_addr + 4, len, n))
            return 0;
        playlist_end = playlist_addr + 4 + len;
    }
    items = be16(d + playlist_addr + 6);
    if (items == 0)
        return 0;

    playlist->items = (BdmvPlayItem *)xcalloc(items, sizeof(*playlist->items));
    playlist->nitems = items;
    pos = playlist_addr + 10;

    for (unsigned i = 0; i < items; i++) {
        BdmvPlayItem *item = &playlist->items[i];
        uint16_t item_len, flags;
        size_t item_end, stn;

        if (pos + 2 > playlist_end)
            goto bad;
        item_len = be16(d + pos);
        item_end = pos + 2 + item_len;
        if (item_len < 32 || item_end > playlist_end)
            goto bad;

        item->offset = pos;
        item->clip_index = SIZE_MAX;
        copy_id(item->clip_id, d + pos + 2);
        copy_codec(item->codec, d + pos + 7);
        flags = be16(d + pos + 11);
        item->connection_condition = (uint8_t)(flags & 0x0f);
        item->in_time = be32(d + pos + 14);
        item->out_time = be32(d + pos + 18);
        if (item->out_time > item->in_time)
            playlist->duration_ticks += item->out_time - item->in_time;

        stn = pos + 34;
        if ((flags & 0x0010) != 0) {
            unsigned angles;
            if (stn + 2 > item_end)
                goto bad;
            angles = d[stn];
            if (angles < 1)
                goto bad;
            stn += 2 + 10u * (angles - 1);
            if (stn > item_end)
                goto bad;
        }
        if (!parse_stn(item, d, item_end, stn))
            goto bad;
        pos = item_end;
    }

    playlist->marks_key = NULL;
    if (range_ok(mark_addr, 8, n)) {
        uint32_t len = be32(d + mark_addr);
        if (len >= 4 && range_ok(mark_addr + 4, len, n)) {
            size_t room = len >= 2 ? (len - 2) / 14 : 0;
            size_t count = be16(d + mark_addr + 4);
            playlist->nmarks = count < room ? count : room;
            playlist->marks_key = build_marks_key(d, n, mark_addr,
                                                  playlist->nmarks);
        }
    }
    if (!find_extension(d, n, extension_addr, 2, 1, &stn_ss_start, &stn_ss_end))
        stn_ss_start = stn_ss_end = 0;
    if (!find_extension(d, n, extension_addr, 2, 2, &subpath_start,
                        &subpath_end))
        subpath_start = subpath_end = 0;

    if (!build_base_subtitles(playlist))
        goto bad;

    if (stn_ss_start)
        parse_stn_table_ss(playlist, d, stn_ss_start, stn_ss_end);
    if (subpath_start)
        parse_subpath_extension(playlist, d, subpath_start, subpath_end);

    playlist->stn_ss_offset = stn_ss_start;
    playlist->subpath_ext_offset = subpath_start;

    build_clip_pairs(b, playlist);

    for (size_t i = 0; i < playlist->nclips; i++)
        if (playlist->clips[i].dependent[0])
            playlist->is_3d = 1;
    if (playlist->plane_count > 1)
        playlist->is_3d = 1;
    return 1;

bad:
    free_playlist_contents(playlist);
    memset(playlist, 0, sizeof(*playlist));
    return 0;
}

/* Only accept reference layouts fully represented by BdmvPlayItem. */
static int playlist_references_complete(const uint8_t *d, size_t n,
                                        const BdmvPlaylist *playlist)
{
    size_t pl = be32(d + 8), ext = be32(d + 16);
    if (!range_ok(pl, 10, n) || be16(d + pl + 8))
        return 0;
    for (size_t i = 0; i < playlist->nitems; i++) {
        size_t pos = playlist->items[i].offset;
        if (!range_ok(pos, 13, n) || (be16(d + pos + 11) & 0x10))
            return 0;
    }
    if (!ext)
        return 1;
    if (!range_ok(ext, 12, n))
        return 0;
    uint32_t len = be32(d + ext);
    if (len < 8 || !range_ok(ext + 4, len, n))
        return 0;
    size_t end = ext + 4 + len;
    unsigned count = d[ext + 11], subpath_count = 0;
    if (count > (end - (ext + 12)) / 12)
        return 0;
    for (unsigned i = 0; i < count; i++) {
        size_t e = ext + 12 + 12u * i;
        unsigned id1 = be16(d + e), id2 = be16(d + e + 2);
        uint32_t addr = be32(d + e + 4), size = be32(d + e + 8);
        if (addr > end - ext || size > end - ext - addr ||
            id1 != 2 || (id2 != 1 && id2 != 2))
            return 0;
        if (id2 != 2)
            continue;
        if (++subpath_count != 1 || size < 6)
            return 0;
        size_t start = ext + addr, limit = start + size, pos = start + 6;
        unsigned subpaths = be16(d + start + 4);
        size_t total = 0;
        for (unsigned j = 0; j < subpaths; j++) {
            if (!range_ok(pos, 10, limit))
                return 0;
            uint32_t sublen = be32(d + pos);
            if (sublen < 6 || sublen > limit - pos - 4 ||
                (d[pos + 5] != 8 && d[pos + 5] != 9))
                return 0;
            size_t subend = pos + 4 + sublen, p = pos + 10;
            unsigned items = d[pos + 9];
            for (unsigned k = 0; k < items; k++) {
                if (!range_ok(p, 30, subend))
                    return 0;
                unsigned itemlen = be16(d + p);
                if (itemlen < 28 || itemlen > subend - p - 2 ||
                    (d[p + 14] & 1))
                    return 0;
                unsigned sync = be16(d + p + 24);
                if (sync >= playlist->nitems ||
                    memcmp(d + p + 2, playlist->items[sync].dependent_clip, 5))
                    return 0;
                total++;
                p += 2 + itemlen;
            }
            if (p != subend)
                return 0;
            pos = subend;
        }
        if (total != playlist->nclips)
            return 0;
        while (pos < limit)
            if (d[pos++] != 0)
                return 0;
    }
    return 1;
}

/* ── title listing (teaching-droid/tsMuxer discTitles.cpp) ─────────── */

/* The fork selects titles from the playlists alone.  This is its
 * listDiscTitles() ported to the BDMV model, with non-3D playlists left out
 * whenever the image has a 3D playlist. */

typedef struct {
    char     clip[BDMV_ID_LEN];
    uint32_t in;
    uint32_t out;
} TitlePart;

typedef struct {
    BdmvPlaylist *p;
    size_t        order;
    double        seconds;
    double        footage;
    size_t        chapters;
    size_t        clips;
    int           has_audio;
    int           is_3d;
    size_t        unbroken;
    char         *items_key;
    char         *streams_key;
    char         *audio;
    TitlePart    *parts;
    size_t        nparts;
    char         *note;
    int           is_main;
    int           version_of;
    double       *vparts;
    char        **vclips;
    size_t        nvparts;
} Title;

typedef struct {
    Title **v;
    size_t  n;
    size_t  cap;
} TitleVec;

typedef struct {
    char  *s;
    size_t n;
    size_t cap;
} StrBuf;

static char *xstrdup(const char *s)
{
    size_t n = strlen(s) + 1;
    char *d = (char *)xmalloc(n);
    memcpy(d, s, n);
    return d;
}

static void sb_reserve(StrBuf *b, size_t extra)
{
    if (b->n + extra + 1 <= b->cap)
        return;
    while (b->n + extra + 1 > b->cap)
        b->cap = b->cap ? b->cap * 2 : 64;
    b->s = (char *)xrealloc(b->s, b->cap);
}

static void sb_put(StrBuf *b, const char *s)
{
    size_t n = strlen(s);
    sb_reserve(b, n);
    memcpy(b->s + b->n, s, n);
    b->n += n;
    b->s[b->n] = 0;
}

static void sb_printf(StrBuf *b, const char *fmt, ...)
{
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0)
        return;
    sb_reserve(b, (size_t)n);
    va_start(ap, fmt);
    vsnprintf(b->s + b->n, b->cap - b->n, fmt, ap);
    va_end(ap);
    b->n += (size_t)n;
}

static uint32_t item_out(const BdmvPlayItem *item)
{
    return item->out_time > item->in_time ? item->out_time : item->in_time;
}

static int item_equal(const BdmvPlayItem *a, const BdmvPlayItem *b)
{
    return strcmp(a->clip_id, b->clip_id) == 0 &&
           a->in_time == b->in_time && item_out(a) == item_out(b);
}

static int part_compare(const void *va, const void *vb)
{
    const TitlePart *a = (const TitlePart *)va;
    const TitlePart *b = (const TitlePart *)vb;
    int c = strcmp(a->clip, b->clip);

    if (c)
        return c;
    if (a->in != b->in)
        return a->in < b->in ? -1 : 1;
    if (a->out != b->out)
        return a->out < b->out ? -1 : 1;
    return 0;
}

static void title_compute_parts(Title *t)
{
    const BdmvPlaylist *p = t->p;
    size_t w = 0;

    t->parts = (TitlePart *)xcalloc(p->nitems ? p->nitems : 1,
                                    sizeof(*t->parts));
    for (size_t i = 0; i < p->nitems; i++) {
        memcpy(t->parts[i].clip, p->items[i].clip_id, BDMV_ID_LEN);
        t->parts[i].in = p->items[i].in_time;
        t->parts[i].out = item_out(&p->items[i]);
    }
    qsort(t->parts, p->nitems, sizeof(*t->parts), part_compare);

    for (size_t i = 0; i < p->nitems; i++) {
        TitlePart *part = &t->parts[i];
        if (w > 0 && strcmp(t->parts[w - 1].clip, part->clip) == 0 &&
            part->in <= t->parts[w - 1].out) {
            if (part->out > t->parts[w - 1].out)
                t->parts[w - 1].out = part->out;
        } else {
            t->parts[w++] = *part;
        }
    }
    t->nparts = w;

    double ticks = 0;
    for (size_t i = 0; i < w; i++)
        if (t->parts[i].out > t->parts[i].in)
            ticks += t->parts[i].out - t->parts[i].in;
    t->footage = ticks / 45000.0;
}

static char *title_items_key(const BdmvPlaylist *p)
{
    TitlePart *parts = (TitlePart *)xcalloc(p->nitems ? p->nitems : 1,
                                           sizeof(*parts));
    StrBuf b = {0};

    for (size_t i = 0; i < p->nitems; i++) {
        memcpy(parts[i].clip, p->items[i].clip_id, BDMV_ID_LEN);
        parts[i].in = p->items[i].in_time;
        parts[i].out = item_out(&p->items[i]);
    }
    qsort(parts, p->nitems, sizeof(*parts), part_compare);
    for (size_t i = 0; i < p->nitems; i++)
        sb_printf(&b, "%s:%u:%u;", parts[i].clip, parts[i].in, parts[i].out);
    free(parts);
    if (!b.s)
        return xstrdup("");
    return b.s;
}

static char *title_streams_key(const BdmvPlaylist *p)
{
    StrBuf b = {0};

    for (size_t i = 0; i < p->nitems; i++)
        for (size_t k = 0; k < p->items[i].nstreams; k++) {
            const BdmvStream *s = &p->items[i].streams[k];
            sb_printf(&b, "%d:%u:%s ", (int)s->coding_type, (unsigned)s->pid,
                      s->language);
        }
    if (!b.s)
        return xstrdup("");
    return b.s;
}

static int audio_has(const char *list, const char *code)
{
    char token[16];
    snprintf(token, sizeof(token), " %s ", code);
    return strstr(list, token) != NULL;
}

static char *title_audio(const BdmvPlaylist *p, int *has_audio)
{
    StrBuf b = {0};

    *has_audio = 0;
    sb_put(&b, " ");
    for (size_t i = 0; i < p->nitems; i++)
        for (size_t k = 0; k < p->items[i].nstreams; k++) {
            const BdmvStream *s = &p->items[i].streams[k];
            if (s->category != BDMV_STREAM_AUDIO)
                continue;
            *has_audio = 1;
            if (s->language[0] && !audio_has(b.s ? b.s : "", s->language))
                sb_printf(&b, "%s ", s->language);
        }
    if (!b.s)
        return xstrdup("");
    /* Trim the leading and trailing separator. */
    size_t n = b.n;
    while (n > 0 && b.s[n - 1] == ' ')
        n--;
    b.s[n] = 0;
    if (b.s[0] == ' ') {
        memmove(b.s, b.s + 1, n);
    }
    return b.s;
}

static size_t distinct_subtitles(const BdmvPlaylist *p)
{
    size_t count = 0;

    for (size_t i = 0; i < p->nsubs; i++) {
        int seen = 0;
        for (size_t k = 0; k < i; k++)
            if (p->subs[k].pid == p->subs[i].pid) {
                seen = 1;
                break;
            }
        if (!seen)
            count++;
    }
    return count;
}

static char *repeated_reason(const BdmvPlaylist *p)
{
    TitlePart *repeated;
    size_t nrepeated = 0, queued = 0;

    if (p->nitems < 3)
        return NULL;

    repeated = (TitlePart *)xcalloc(p->nitems, sizeof(*repeated));
    for (size_t i = 0; i < p->nitems;) {
        size_t j = i + 1;
        while (j < p->nitems && item_equal(&p->items[j], &p->items[i]))
            j++;
        if (j - i >= 3) {
            int known = 0;
            for (size_t k = 0; k < nrepeated; k++)
                if (strcmp(repeated[k].clip, p->items[i].clip_id) == 0 &&
                    repeated[k].in == p->items[i].in_time &&
                    repeated[k].out == item_out(&p->items[i])) {
                    known = 1;
                    break;
                }
            if (!known) {
                memcpy(repeated[nrepeated].clip, p->items[i].clip_id,
                       BDMV_ID_LEN);
                repeated[nrepeated].in = p->items[i].in_time;
                repeated[nrepeated].out = item_out(&p->items[i]);
                nrepeated++;
            }
            queued += j - i;
        }
        i = j;
    }
    free(repeated);

    if (queued * 10 < p->nitems * 9)
        return NULL;
    {
        char *note = (char *)xmalloc(128);
        if (nrepeated == 1)
            snprintf(note, 128, "one clip repeated %zu times", queued);
        else
            snprintf(note, 128, "%zu clips repeated over and over, %zu play "
                     "items in all", nrepeated, queued);
        return note;
    }
}

static int same_items_order(const BdmvPlaylist *a, const BdmvPlaylist *b)
{
    if (a->nitems != b->nitems)
        return 0;
    for (size_t i = 0; i < a->nitems; i++)
        if (!item_equal(&a->items[i], &b->items[i]))
            return 0;
    return 1;
}

static int same_clip_set(const BdmvPlaylist *a, const BdmvPlaylist *b)
{
    for (size_t i = 0; i < a->nitems; i++) {
        int found = 0;
        for (size_t k = 0; k < b->nitems; k++)
            if (strcmp(a->items[i].clip_id, b->items[k].clip_id) == 0) {
                found = 1;
                break;
            }
        if (!found)
            return 0;
    }
    for (size_t i = 0; i < b->nitems; i++) {
        int found = 0;
        for (size_t k = 0; k < a->nitems; k++)
            if (strcmp(b->items[i].clip_id, a->items[k].clip_id) == 0) {
                found = 1;
                break;
            }
        if (!found)
            return 0;
    }
    return 1;
}

static int title_has_clip(const BdmvPlaylist *p, const char *clip)
{
    for (size_t i = 0; i < p->nitems; i++)
        if (strcmp(p->items[i].clip_id, clip) == 0)
            return 1;
    return 0;
}

static double shared_footage(const Title *a, const Title *b)
{
    double ticks = 0;

    for (size_t i = 0; i < a->nparts; i++)
        for (size_t k = 0; k < b->nparts; k++) {
            if (strcmp(a->parts[i].clip, b->parts[k].clip) != 0)
                continue;
            uint32_t from = a->parts[i].in > b->parts[k].in
                          ? a->parts[i].in : b->parts[k].in;
            uint32_t to = a->parts[i].out < b->parts[k].out
                        ? a->parts[i].out : b->parts[k].out;
            if (to > from)
                ticks += to - from;
        }
    return ticks / 45000.0;
}

static void tv_push(TitleVec *v, Title *t)
{
    if (v->n == v->cap) {
        v->cap = v->cap ? v->cap * 2 : 16;
        v->v = (Title **)xrealloc(v->v, v->cap * sizeof(*v->v));
    }
    v->v[v->n++] = t;
}

static int tv_contains(const TitleVec *v, const Title *t)
{
    for (size_t i = 0; i < v->n; i++)
        if (v->v[i] == t)
            return 1;
    return 0;
}

static void stable_sort_range(TitleVec *v, size_t start,
                              int (*cmp)(const Title *, const Title *))
{
    for (size_t i = start + 1; i < v->n; i++) {
        Title *t = v->v[i];
        size_t k = i;
        while (k > start && cmp(v->v[k - 1], t) > 0) {
            v->v[k] = v->v[k - 1];
            k--;
        }
        v->v[k] = t;
    }
}

static void stable_sort_titles(TitleVec *v,
                               int (*cmp)(const Title *, const Title *))
{
    stable_sort_range(v, 0, cmp);
}

static int cmp_main_rank(const Title *a, const Title *b)
{
    if (a->has_audio != b->has_audio)
        return a->has_audio ? -1 : 1;
    if (a->footage != b->footage)
        return a->footage > b->footage ? -1 : 1;
    if (a->chapters != b->chapters)
        return a->chapters > b->chapters ? -1 : 1;
    return 0;
}

static int cmp_name(const Title *a, const Title *b)
{
    return strcmp(a->p->id, b->p->id);
}

static int cmp_other(const Title *a, const Title *b)
{
    long long sa = (long long)(a->seconds + 0.5);
    long long sb = (long long)(b->seconds + 0.5);
    if (sa != sb)
        return sa > sb ? -1 : 1;
    return strcmp(a->p->id, b->p->id);
}

static int cmp_chapters(const Title *a, const Title *b)
{
    if (a->chapters != b->chapters)
        return a->chapters > b->chapters ? -1 : 1;
    return 0;
}

static char *title_note(const char *fmt, ...)
{
    va_list ap;
    int n;
    char *s;

    va_start(ap, fmt);
    n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    s = (char *)xmalloc((size_t)(n < 0 ? 1 : n) + 1);
    va_start(ap, fmt);
    vsnprintf(s, (size_t)(n < 0 ? 1 : n) + 1, fmt, ap);
    va_end(ap);
    return s;
}

static char *minutes_text(double seconds)
{
    long long s = (long long)(seconds + 0.5);
    char *out = (char *)xmalloc(48);

    if (s % 60 == 0)
        snprintf(out, 48, "%lld %s", s / 60, s == 60 ? "minute" : "minutes");
    else
        snprintf(out, 48, "%lld seconds", s);
    return out;
}

static void title_init(Title *t, BdmvPlaylist *p, size_t order)
{
    memset(t, 0, sizeof(*t));
    t->p = p;
    t->order = order;
    t->seconds = p->duration_ticks / 45000.0;
    t->chapters = p->nmarks;
    t->clips = p->nitems;
    t->is_3d = p->is_3d;
    t->audio = title_audio(p, &t->has_audio);
    title_compute_parts(t);
    for (size_t i = 1; i < p->nitems; i++)
        if (p->items[i].connection_condition == 5 ||
            p->items[i].connection_condition == 6)
            t->unbroken++;
    t->items_key = title_items_key(p);
    t->streams_key = title_streams_key(p);
}

static void title_free(Title *t)
{
    free(t->items_key);
    free(t->streams_key);
    free(t->audio);
    free(t->parts);
    free(t->note);
    for (size_t i = 0; i < t->nvparts; i++)
        free(t->vclips[i]);
    free(t->vclips);
    free(t->vparts);
    memset(t, 0, sizeof(*t));
}

/* A version of a main title: where in its own time it plays clips the main
 * title does not play, and those clips there. */
static void version_parts(Title *p, const BdmvPlaylist *main)
{
    double at = 0;

    for (size_t k = 0; k < p->p->nitems; k++) {
        const BdmvPlayItem *it = &p->p->items[k];
        double length = (double)(item_out(it) - it->in_time) / 45000.0;

        if (!title_has_clip(main, it->clip_id)) {
            if (k > 0 && !title_has_clip(main, p->p->items[k - 1].clip_id) &&
                p->nvparts > 0) {
                p->vparts[p->nvparts * 2 - 1] = at + length;
                {
                    size_t need = strlen(p->vclips[p->nvparts - 1]) +
                                  strlen(it->clip_id) + 8;
                    char *joined = (char *)xmalloc(need);
                    snprintf(joined, need, "%s+%s.m2ts",
                             p->vclips[p->nvparts - 1], it->clip_id);
                    free(p->vclips[p->nvparts - 1]);
                    p->vclips[p->nvparts - 1] = joined;
                }
            } else {
                p->vparts = (double *)xrealloc(
                    p->vparts, (p->nvparts + 1) * 2 * sizeof(*p->vparts));
                p->vclips = (char **)xrealloc(
                    p->vclips, (p->nvparts + 1) * sizeof(*p->vclips));
                p->vparts[p->nvparts * 2] = at;
                p->vparts[p->nvparts * 2 + 1] = at + length;
                p->vclips[p->nvparts] = title_note("%s.m2ts", it->clip_id);
                p->nvparts++;
            }
        }
        at += length;
    }
}

static BdmvTitles *build_titles(Bdmv *b, double min_seconds, int all)
{
    size_t n = b->nplaylists;
    Title *list = (Title *)xcalloc(n ? n : 1, sizeof(*list));
    TitleVec left = {0}, titles = {0}, short_ones = {0};
    TitleVec mains = {0}, others = {0}, others_sorted = {0}, final = {0};
    TitleVec *versions = NULL;
    TitleVec *groups = NULL;
    int any_3d = 0;
    int min_applied = 1;
    BdmvTitles *out = (BdmvTitles *)xcalloc(1, sizeof(*out));

    for (size_t i = 0; i < n; i++) {
        title_init(&list[i], &b->playlists[i], i);
        if (list[i].is_3d)
            any_3d = 1;
    }

    /* 1. Playlists that are no title, each with the reason. */
    for (size_t i = 0; i < n; i++) {
        Title *t = &list[i];
        if (any_3d && !t->is_3d) {
            t->note = xstrdup("not 3D");
            continue;
        }
        t->note = repeated_reason(t->p);
        if (!t->note && t->clips >= 100 && t->seconds / (double)t->clips < 60)
            t->note = title_note("%zu short pieces", t->clips);
        if (!t->note)
            tv_push(&left, t);
    }

    /* 2. Copies: same play items in any order and the same streams. */
    {
        int *used = (int *)xcalloc(left.n ? left.n : 1, sizeof(*used));
        for (size_t i = 0; i < left.n; i++) {
            TitleVec group = {0};
            Title *kept;
            if (used[i])
                continue;
            tv_push(&group, left.v[i]);
            used[i] = 1;
            for (size_t k = i + 1; k < left.n; k++) {
                if (used[k])
                    continue;
                if (strcmp(left.v[i]->items_key, left.v[k]->items_key) == 0 &&
                    strcmp(left.v[i]->streams_key, left.v[k]->streams_key) == 0) {
                    tv_push(&group, left.v[k]);
                    used[k] = 1;
                }
            }
            if (group.n < 2) {
                free(group.v);
                continue;
            }
            kept = group.v[0];
            for (size_t k = 1; k < group.n; k++)
                if (group.v[k]->unbroken > kept->unbroken)
                    kept = group.v[k];
            for (size_t k = 0; k < group.n; k++) {
                Title *t = group.v[k];
                if (t == kept)
                    continue;
                free(t->note);
                if (!same_items_order(t->p, kept->p))
                    t->note = title_note("the same clips as %s in another "
                                         "order", kept->p->id);
                else if (!t->p->marks_key || !kept->p->marks_key ||
                         strcmp(t->p->marks_key, kept->p->marks_key) != 0)
                    t->note = title_note("the same as %s with other chapter "
                                         "marks", kept->p->id);
                else
                    t->note = title_note("the same as %s", kept->p->id);
            }
            free(group.v);
        }
        free(used);
    }

    /* 3. The minimum length. */
    for (size_t i = 0; i < left.n; i++) {
        Title *t = left.v[i];
        if (t->note)
            continue;
        if (t->seconds < min_seconds)
            tv_push(&short_ones, t);
        else
            tv_push(&titles, t);
    }
    if (titles.n == 0 && short_ones.n > 0) {
        min_applied = 0;
        for (size_t i = 0; i < short_ones.n; i++)
            tv_push(&titles, short_ones.v[i]);
        short_ones.n = 0;
    }

    /* 4. Sound first, then footage, then chapters. */
    stable_sort_titles(&titles, cmp_main_rank);

    /* 5. Main titles and their versions. */
    if (titles.n > 0) {
        versions = (TitleVec *)xcalloc(titles.n, sizeof(*versions));
        tv_push(&mains, titles.v[0]);
        for (size_t i = 1; i < titles.n; i++) {
            Title *t = titles.v[i];
            size_t found = SIZE_MAX;
            for (size_t m = 0; m < mains.n; m++) {
                Title *main = mains.v[m];
                if (shared_footage(t, main) >= 0.5 * t->footage &&
                    t->footage >= 0.75 * main->footage) {
                    found = m;
                    break;
                }
            }
            if (found != SIZE_MAX)
                tv_push(&versions[found], t);
            else if (t->footage >= 0.75 * mains.v[0]->footage &&
                     t->footage >= 900 &&
                     (t->has_audio || !mains.v[0]->has_audio))
                tv_push(&mains, t);
            else
                tv_push(&others, t);
        }

        {
            int episodes = mains.v[0]->footage - mains.v[mains.n - 1]->footage
                           <= 180;
            /* The fork keeps the main film first unless all mains are of one
             * length, then it orders every main title by name. */
            stable_sort_range(&mains, episodes ? 0 : 1, cmp_name);
        }

        stable_sort_titles(&others, cmp_other);

        /* Titles with the same play items stay together, most chapters
         * first. */
        groups = (TitleVec *)xcalloc(others.n ? others.n : 1,
                                     sizeof(*groups));
        {
            size_t ngroups = 0;
            for (size_t i = 0; i < others.n; i++) {
                size_t g;
                for (g = 0; g < ngroups; g++)
                    if (same_items_order(groups[g].v[0]->p, others.v[i]->p))
                        break;
                if (g == ngroups)
                    memset(&groups[ngroups++], 0, sizeof(*groups));
                tv_push(&groups[g], others.v[i]);
            }
            for (size_t g = 0; g < ngroups; g++) {
                stable_sort_titles(&groups[g], cmp_chapters);
                for (size_t i = 0; i < groups[g].n; i++)
                    tv_push(&others_sorted, groups[g].v[i]);
            }
        }

        /* 6. Build the final list, main film first. */
        for (size_t m = 0; m < mains.n; m++) {
            Title *main = mains.v[m];
            int number;
            size_t first_version;

            free(main->note);
            main->note = xstrdup("main film");
            main->is_main = 1;
            tv_push(&final, main);
            number = (int)final.n;
            first_version = final.n;

            for (size_t v = 0; v < versions[m].n; v++) {
                Title *t = versions[m].v[v];
                size_t own = 0;
                size_t same = SIZE_MAX;
                int same_clips = same_clip_set(t->p, main->p);

                for (size_t k = 0; k < t->p->nitems; k++)
                    if (!title_has_clip(main->p, t->p->items[k].clip_id))
                        own++;
                for (size_t k = first_version; k < final.n; k++)
                    if (same_items_order(final.v[k]->p, t->p)) {
                        same = k;
                        break;
                    }

                free(t->note);
                if (same_items_order(t->p, main->p))
                    t->note = title_note("version of title %d: the same clips, "
                                         "other audio or subtitles", number);
                else if (same != SIZE_MAX)
                    t->note = title_note("version of title %d: the same clips "
                                         "as title %zu, other audio or "
                                         "subtitles", number, same + 1);
                else if (same_clips)
                    t->note = title_note("version of title %d: the same clips, "
                                         "other parts of them", number);
                else if (own == 0)
                    t->note = title_note("version of title %d: a part of its "
                                         "clips", number);
                else {
                    version_parts(t, main->p);
                    t->version_of = number;
                    t->note = title_note("version of title %d, %zu of %zu "
                                         "%s differ", number, own,
                                         t->p->nitems,
                                         t->p->nitems == 1 ? "clip" : "clips");
                }
                tv_push(&final, t);
            }
        }
        {
            size_t first_other = final.n;
            for (size_t i = 0; i < others_sorted.n; i++)
                tv_push(&final, others_sorted.v[i]);
            for (size_t i = first_other; i < final.n; i++)
                for (size_t k = 0; k < i; k++)
                    if (same_items_order(final.v[k]->p, final.v[i]->p)) {
                        free(final.v[i]->note);
                        final.v[i]->note = title_note(
                            "the same clips as title %zu, other audio or "
                            "subtitles", k + 1);
                        break;
                    }
        }
        out->main_titles = (int)mains.n;
    }

    if (all) {
        /* The fork's --all-playlists: left out and short playlists follow as
         * titles, with their reason. */
        for (size_t i = 0; i < n; i++)
            if (list[i].note && !tv_contains(&final, &list[i]))
                tv_push(&final, &list[i]);
        for (size_t i = 0; i < short_ones.n; i++) {
            char *under = minutes_text(min_seconds);
            free(short_ones.v[i]->note);
            short_ones.v[i]->note = title_note("under %s", under);
            free(under);
            tv_push(&final, short_ones.v[i]);
        }
    }

    out->min_seconds = min_seconds;
    out->min_applied = min_applied;
    out->ntitles = final.n;
    out->titles = (BdmvTitle *)xcalloc(final.n ? final.n : 1,
                                       sizeof(*out->titles));
    for (size_t i = 0; i < final.n; i++) {
        Title *t = final.v[i];
        BdmvTitle *d = &out->titles[i];
        memcpy(d->id, t->p->id, BDMV_ID_LEN);
        d->playlist_index = t->order;
        d->number = (int)i + 1;
        d->is_main = t->is_main;
        d->seconds = t->seconds;
        d->footage = t->footage;
        d->chapters = t->chapters;
        d->clips = t->clips;
        d->has_audio = t->has_audio;
        d->is_3d = t->is_3d;
        d->planes = t->p->plane_count;
        d->subtitle_tracks = distinct_subtitles(t->p);
        d->audio = t->audio;
        d->note = t->note;
        d->version_of = t->version_of;
        d->version_parts = t->vparts;
        d->version_clips = t->vclips;
        d->nversion_parts = t->nvparts;
        t->audio = NULL;
        t->note = NULL;
        t->vparts = NULL;
        t->vclips = NULL;
        t->nvparts = 0;
    }

    for (size_t i = 0; i < n; i++)
        title_free(&list[i]);
    free(list);
    free(left.v);
    free(titles.v);
    free(short_ones.v);
    free(mains.v);
    free(others.v);
    free(others_sorted.v);
    free(final.v);
    if (versions) {
        for (size_t i = 0; titles.n > i; i++)
            free(versions[i].v);
        free(versions);
    }
    if (groups) {
        for (size_t i = 0; i < others.n; i++)
            free(groups[i].v);
        free(groups);
    }
    return out;
}

BdmvTitles *bdmv_titles(Bdmv *b, double min_seconds, int all)
{
    if (!b)
        return NULL;
    return build_titles(b, min_seconds, all);
}

void bdmv_titles_free(BdmvTitles *t)
{
    if (!t)
        return;
    for (size_t i = 0; i < t->ntitles; i++) {
        free(t->titles[i].audio);
        free(t->titles[i].note);
        free(t->titles[i].version_parts);
        for (size_t k = 0; k < t->titles[i].nversion_parts; k++)
            free(t->titles[i].version_clips[k]);
        free(t->titles[i].version_clips);
    }
    free(t->titles);
    free(t);
}

BdmvPlaylist *bdmv_probable_playlist(Bdmv *b)
{
    BdmvTitles *t;
    BdmvPlaylist *p = NULL;

    if (!b)
        return NULL;
    t = bdmv_titles(b, 120, 0);
    if (t && t->ntitles > 0)
        p = bdmv_playlist_at(b, t->titles[0].playlist_index);
    bdmv_titles_free(t);
    return p;
}

/* ── open/close ───────────────────────────────────────────────────── */

static int name_compare(const void *a, const void *b)
{
    return strcmp((const char *)a, (const char *)b);
}

static void select_main_playlist(Bdmv *b)
{
    BdmvPlaylist *p = bdmv_probable_playlist(b);

    b->main_playlist = p && b->nplaylists
                     ? (size_t)(p - b->playlists) : 0;
}

Bdmv *bdmv_open(Udf *udf)
{
    Bdmv *b;
    UdfNode *dir;
    UdfDirEntry *entries = NULL;
    size_t count = 0;
    char (*names)[256] = NULL;
    size_t nnames = 0;

    b = (Bdmv *)xcalloc(1, sizeof(*b));
    b->udf = udf;
    b->playlist_inventory_complete = 1;

    dir = udf_lookup(udf, "BDMV/PLAYLIST");
    if (!dir)
        pf_fatal("BDMV: the image has no BDMV/PLAYLIST directory");
    if (udf_list_strict(udf, dir, &entries, &count) != 0) {
        b->playlist_inventory_complete = 0;
        if (udf_list(udf, dir, &entries, &count) != 0) {
            udf_node_free(dir);
            pf_fatal("BDMV: cannot read BDMV/PLAYLIST");
        }
    }

    names = (char (*)[256])xcalloc(count ? count : 1, 256);
    for (size_t i = 0; i < count; i++) {
        if (!has_suffix(entries[i].name, ".mpls"))
            continue;
        if (entries[i].is_dir) {
            b->playlist_inventory_complete = 0;
            continue;
        }
        if (strlen(entries[i].name) != 10)
            b->playlist_inventory_complete = 0;
        else
            for (int j = 0; j < 5; j++)
                if (entries[i].name[j] < '0' || entries[i].name[j] > '9')
                    b->playlist_inventory_complete = 0;
        snprintf(names[nnames], 256, "%s", entries[i].name);
        nnames++;
    }
    qsort(names, nnames, 256, name_compare);

    for (size_t i = 0; i < nnames; i++) {
        char path[160];
        char backup[160];
        UdfNode *node, *backup_node;
        uint64_t size;
        uint8_t *data;
        BdmvPlaylist playlist;

        snprintf(path, sizeof(path), "BDMV/PLAYLIST/%s", names[i]);
        node = udf_lookup(udf, path);
        if (!node)
            continue;
        size = udf_node_size(node);
        if (size < 20 || size > BDMV_META_LIMIT) {
            pf_warn("BDMV: skipping playlist '%s' with unusable size", names[i]);
            udf_node_free(node);
            continue;
        }
        data = (uint8_t *)xmalloc((size_t)size);
        if (udf_node_read(udf, node, 0, data, (size_t)size) != 0) {
            pf_warn("BDMV: cannot read playlist '%s'", names[i]);
            free(data);
            udf_node_free(node);
            continue;
        }

        memset(&playlist, 0, sizeof(playlist));
        playlist.mpls = node;
        snprintf(playlist.id, sizeof(playlist.id), "%.5s", names[i]);

        if (!parse_playlist(b, &playlist, data, (size_t)size)) {
            pf_warn("BDMV: skipping malformed playlist '%s'", names[i]);
            udf_node_free(node);
            free(data);
            continue;
        }
        if (!playlist_references_complete(data, (size_t)size, &playlist))
            b->playlist_inventory_complete = 0;
        free(data);

        snprintf(backup, sizeof(backup), "BDMV/BACKUP/PLAYLIST/%s", names[i]);
        backup_node = udf_lookup(udf, backup);
        playlist.mpls_backup = backup_node;

        if (b->nplaylists == b->playlist_cap) {
            b->playlist_cap = b->playlist_cap ? b->playlist_cap * 2 : 8;
            b->playlists = (BdmvPlaylist *)xrealloc(
                b->playlists, b->playlist_cap * sizeof(*b->playlists));
        }
        b->playlists[b->nplaylists++] = playlist;
    }

    if (b->nplaylists != nnames)
        b->playlist_inventory_complete = 0;
    for (size_t i = 0; i < b->nplaylists; i++)
        for (size_t j = 0; j < i; j++)
            if (!strcmp(b->playlists[i].id, b->playlists[j].id))
                b->playlist_inventory_complete = 0;
    free(names);
    if (entries)
        udf_dir_free(entries);
    udf_node_free(dir);

    if (b->nplaylists == 0)
        pf_fatal("BDMV: the image has no readable playlists");

    select_main_playlist(b);
    return b;
}

static void reload_node(Bdmv *b, UdfNode *n)
{
    if (n)
        udf_node_reload(b->udf, n);
}

void bdmv_reload_nodes(Bdmv *b)
{
    for (size_t i = 0; i < b->nplaylists; i++) {
        BdmvPlaylist *p = &b->playlists[i];
        reload_node(b, p->mpls);
        reload_node(b, p->mpls_backup);
        for (size_t c = 0; c < p->nclips; c++) {
            reload_node(b, p->clips[c].base_m2ts);
            reload_node(b, p->clips[c].dependent_m2ts);
            reload_node(b, p->clips[c].ssif);
        }
    }
    for (size_t i = 0; i < b->nclips; i++)
        reload_node(b, b->clips[i]->clpi);
}

void bdmv_close(Bdmv *b)
{
    if (!b)
        return;
    for (size_t i = 0; i < b->nplaylists; i++) {
        free_playlist_contents(&b->playlists[i]);
        udf_node_free(b->playlists[i].mpls);
        udf_node_free(b->playlists[i].mpls_backup);
    }
    free(b->playlists);

    for (size_t i = 0; i < b->nclips; i++) {
        free_clip_contents(b->clips[i]);
        udf_node_free(b->clips[i]->clpi);
        free(b->clips[i]);
    }
    free(b->clips);
    free(b);
}

size_t bdmv_playlist_count(const Bdmv *b)
{
    return b ? b->nplaylists : 0;
}

int bdmv_playlist_inventory_complete(const Bdmv *b)
{
    return b && b->playlist_inventory_complete;
}

BdmvPlaylist *bdmv_playlist_at(Bdmv *b, size_t index)
{
    if (!b || index >= b->nplaylists)
        return NULL;
    return &b->playlists[index];
}

BdmvPlaylist *bdmv_find_playlist(Bdmv *b, const char *id)
{
    if (!b || !id)
        return NULL;
    for (size_t i = 0; i < b->nplaylists; i++)
        if (strcmp(b->playlists[i].id, id) == 0)
            return &b->playlists[i];
    return NULL;
}

BdmvPlaylist *bdmv_main_playlist(Bdmv *b)
{
    if (!b || b->nplaylists == 0)
        return NULL;
    return &b->playlists[b->main_playlist];
}
