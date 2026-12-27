/*
 * Read-only UDF 2.50/2.60 reader for Blu-ray images.
 *
 * The layout used here is the ECMA-167 volume structure with the UDF
 * metadata partition extension that Blu-ray images use.  File entries are
 * turned into physical image extents as soon as they are loaded, so callers
 * never need to know about logical blocks or partition maps.
 */
#include "udf.h"
#include "pf.h"

#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>

#define UDF_BLOCK       2048u
/* AD extent lengths use 30 bits, so long physical runs must be split. */
#define UDF_MAX_EXTENT  0x3FFFFE00ULL
#define UDF_TAG_PVD     1u
#define UDF_TAG_AVDP    2u
#define UDF_TAG_USD     4u
#define UDF_TAG_PD      5u
#define UDF_TAG_LVD     6u
#define UDF_TAG_IUVD    7u
#define UDF_TAG_TD      8u
#define UDF_TAG_FSD     256u
#define UDF_TAG_FID     257u
#define UDF_TAG_AED     258u
#define UDF_TAG_FE      261u
#define UDF_TAG_EFE     266u
#define UDF_TAG_LVID    9u

#define UDF_MAX_MAPS    16
#define UDF_MAX_PARTS   32

typedef struct {
    uint32_t lbn;
    uint32_t blocks;
} UdfMetaExtent;

typedef struct {
    int      kind;          /* 0 = physical, 1 = metadata */
    uint16_t part;
    int      phys_ref;
    uint32_t meta_lbn;
    uint32_t mirror_lbn;
    UdfMetaExtent *ext;
    size_t   next;
    size_t   ext_cap;
    UdfMetaExtent *mirror;
    size_t   nmirror;
    size_t   mirror_cap;
    uint64_t blocks;        /* metadata partition blocks (kind 1) */
    uint64_t free_lbn;      /* first unused metadata block */
    uint64_t free_end;      /* end of the unused range */
    uint32_t alloc_unit;    /* metadata allocation unit, in blocks */
    uint32_t align_unit;    /* metadata alignment unit, in blocks */
} UdfMap;

typedef struct {
    int      valid;
    uint32_t start;
    uint32_t length;
} UdfPart;

struct UdfNode {
    uint16_t ref;
    uint32_t lbn;
    uint8_t  file_type;
    uint8_t  is_dir;
    uint64_t size;
    char     name[256];
    uint8_t *embedded;
    PfExtent *ext;
    size_t    next;
    size_t    ext_cap;
    uint64_t  logical;
};

struct Udf {
    PfImage *img;
    uint64_t img_size;

    UdfMap   maps[UDF_MAX_MAPS];
    size_t   nmaps;
    UdfPart  parts[UDF_MAX_PARTS];

    uint16_t fsd_ref;
    uint32_t fsd_lbn;
    UdfNode *root;

    uint32_t pd_sectors[64];   /* sectors holding partition descriptors */
    size_t   npd;
    uint32_t vds_loc, vds_len;
    uint32_t res_loc, res_len;
    uint32_t avdp_sec;
    uint32_t lvid_loc[2];      /* logical volume integrity sequence */
    uint32_t lvid_len[2];
    size_t   nlvid;

    int      in_grow;

    char     volume_id[128];
    char     version[16];
    int      encrypted;
    char     encryption_reason[128];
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

static uint16_t le16(const uint8_t *b) { return (uint16_t)(b[0] | (b[1] << 8)); }
static uint32_t le32(const uint8_t *b)
{
    return (uint32_t)b[0] | ((uint32_t)b[1] << 8) |
           ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
}
static uint64_t le64(const uint8_t *b)
{
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--)
        v = (v << 8) | b[i];
    return v;
}

static uint16_t tag_id(const uint8_t *b)
{
    return le16(b);
}

/* Read one 2048-byte block.  A short final block is zero filled. */
static int read_sector(Udf *u, uint64_t sec, uint8_t *out)
{
    uint64_t off = sec * UDF_BLOCK;
    if (off >= u->img_size)
        return -1;
    size_t n = (size_t)(u->img_size - off);
    if (n > UDF_BLOCK)
        n = UDF_BLOCK;
    memset(out, 0, UDF_BLOCK);
    return pf_image_read(u->img, off, out, n);
}

static void append_meta_extent(UdfMap *m, int mirror, uint32_t lbn, uint32_t blocks)
{
    UdfMetaExtent **arr = mirror ? &m->mirror : &m->ext;
    size_t *count = mirror ? &m->nmirror : &m->next;
    size_t *cap = mirror ? &m->mirror_cap : &m->ext_cap;

    if (blocks == 0)
        return;
    if (*count == *cap) {
        *cap = *cap ? *cap * 2 : 16;
        *arr = (UdfMetaExtent *)xrealloc(*arr, *cap * sizeof(**arr));
    }
    (*arr)[*count].lbn = lbn;
    (*arr)[*count].blocks = blocks;
    (*count)++;
}

static int meta_resolve(Udf *u, UdfMap *m, uint64_t lbn, int mirror, uint64_t *sec)
{
    UdfMetaExtent *e = mirror ? m->mirror : m->ext;
    size_t n = mirror ? m->nmirror : m->next;
    for (size_t i = 0; i < n; i++) {
        if (lbn < e[i].blocks) {
            if (m->part >= UDF_MAX_PARTS || !u->parts[m->part].valid)
                pf_fatal("UDF: metadata partition %u has no physical map", m->part);
            uint64_t s = (uint64_t)u->parts[m->part].start + e[i].lbn + lbn;
            if (e[i].lbn + lbn >= u->parts[m->part].length)
                return 0;
            *sec = s;
            return 1;
        }
        lbn -= e[i].blocks;
    }
    return 0;
}

/* Absolute image sector for a logical block in a partition reference. */
static uint64_t part_sector(Udf *u, int ref, uint32_t lbn)
{
    if (ref < 0 || (size_t)ref >= u->nmaps)
        pf_fatal("UDF: partition reference %d does not exist", ref);
    UdfMap *m = &u->maps[ref];
    if (m->kind == 0) {
        if (m->part >= UDF_MAX_PARTS || !u->parts[m->part].valid)
            pf_fatal("UDF: partition %u is not defined", m->part);
        if (lbn >= u->parts[m->part].length)
            pf_fatal("UDF: block %u is outside partition %u", lbn, m->part);
        return (uint64_t)u->parts[m->part].start + lbn;
    }

    uint64_t sec = 0;
    if (meta_resolve(u, m, lbn, 0, &sec))
        return sec;
    if (m->nmirror && meta_resolve(u, m, lbn, 1, &sec))
        return sec;
    pf_fatal("UDF: metadata block %u is outside the metadata partition", lbn);
}

static int name_eq(const char *a, const char *b)
{
    while (*a && *b) {
        unsigned char ca = (unsigned char)*a++;
        unsigned char cb = (unsigned char)*b++;
        if (ca >= 'A' && ca <= 'Z') ca = (unsigned char)(ca + 32);
        if (cb >= 'A' && cb <= 'Z') cb = (unsigned char)(cb + 32);
        if (ca != cb)
            return 0;
    }
    return *a == 0 && *b == 0;
}

static size_t utf8_put(char *dst, size_t cap, uint32_t cp)
{
    if (cp < 0x80) {
        if (cap < 1) return 0;
        dst[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800) {
        if (cap < 2) return 0;
        dst[0] = (char)(0xC0 | (cp >> 6));
        dst[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        if (cap < 3) return 0;
        dst[0] = (char)(0xE0 | (cp >> 12));
        dst[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        dst[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    if (cap < 4) return 0;
    dst[0] = (char)(0xF0 | (cp >> 18));
    dst[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    dst[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    dst[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

/* Decode a UDF compressed Unicode string into UTF-8. */
static void decode_name(const uint8_t *raw, size_t len, char *out, size_t cap)
{
    size_t n = 0;
    if (cap == 0)
        return;
    out[0] = 0;
    if (len == 0)
        return;

    if (raw[0] == 16) {
        size_t i = 1;
        while (i + 1 < len && n + 4 < cap) {
            uint32_t cp = ((uint32_t)raw[i] << 8) | raw[i + 1];
            i += 2;
            if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < len) {
                uint32_t lo = ((uint32_t)raw[i] << 8) | raw[i + 1];
                if (lo >= 0xDC00 && lo <= 0xDFFF) {
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    i += 2;
                } else {
                    cp = 0xFFFD;
                }
            } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                cp = 0xFFFD;
            }
            size_t got = utf8_put(out + n, cap - n - 1, cp);
            if (!got)
                break;
            n += got;
        }
    } else {
        size_t start = (raw[0] == 8 || raw[0] == 254 || raw[0] == 255) ? 1 : 0;
        for (size_t i = start; i < len && n + 1 < cap; i++)
            out[n++] = (char)raw[i];
    }
    out[n] = 0;
}

static int strict_fid_name(const uint8_t *raw, size_t len)
{
    if (len < 2)
        return 0;
    if (raw[0] == 8) {
        for (size_t i = 1; i < len; i++)
            if (!raw[i] || raw[i] == '/' || raw[i] >= 0x80)
                return 0;
        return len <= 256;
    }
    if (raw[0] != 16 || !(len & 1))
        return 0;
    size_t utf8 = 0;
    for (size_t i = 1; i < len; i += 2) {
        uint32_t cp = ((uint32_t)raw[i] << 8) | raw[i + 1];
        if (!cp || cp == '/')
            return 0;
        if (cp >= 0xd800 && cp <= 0xdbff) {
            if (i + 3 >= len)
                return 0;
            uint32_t lo = ((uint32_t)raw[i + 2] << 8) | raw[i + 3];
            if (lo < 0xdc00 || lo > 0xdfff)
                return 0;
            cp = 0x10000 + ((cp - 0xd800) << 10) + lo - 0xdc00;
            i += 2;
        } else if (cp >= 0xdc00 && cp <= 0xdfff) {
            return 0;
        }
        utf8 += cp < 0x80 ? 1 : cp < 0x800 ? 2 : cp < 0x10000 ? 3 : 4;
        if (utf8 > 251)
            return 0;
    }
    return 1;
}

static void decode_dstring(const uint8_t *b, size_t n, char *out, size_t cap)
{
    size_t len = n ? b[n - 1] : 0;
    if (len > n - 1)
        len = n - 1;
    decode_name(b, len, out, cap);
}

/* ── metadata file extents ───────────────────────────────────────────── */

typedef struct {
    uint8_t *data;
    size_t   len;
} AdBlock;

static int follow_aed(Udf *u, int ref, uint32_t lbn, AdBlock *cur)
{
    uint8_t blk[UDF_BLOCK];
    uint64_t sec = part_sector(u, ref, lbn);
    if (read_sector(u, sec, blk) != 0 || tag_id(blk) != UDF_TAG_AED)
        return 0;
    uint32_t len = le32(blk + 20);
    if (len > UDF_BLOCK - 24)
        return 0;
    uint8_t *next = (uint8_t *)xmalloc(len);
    memcpy(next, blk + 24, len);
    free(cur->data);
    cur->data = next;
    cur->len = len;
    return 1;
}

static void collect_meta_extents(Udf *u, int ref, uint32_t lbn, UdfMap *m, int mirror)
{
    uint8_t blk[UDF_BLOCK];
    uint64_t sec = part_sector(u, ref, lbn);
    if (read_sector(u, sec, blk) != 0)
        pf_fatal("UDF: cannot read metadata file entry at block %u", lbn);
    uint16_t tag = tag_id(blk);
    if (tag != UDF_TAG_FE && tag != UDF_TAG_EFE)
        pf_fatal("UDF: metadata file entry has tag %u", tag);

    size_t hdr = (tag == UDF_TAG_FE) ? 176 : 216;
    size_t ea = (tag == UDF_TAG_FE) ? le32(blk + 168) : le32(blk + 208);
    size_t lad = (tag == UDF_TAG_FE) ? le32(blk + 172) : le32(blk + 212);
    uint16_t alloc = (uint16_t)(le16(blk + 34) & 7);

    if (alloc != 0 && alloc != 1)
        pf_fatal("UDF: metadata file uses unsupported allocation type %u", alloc);
    if (hdr + ea + lad > UDF_BLOCK)
        pf_fatal("UDF: metadata file entry is too large");

    AdBlock cur;
    cur.len = lad;
    cur.data = (uint8_t *)xmalloc(lad);
    memcpy(cur.data, blk + hdr + ea, lad);

    size_t adsize = (alloc == 0) ? 8 : 16;
    int guard = 0;
    for (;;) {
        int cont = 0;
        int cont_ref = ref;
        uint32_t cont_lbn = 0;
        if (++guard > 4096) {
            free(cur.data);
            pf_fatal("UDF: metadata allocation chain is too long");
        }
        for (size_t o = 0; o + adsize <= cur.len; o += adsize) {
            uint32_t w = le32(cur.data + o);
            uint32_t type = w >> 30;
            uint32_t len = w & 0x3FFFFFFFu;
            uint32_t albn = le32(cur.data + o + 4);
            if (type == 3) {
                cont = 1;
                cont_lbn = albn;
                if (alloc == 1)
                    cont_ref = (int)le16(cur.data + o + 8);
                break;
            }
            if (type == 2)
                continue;
            if (len)
                append_meta_extent(m, mirror, albn,
                                   (len + UDF_BLOCK - 1) / UDF_BLOCK);
        }
        if (!cont)
            break;
        if (!follow_aed(u, cont_ref, cont_lbn, &cur)) {
            free(cur.data);
            pf_fatal("UDF: metadata allocation extent descriptor not found");
        }
    }
    free(cur.data);
}

static void setup_metadata_maps(Udf *u)
{
    for (size_t i = 0; i < u->nmaps; i++) {
        UdfMap *m = &u->maps[i];
        if (m->kind != 1)
            continue;

        int phys = -1;
        for (size_t j = 0; j < u->nmaps; j++) {
            if (u->maps[j].kind == 0 && u->maps[j].part == m->part) {
                phys = (int)j;
                break;
            }
        }
        if (phys < 0)
            pf_fatal("UDF: metadata partition %u has no physical partition map", m->part);
        m->phys_ref = phys;

        collect_meta_extents(u, phys, m->meta_lbn, m, 0);
        if (m->next == 0)
            pf_fatal("UDF: metadata file has no extents");
        m->blocks = 0;
        for (size_t k = 0; k < m->next; k++)
            m->blocks += m->ext[k].blocks;
        m->free_lbn = m->blocks;
        m->free_end = m->blocks;
        if (m->mirror_lbn != UINT32_MAX) {
            int mirror_ok = 0;
            if (m->part < UDF_MAX_PARTS && u->parts[m->part].valid &&
                m->mirror_lbn < u->parts[m->part].length) {
                uint8_t blk[UDF_BLOCK];
                uint64_t sec = (uint64_t)u->parts[m->part].start + m->mirror_lbn;
                if (read_sector(u, sec, blk) == 0) {
                    uint16_t tag = tag_id(blk);
                    mirror_ok = (tag == UDF_TAG_FE || tag == UDF_TAG_EFE);
                }
            }
            if (mirror_ok)
                collect_meta_extents(u, phys, m->mirror_lbn, m, 1);
            else
                pf_warn("UDF: metadata mirror is unavailable; using the primary copy");
        }
    }
}

/* ── file entries ────────────────────────────────────────────────────── */

static void node_add_extent(UdfNode *n, uint64_t phys, uint64_t len)
{
    if (len == 0)
        return;
    if (n->next == n->ext_cap) {
        n->ext_cap = n->ext_cap ? n->ext_cap * 2 : 16;
        n->ext = (PfExtent *)xrealloc(n->ext, n->ext_cap * sizeof(*n->ext));
    }
    n->ext[n->next].logical = n->logical;
    n->ext[n->next].phys = phys;
    n->ext[n->next].len = len;
    n->next++;
    n->logical += len;
}

/* Map a logical file extent to physical image extents. */
static void node_add_mapped(Udf *u, UdfNode *n, int ref, uint32_t lbn,
                            uint32_t len, int sparse)
{
    if (sparse) {
        node_add_extent(n, UINT64_MAX, len);
        return;
    }
    if (ref < 0 || (size_t)ref >= u->nmaps)
        pf_fatal("UDF: %s refers to partition %d", n->name, ref);

    if (u->maps[ref].kind == 0) {
        uint64_t sec = part_sector(u, ref, lbn);
        node_add_extent(n, sec * UDF_BLOCK, len);
        return;
    }

    uint64_t rem = len;
    uint32_t block = lbn;
    while (rem) {
        uint64_t sec = part_sector(u, ref, block);
        uint64_t take = rem < UDF_BLOCK ? rem : UDF_BLOCK;
        node_add_extent(n, sec * UDF_BLOCK, take);
        rem -= take;
        block++;
    }
}

static UdfNode *load_node(Udf *u, int ref, uint32_t lbn, const char *name)
{
    uint8_t blk[UDF_BLOCK];
    uint64_t sec = part_sector(u, ref, lbn);
    if (read_sector(u, sec, blk) != 0)
        pf_fatal("UDF: cannot read file entry at block %u", lbn);

    uint16_t tag = tag_id(blk);
    if (tag != UDF_TAG_FE && tag != UDF_TAG_EFE)
        pf_fatal("UDF: '%s' is not a file entry (tag %u)", name, tag);

    size_t hdr = (tag == UDF_TAG_FE) ? 176 : 216;
    size_t ea = (tag == UDF_TAG_FE) ? le32(blk + 168) : le32(blk + 208);
    size_t lad = (tag == UDF_TAG_FE) ? le32(blk + 172) : le32(blk + 212);
    uint16_t alloc = (uint16_t)(le16(blk + 34) & 7);
    uint64_t info = le64(blk + 56);

    if (hdr + ea + lad > UDF_BLOCK)
        pf_fatal("UDF: '%s' has an oversized file entry", name);

    UdfNode *n = (UdfNode *)xmalloc(sizeof(*n));
    memset(n, 0, sizeof(*n));
    n->ref = (uint16_t)ref;
    n->lbn = lbn;
    n->file_type = blk[27];
    n->is_dir = (blk[27] == 4);
    n->size = info;
    strncpy(n->name, name, sizeof(n->name) - 1);

    const uint8_t *adb = blk + hdr + ea;

    if (alloc == 3) {
        size_t len = lad;
        if (info < len)
            len = (size_t)info;
        n->embedded = (uint8_t *)xmalloc(len);
        memcpy(n->embedded, adb, len);
        n->size = len;
        return n;
    }
    if (alloc != 0 && alloc != 1)
        pf_fatal("UDF: '%s' uses unsupported allocation type %u", name, alloc);

    uint8_t *cur = (uint8_t *)xmalloc(lad);
    memcpy(cur, adb, lad);
    size_t curlen = lad;
    size_t adsize = (alloc == 0) ? 8 : 16;

    int guard = 0;
    for (;;) {
        int cont = 0;
        int cont_ref = ref;
        uint32_t cont_lbn = 0;
        if (++guard > 65536) {
            free(cur);
            pf_fatal("UDF: '%s' allocation chain is too long", name);
        }
        for (size_t o = 0; o + adsize <= curlen; o += adsize) {
            uint32_t w = le32(cur + o);
            uint32_t type = w >> 30;
            uint32_t len = w & 0x3FFFFFFFu;
            uint32_t albn = le32(cur + o + 4);
            if (type == 3) {
                cont = 1;
                cont_lbn = albn;
                if (alloc == 1)
                    cont_ref = (int)le16(cur + o + 8);
                break;
            }
            if (len == 0)
                continue;
            int adref = ref;
            if (alloc == 1)
                adref = (int)le16(cur + o + 8);
            node_add_mapped(u, n, adref, albn, len, type != 0);
        }
        if (!cont)
            break;
        AdBlock ab;
        ab.data = cur;
        ab.len = curlen;
        if (!follow_aed(u, cont_ref, cont_lbn, &ab)) {
            free(cur);
            pf_fatal("UDF: '%s' allocation extent descriptor not found", name);
        }
        cur = ab.data;
        curlen = ab.len;
    }
    free(cur);
    return n;
}

void udf_node_free(UdfNode *n)
{
    if (!n)
        return;
    free(n->embedded);
    free(n->ext);
    free(n);
}

int udf_node_is_dir(const UdfNode *n) { return n->is_dir; }
uint64_t udf_node_size(const UdfNode *n) { return n->size; }
const char *udf_node_name(const UdfNode *n) { return n->name; }

const PfExtent *udf_node_extents(const UdfNode *n, size_t *count)
{
    *count = n->next;
    return n->ext;
}

int udf_node_read(Udf *u, const UdfNode *n, uint64_t off, void *buf, size_t len)
{
    if (off > n->size || len > n->size - off)
        return -1;
    if (len == 0)
        return 0;

    uint8_t *dst = (uint8_t *)buf;
    if (n->embedded) {
        memcpy(dst, n->embedded + (size_t)off, len);
        return 0;
    }

    uint64_t pos = off;
    size_t left = len;
    size_t i = 0;
    while (left) {
        while (i < n->next && pos >= n->ext[i].logical + n->ext[i].len)
            i++;
        if (i >= n->next || pos < n->ext[i].logical)
            return -1;
        uint64_t within = pos - n->ext[i].logical;
        uint64_t avail = n->ext[i].len - within;
        size_t take = left < avail ? left : (size_t)avail;
        if (n->ext[i].phys == UINT64_MAX)
            memset(dst, 0, take);
        else if (pf_image_read(u->img, n->ext[i].phys + within, dst, take) != 0)
            return -1;
        dst += take;
        pos += take;
        left -= take;
    }
    return 0;
}

/* ── file entry rewriting ───────────────────────────────────────────── */

typedef struct {
    uint16_t ref;
    uint32_t lbn;
    uint64_t len;
} UdfAllocExtent;

#define UDF_GROW_UNIT    128u
#define UDF_ANCHOR_BLOCKS 256u

static void set_err(char *err, size_t cap, const char *fmt, ...)
{
    va_list ap;

    if (!err || cap == 0)
        return;
    va_start(ap, fmt);
    vsnprintf(err, cap, fmt, ap);
    va_end(ap);
}

static void put16(uint8_t *b, uint32_t v)
{
    b[0] = (uint8_t)v;
    b[1] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *b, uint32_t v)
{
    b[0] = (uint8_t)v;
    b[1] = (uint8_t)(v >> 8);
    b[2] = (uint8_t)(v >> 16);
    b[3] = (uint8_t)(v >> 24);
}

static void put64(uint8_t *b, uint64_t v)
{
    for (int i = 0; i < 8; i++)
        b[i] = (uint8_t)(v >> (8 * i));
}

static uint16_t crc16_ccitt(const uint8_t *p, size_t n)
{
    uint16_t crc = 0;

    for (size_t i = 0; i < n; i++) {
        crc ^= (uint16_t)(p[i] << 8);
        for (int k = 0; k < 8; k++)
            crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x1021)
                                 : (uint16_t)(crc << 1);
    }
    return crc;
}

/* Fill the tag checksum and CRC of a descriptor.  crclen is the number of
 * bytes after the tag that the CRC covers. */
static void seal_desc(uint8_t *b, size_t crclen)
{
    uint16_t crc = crc16_ccitt(b + 16, crclen);
    uint8_t sum = 0;

    put16(b + 8, crc);
    put16(b + 10, (uint32_t)crclen);
    for (int i = 0; i < 16; i++)
        if (i != 4)
            sum = (uint8_t)(sum + b[i]);
    b[4] = sum;
}

static int write_sector(Udf *u, uint64_t sec, const uint8_t *blk,
                        char *err, size_t errcap)
{
    uint64_t off = sec * UDF_BLOCK;

    if (off > u->img_size || UDF_BLOCK > u->img_size - off) {
        set_err(err, errcap, "sector %llu is outside the image",
                (unsigned long long)sec);
        return -1;
    }
    if (pf_image_write(u->img, off, blk, UDF_BLOCK) != 0) {
        set_err(err, errcap, "cannot write sector %llu",
                (unsigned long long)sec);
        return -1;
    }
    return 0;
}

/* Write a block in a partition.  Metadata blocks are also written to the
 * mirror when the mirror still matches the primary copy. */
static int write_block(Udf *u, int ref, uint32_t lbn, const uint8_t *blk,
                       char *err, size_t errcap)
{
    UdfMap *m = &u->maps[ref];
    uint64_t sec = part_sector(u, ref, lbn);
    uint64_t msec = 0;
    int mirror = 0;

    if (m->kind == 1 && m->nmirror) {
        uint8_t a[UDF_BLOCK], b[UDF_BLOCK];
        if (meta_resolve(u, m, lbn, 1, &msec) &&
            read_sector(u, sec, a) == 0 && read_sector(u, msec, b) == 0 &&
            memcmp(a, b, UDF_BLOCK) == 0)
            mirror = 1;
    }
    if (write_sector(u, sec, blk, err, errcap) != 0)
        return -1;
    if (mirror && write_sector(u, msec, blk, err, errcap) != 0)
        return -1;
    return 0;
}

static int set_partition_length(Udf *u, uint16_t part, uint32_t length,
                                char *err, size_t errcap)
{
    for (size_t i = 0; i < u->npd; i++) {
        uint8_t blk[UDF_BLOCK];
        uint16_t crclen;

        if (read_sector(u, u->pd_sectors[i], blk) != 0)
            continue;
        if (tag_id(blk) != UDF_TAG_PD || le16(blk + 22) != part)
            continue;
        put32(blk + 192, length);
        crclen = le16(blk + 10);
        if (crclen)
            seal_desc(blk, crclen);
        if (write_sector(u, u->pd_sectors[i], blk, err, errcap) != 0)
            return -1;
    }
    return 0;
}

static int write_anchor(Udf *u, uint64_t sec, char *err, size_t errcap)
{
    uint8_t blk[UDF_BLOCK];
    uint16_t crclen;

    if (read_sector(u, u->avdp_sec, blk) != 0 ||
        tag_id(blk) != UDF_TAG_AVDP) {
        set_err(err, errcap, "cannot read the anchor volume descriptor");
        return -1;
    }
    put32(blk + 12, (uint32_t)sec);
    crclen = le16(blk + 10);
    if (crclen)
        seal_desc(blk, crclen);
    return write_sector(u, sec, blk, err, errcap);
}

/* Copy the primary volume descriptor sequence to 'base' with matching tag
 * locations and point the anchor's reserve extent at the copy.  A trailing
 * scanner can then find a valid descriptor block near the end of the image
 * instead of a second anchor whose tag location no longer matches. */
static int write_reserve_vds(Udf *u, uint64_t base, char *err, size_t errcap)
{
    uint8_t avdp[UDF_BLOCK], blk[UDF_BLOCK];
    uint32_t len, loc;
    uint64_t sectors;

    if (read_sector(u, u->avdp_sec, avdp) != 0 ||
        tag_id(avdp) != UDF_TAG_AVDP) {
        set_err(err, errcap, "cannot read the anchor volume descriptor");
        return -1;
    }
    len = le32(avdp + 16);
    loc = le32(avdp + 20);
    if (!len || len % UDF_BLOCK != 0 || !loc ||
        len > (UDF_ANCHOR_BLOCKS - 1) * UDF_BLOCK ||
        base + len / UDF_BLOCK > UINT32_MAX) {
        set_err(err, errcap, "invalid volume descriptor sequence extent");
        return -1;
    }
    sectors = len / UDF_BLOCK;

    for (uint64_t i = 0; i < sectors; i++) {
        if (read_sector(u, (uint64_t)loc + i, blk) != 0) {
            set_err(err, errcap, "cannot read the volume descriptor sequence");
            return -1;
        }
        if (tag_id(blk) != 0) {
            size_t crclen = le16(blk + 10);
            put32(blk + 12, (uint32_t)(base + i));
            if (crclen)
                seal_desc(blk, crclen);
        }
        if (write_sector(u, base + i, blk, err, errcap) != 0)
            return -1;
    }

    put32(avdp + 24, len);
    put32(avdp + 28, (uint32_t)base);
    {
        size_t crclen = le16(avdp + 10);
        if (crclen)
            seal_desc(avdp, crclen);
    }
    return write_sector(u, u->avdp_sec, avdp, err, errcap);
}

/* Append used_blocks to the image and the partition.  A 256-block anchor area
 * follows the appended range and is not part of the partition. */
static int grow_tail(Udf *u, uint64_t used_blocks, uint64_t *base_block,
                     char *err, size_t errcap)
{
    UdfMap *phys = NULL;
    uint64_t old_blocks, new_blocks, end;
    uint32_t length;

    if (used_blocks == 0) {
        set_err(err, errcap, "nothing to append");
        return -1;
    }
    if (u->img_size % UDF_BLOCK != 0) {
        set_err(err, errcap, "image size is not block aligned");
        return -1;
    }
    for (size_t i = 0; i < u->nmaps; i++) {
        if (u->maps[i].kind == 0) {
            phys = &u->maps[i];
            break;
        }
    }
    if (!phys || phys->part >= UDF_MAX_PARTS || !u->parts[phys->part].valid) {
        set_err(err, errcap, "no physical partition to extend");
        return -1;
    }

    old_blocks = u->img_size / UDF_BLOCK;
    end = old_blocks + used_blocks;
    if (end < old_blocks || end + UDF_ANCHOR_BLOCKS > UINT32_MAX ||
        end - u->parts[phys->part].start > UINT32_MAX) {
        set_err(err, errcap, "image would grow too large");
        return -1;
    }
    new_blocks = end + UDF_ANCHOR_BLOCKS;
    if (pf_image_extend(u->img, new_blocks * UDF_BLOCK) != 0) {
        set_err(err, errcap, "cannot extend the image");
        return -1;
    }
    u->img_size = new_blocks * UDF_BLOCK;

    length = (uint32_t)(end - u->parts[phys->part].start);
    if (set_partition_length(u, phys->part, length, err, errcap) != 0)
        return -1;
    u->parts[phys->part].length = length;

    /* Keep the primary anchor at sector 256 and a matching reserve volume
     * descriptor sequence at N-256.  The final anchor stays in the last
     * sector so trailing scanners accept the image. */
    if (write_reserve_vds(u, new_blocks - UDF_ANCHOR_BLOCKS, err, errcap) != 0 ||
        write_anchor(u, new_blocks - 1, err, errcap) != 0)
        return -1;
    *base_block = old_blocks;
    return 0;
}

static int rewrite_node_ads(Udf *u, UdfNode *n, const UdfAllocExtent *exts,
                            size_t count, uint64_t size, int allow_aed,
                            char *err, size_t errcap);

/* Update the logical volume integrity descriptor after a growth.  The size
 * table is indexed like the partition map table: physical partitions and the
 * metadata partition each have one entry. */
static int update_integrity(Udf *u, size_t phys_ref, size_t meta_ref,
                            uint32_t part_len, uint32_t meta_blocks,
                            char *err, size_t errcap)
{
    int updated = 0;

    for (size_t s = 0; s < u->nlvid; s++) {
        uint32_t loc = u->lvid_loc[s];
        uint32_t len = u->lvid_len[s];
        uint64_t sectors = (uint64_t)len / UDF_BLOCK;

        if (len == 0 || len % UDF_BLOCK != 0 ||
            (uint64_t)loc + sectors > u->img_size / UDF_BLOCK) {
            set_err(err, errcap, "invalid logical volume integrity extent");
            return -1;
        }
        for (uint64_t i = 0; i < sectors; i++) {
            uint8_t blk[UDF_BLOCK];
            uint32_t count;
            size_t crclen;

            if (read_sector(u, (uint64_t)loc + i, blk) != 0) {
                set_err(err, errcap, "cannot read the integrity sequence");
                return -1;
            }
            if (tag_id(blk) == UDF_TAG_TD)
                break;
            if (tag_id(blk) != UDF_TAG_LVID)
                continue;
            count = le32(blk + 72);
            crclen = le16(blk + 10);
            if (count < u->nmaps || count > (UDF_BLOCK - 80) / 8 ||
                16 + crclen > UDF_BLOCK ||
                80 + 8 * count > 16 + crclen) {
                set_err(err, errcap, "unsupported integrity descriptor");
                return -1;
            }
            put32(blk + 80 + 4 * count + 4 * phys_ref, part_len);
            put32(blk + 80 + 4 * count + 4 * meta_ref, meta_blocks);
            seal_desc(blk, crclen);
            if (write_sector(u, (uint64_t)loc + i, blk, err, errcap) != 0)
                return -1;
            updated = 1;
            break;
        }
    }
    if (!updated) {
        set_err(err, errcap, "logical volume integrity descriptor not found");
        return -1;
    }
    return 0;
}

/* Extend the metadata partition by add_blocks.  The complete metadata file is
 * relocated into one contiguous extent (mirror first, then primary) so that
 * readers which map only the first allocation extent still see every metadata
 * block.  The old copy is left untouched until the new file entries and the
 * integrity sizes are written, which also makes the journaled undo safe. */
static int extend_metadata(Udf *u, uint64_t add_blocks, char *err, size_t errcap)
{
    UdfMap *m = NULL;
    UdfNode *node = NULL;
    UdfAllocExtent ae;
    uint64_t old_blocks, total, used, base, mbase = 0, pstart, raw;
    uint64_t pad = 0, unit;
    uint8_t blk[UDF_BLOCK];
    size_t meta_ref = 0;
    int mirror;
    int rc = -1;

    for (size_t i = 0; i < u->nmaps; i++) {
        if (u->maps[i].kind == 1) {
            m = &u->maps[i];
            meta_ref = i;
            break;
        }
    }
    if (!m || m->phys_ref < 0 || m->part >= UDF_MAX_PARTS ||
        !u->parts[m->part].valid) {
        set_err(err, errcap, "no metadata partition to extend");
        return -1;
    }
    if (u->in_grow) {
        set_err(err, errcap, "metadata growth is already in progress");
        return -1;
    }
    if (u->img_size % UDF_BLOCK != 0) {
        set_err(err, errcap, "image size is not block aligned");
        return -1;
    }

    mirror = m->nmirror > 0;
    old_blocks = m->blocks;
    total = old_blocks + add_blocks;
    unit = m->alloc_unit ? m->alloc_unit : 1;
    if (total % unit)
        total += unit - total % unit;
    if (total < old_blocks || total > UINT32_MAX ||
        total > 0x3FFFFFFFu / UDF_BLOCK) {
        set_err(err, errcap, "metadata file cannot fit in one extent");
        return -1;
    }
    if (mirror) {
        uint64_t mirror_blocks = 0;
        for (size_t i = 0; i < m->nmirror; i++)
            mirror_blocks += m->mirror[i].blocks;
        if (mirror_blocks != old_blocks) {
            set_err(err, errcap, "metadata mirror size does not match");
            return -1;
        }
    }

    u->in_grow = 1;
    pstart = u->parts[m->part].start;
    raw = u->img_size / UDF_BLOCK;
    if (m->align_unit > 1 && raw >= pstart) {
        uint64_t rem = (raw - pstart) % m->align_unit;
        if (rem)
            pad = m->align_unit - rem;
    }
    used = pad + total * (mirror ? 2 : 1);
    if (grow_tail(u, used, &base, err, errcap) != 0)
        goto done;
    base = raw + pad;
    mbase = base + total;
    pstart = u->parts[m->part].start;

    /* Copy every existing metadata block into the new primary extent and,
     * when present, into the new mirror extent.  The unused tail is zeroed so
     * a later reader cannot see stale bytes from an earlier layout. */
    for (uint64_t k = 0; k < total; k++) {
        uint64_t sec = 0;

        memset(blk, 0, sizeof(blk));
        if (k < old_blocks) {
            if (!meta_resolve(u, m, k, 0, &sec) ||
                read_sector(u, sec, blk) != 0) {
                set_err(err, errcap, "cannot read metadata block %llu",
                        (unsigned long long)k);
                goto done;
            }
        }
        if (write_sector(u, base + k, blk, err, errcap) != 0)
            goto done;
        if (mirror && write_sector(u, mbase + k, blk, err, errcap) != 0)
            goto done;
    }

    ae.ref = (uint16_t)m->phys_ref;
    ae.lbn = (uint32_t)(base - pstart);
    ae.len = total * UDF_BLOCK;
    node = load_node(u, m->phys_ref, m->meta_lbn, "metadata");
    if (rewrite_node_ads(u, node, &ae, 1, total * UDF_BLOCK, 0,
                         err, errcap) != 0)
        goto done;
    udf_node_free(node);
    node = NULL;

    if (mirror) {
        ae.lbn = (uint32_t)(mbase - pstart);
        node = load_node(u, m->phys_ref, m->mirror_lbn, "metadata mirror");
        if (rewrite_node_ads(u, node, &ae, 1, total * UDF_BLOCK, 0,
                             err, errcap) != 0)
            goto done;
        udf_node_free(node);
        node = NULL;
    }

    free(m->ext);
    m->ext = (UdfMetaExtent *)xmalloc(sizeof(*m->ext));
    m->ext[0].lbn = (uint32_t)(base - pstart);
    m->ext[0].blocks = (uint32_t)total;
    m->next = m->ext_cap = 1;
    m->blocks = total;
    if (m->free_lbn > old_blocks)
        m->free_lbn = old_blocks;
    m->free_end = total;

    if (mirror) {
        free(m->mirror);
        m->mirror = (UdfMetaExtent *)xmalloc(sizeof(*m->mirror));
        m->mirror[0].lbn = (uint32_t)(mbase - pstart);
        m->mirror[0].blocks = (uint32_t)total;
        m->nmirror = m->mirror_cap = 1;
    }

    if (update_integrity(u, (size_t)m->phys_ref, meta_ref,
                         u->parts[m->part].length, (uint32_t)total,
                         err, errcap) != 0)
        goto done;
    if (u->root)
        udf_node_reload(u, u->root);
    rc = 0;

done:
    udf_node_free(node);
    u->in_grow = 0;
    return rc;
}

int udf_alloc_meta_blocks(Udf *u, size_t count, int *ref, uint32_t **lbn,
                          char *err, size_t errcap)
{
    UdfMap *m = NULL;
    int mref = -1;
    uint32_t *list;

    if (!ref || !lbn || count == 0) {
        set_err(err, errcap, "invalid metadata allocation");
        return -1;
    }
    for (size_t i = 0; i < u->nmaps; i++) {
        if (u->maps[i].kind == 1) {
            m = &u->maps[i];
            mref = (int)i;
            break;
        }
    }
    if (!m) {
        set_err(err, errcap, "no metadata partition");
        return -1;
    }

    while (m->free_end - m->free_lbn < count) {
        uint64_t need = count - (m->free_end - m->free_lbn);
        uint64_t add = (need + UDF_GROW_UNIT - 1) / UDF_GROW_UNIT *
                       UDF_GROW_UNIT;
        if (extend_metadata(u, add, err, errcap) != 0)
            return -1;
    }

    list = (uint32_t *)xmalloc(count * sizeof(*list));
    for (size_t i = 0; i < count; i++)
        list[i] = (uint32_t)m->free_lbn++;
    *ref = mref;
    *lbn = list;
    return 0;
}

/* Locate the physical partition that backs a block range. */
static int phys_to_alloc(Udf *u, uint64_t sec, uint64_t blocks,
                         UdfAllocExtent *out)
{
    for (size_t i = 0; i < u->nmaps; i++) {
        UdfMap *m = &u->maps[i];
        uint64_t start, length, lbn;
        int take;

        if (m->kind != 0 || m->part >= UDF_MAX_PARTS ||
            !u->parts[m->part].valid)
            continue;
        start = u->parts[m->part].start;
        length = u->parts[m->part].length;
        if (sec < start || sec - start >= length)
            continue;
        lbn = sec - start;
        take = length - lbn < blocks;
        if (take)
            blocks = length - lbn;
        out->ref = (uint16_t)i;
        out->lbn = (uint32_t)lbn;
        out->len = blocks * UDF_BLOCK;
        return take ? (int)blocks : 0;
    }
    return -1;
}

static int rewrite_node_ads(Udf *u, UdfNode *n, const UdfAllocExtent *exts,
                            size_t count, uint64_t size, int allow_aed,
                            char *err, size_t errcap)
{
    uint8_t fe[UDF_BLOCK], *dat = NULL, *out = NULL, *blk = NULL;
    uint32_t *aed = NULL;
    uint64_t fe_sec;
    uint64_t lbr;
    size_t hdr, ea_off, lad_off, lbr_off, ea, start, cap, adsize;
    size_t n_aed = 0, fe_take, pos;
    size_t a_cap;
    uint16_t tag, alloc;
    int aed_ref;
    int rc = -1;

    fe_sec = part_sector(u, n->ref, n->lbn);
    if (read_sector(u, fe_sec, fe) != 0) {
        set_err(err, errcap, "cannot read the file entry of '%s'", n->name);
        return -1;
    }
    tag = tag_id(fe);
    if (tag == UDF_TAG_FE) {
        hdr = 176;
        ea_off = 168;
        lad_off = 172;
        lbr_off = 64;
    } else if (tag == UDF_TAG_EFE) {
        hdr = 216;
        ea_off = 208;
        lad_off = 212;
        lbr_off = 72;
    } else {
        set_err(err, errcap, "'%s' is not a file entry", n->name);
        return -1;
    }
    ea = le32(fe + ea_off);
    alloc = (uint16_t)(le16(fe + 34) & 7);
    if (alloc != 0 && alloc != 1) {
        set_err(err, errcap, "'%s' uses allocation type %u", n->name, alloc);
        return -1;
    }
    adsize = alloc == 0 ? 8 : 16;
    if (hdr + ea > UDF_BLOCK) {
        set_err(err, errcap, "'%s' has an oversized extended attribute area",
                n->name);
        return -1;
    }
    start = hdr + ea;
    cap = (UDF_BLOCK - start) / adsize;
    if (cap < 2) {
        set_err(err, errcap, "'%s' has no room for allocation descriptors",
                n->name);
        return -1;
    }

    for (size_t i = 0; i < count; i++) {
        if (exts[i].len == 0 ||
            (i + 1 < count && exts[i].len % UDF_BLOCK != 0) ||
            exts[i].len > 0x3FFFFFFFu) {
            set_err(err, errcap, "'%s' has an invalid extent length", n->name);
            return -1;
        }
        if (alloc == 0 && exts[i].ref != n->ref) {
            set_err(err, errcap, "'%s' has an extent outside its partition",
                    n->name);
            return -1;
        }
    }

    fe_take = count;
    if (count > cap) {
        size_t rest;
        fe_take = cap - 1;
        rest = count - fe_take;
        a_cap = (UDF_BLOCK - 24) / adsize;
        n_aed = 1;
        while (rest > a_cap) {
            rest -= a_cap - 1;
            n_aed++;
        }
        if (!allow_aed) {
            set_err(err, errcap,
                    "'%s' needs %zu allocation descriptor blocks (%zu extents, "
                    "room for %zu)", n->name, n_aed, count, cap);
            return -1;
        }
    }

    if (n_aed) {
        if (udf_alloc_meta_blocks(u, n_aed, &aed_ref, &aed, err, errcap) != 0)
            return -1;
        if (alloc == 0 && aed_ref != n->ref) {
            set_err(err, errcap,
                    "'%s' cannot continue in a different partition", n->name);
            goto done;
        }
        if (n_aed > UINT32_MAX) {
            set_err(err, errcap, "too many allocation descriptor blocks");
            goto done;
        }
    } else {
        aed_ref = n->ref;
    }

    dat = (uint8_t *)xmalloc((count ? count : 1) * adsize);
    memset(dat, 0, (count ? count : 1) * adsize);
    for (size_t i = 0; i < count; i++) {
        size_t o = i * adsize;
        put32(dat + o, (uint32_t)exts[i].len);
        put32(dat + o + 4, exts[i].lbn);
        if (adsize == 16)
            put16(dat + o + 8, exts[i].ref);
    }

    /* Write the descriptor blocks from the end of the chain backwards so that
     * every continuation already points at a written block. */
    pos = fe_take;
    for (size_t k = 0; k < n_aed; k++) {
        size_t take = k + 1 < n_aed ? a_cap - 1 : count - pos;
        size_t body;
        uint32_t bias = le32(fe + 12) - n->lbn;

        if (take > count - pos) {
            set_err(err, errcap, "allocation descriptor accounting error");
            goto done;
        }
        body = take * adsize;
        blk = (uint8_t *)xmalloc(UDF_BLOCK);
        memset(blk, 0, UDF_BLOCK);
        put16(blk, UDF_TAG_AED);
        put16(blk + 2, le16(fe + 2));
        put16(blk + 6, le16(fe + 6));
        put32(blk + 12, aed[k] + bias);
        put32(blk + 16, (k == 0 ? n->lbn : aed[k - 1]) + bias);
        memcpy(blk + 24, dat + pos * adsize, body);
        pos += take;
        if (k + 1 < n_aed) {
            size_t co = 24 + body;
            put32(blk + co, (3u << 30) | UDF_BLOCK);
            put32(blk + co + 4, aed[k + 1]);
            if (adsize == 16)
                put16(blk + co + 8, (uint16_t)aed_ref);
            body += adsize;
        }
        put32(blk + 20, (uint32_t)body);
        seal_desc(blk, 8 + body);
        if (write_block(u, aed_ref, aed[k], blk, err, errcap) != 0)
            goto done;
        free(blk);
        blk = NULL;
    }

    out = (uint8_t *)xmalloc(UDF_BLOCK);
    memcpy(out, fe, UDF_BLOCK);
    put64(out + 56, size);
    if (tag == UDF_TAG_EFE)
        put64(out + 64, size);
    lbr = (size + UDF_BLOCK - 1) / UDF_BLOCK;
    put64(out + lbr_off, lbr);
    memset(out + start, 0, UDF_BLOCK - start);
    {
        size_t fe_len = fe_take * adsize;
        memcpy(out + start, dat, fe_len);
        if (n_aed) {
            size_t co = start + fe_len;
            put32(out + co, (3u << 30) | UDF_BLOCK);
            put32(out + co + 4, aed[0]);
            if (adsize == 16)
                put16(out + co + 8, (uint16_t)aed_ref);
            fe_len += adsize;
        }
        put32(out + lad_off, (uint32_t)fe_len);
        seal_desc(out, (start - 16) + fe_len);
    }
    if (write_block(u, n->ref, n->lbn, out, err, errcap) != 0)
        goto done;

    n->size = size;
    n->next = 0;
    n->logical = 0;
    for (size_t i = 0; i < count; i++)
        node_add_mapped(u, n, exts[i].ref, exts[i].lbn,
                        (uint32_t)exts[i].len, 0);
    rc = 0;

done:
    free(blk);
    free(out);
    free(dat);
    free(aed);
    return rc;
}

int udf_rewrite_file(Udf *u, UdfNode *n, const PfExtent *ext, size_t count,
                     uint64_t size, char *err, size_t errcap)
{
    UdfAllocExtent *list = NULL;
    size_t nlist = 0, cap = 0;

    if (!u || !n || (!ext && count)) {
        set_err(err, errcap, "invalid file rewrite arguments");
        return -1;
    }
    for (size_t i = 0; i < count; i++) {
        uint64_t off = ext[i].phys, len = ext[i].len;

        if (len == 0)
            continue;
        if (off % UDF_BLOCK != 0 ||
            (i + 1 < count && len % UDF_BLOCK != 0) ||
            len > UINT64_MAX - (UDF_BLOCK - 1)) {
            set_err(err, errcap, "extent %zu is not block aligned", i);
            goto fail;
        }
        len = (len + UDF_BLOCK - 1) / UDF_BLOCK * UDF_BLOCK;
        while (len) {
            UdfAllocExtent a;
            uint64_t blocks = len / UDF_BLOCK;
            if (blocks > UDF_LONGEST_EXTENT / UDF_BLOCK)
                blocks = UDF_LONGEST_EXTENT / UDF_BLOCK;
            int got = phys_to_alloc(u, off / UDF_BLOCK, blocks, &a);
            if (got < 0) {
                set_err(err, errcap, "extent %zu is outside every partition", i);
                goto fail;
            }
            if (nlist == cap) {
                cap = cap ? cap * 2 : 16;
                list = (UdfAllocExtent *)xrealloc(list, cap * sizeof(*list));
            }
            list[nlist++] = a;
            off += a.len;
            len -= a.len;
        }
    }

    {
        uint64_t remaining = size;
        size_t used = 0;
        while (used < nlist && remaining) {
            if (remaining < list[used].len)
                list[used].len = remaining;
            remaining -= list[used].len;
            used++;
        }
        if (remaining) {
            set_err(err, errcap, "'%s' has insufficient allocated data", n->name);
            goto fail;
        }
        nlist = used;
    }

    if (rewrite_node_ads(u, n, list, nlist, size, 1, err, errcap) != 0)
        goto fail;
    free(list);
    return 0;

fail:
    free(list);
    return -1;
}

int udf_append_data(Udf *u, uint64_t blocks, uint64_t *offset, char *err,
                    size_t errcap)
{
    uint64_t base = 0;

    if (grow_tail(u, blocks, &base, err, errcap) != 0)
        return -1;
    if (offset)
        *offset = base * UDF_BLOCK;
    return 0;
}

static int udf_list_mode(Udf *u, const UdfNode *dir, UdfDirEntry **out,
                         size_t *count, int strict)
{
    *out = NULL;
    *count = 0;
    if (!dir->is_dir)
        return -1;
    if (dir->size == 0)
        return 0;
    if (dir->size > 32u * 1024u * 1024u)
        pf_fatal("UDF: directory '%s' is implausibly large", dir->name);

    uint8_t *data = (uint8_t *)xmalloc((size_t)dir->size);
    if (udf_node_read(u, dir, 0, data, (size_t)dir->size) != 0) {
        free(data);
        pf_fatal("UDF: cannot read directory '%s'", dir->name);
    }

    size_t cap = 0;
    size_t n = 0;
    UdfDirEntry *list = NULL;
    size_t o = 0;
    while (o + 38 <= dir->size) {
        if (tag_id(data + o) != UDF_TAG_FID) {
            if (strict) {
                for (size_t i = o; i < dir->size; i++) {
                    if (data[i]) {
                        free(data);
                        free(list);
                        return -1;
                    }
                }
            }
            break;
        }
        uint8_t chars = data[o + 18];
        uint8_t lfi = data[o + 19];
        uint16_t liu = le16(data + o + 36);
        size_t need = 38u + liu + lfi;
        size_t len = (need + 3u) & ~3u;
        if (need > dir->size - o || len == 0 ||
            (strict && len > dir->size - o)) {
            if (strict) {
                free(data);
                free(list);
                return -1;
            }
            break;
        }

        if (strict && !(chars & 0x0C) &&
            (!lfi || !strict_fid_name(data + o + 38 + liu, lfi))) {
            free(data);
            free(list);
            return -1;
        }
        if (!(chars & 0x0C) && lfi) {
            if (n == cap) {
                cap = cap ? cap * 2 : 16;
                list = (UdfDirEntry *)xrealloc(list, cap * sizeof(*list));
            }
            UdfDirEntry *e = &list[n];
            memset(e, 0, sizeof(*e));
            decode_name(data + o + 38 + liu, lfi, e->name, sizeof(e->name));
            if (strict) {
                for (size_t i = 0; i < n; i++) {
                    if (name_eq(list[i].name, e->name)) {
                        free(data);
                        free(list);
                        return -1;
                    }
                }
            }
            e->is_dir = (chars & 2) ? 1 : 0;
            e->ref = le16(data + o + 28);
            e->lbn = le32(data + o + 24);
            n++;
        }
        o += len;
    }
    if (strict && o + 38 > dir->size) {
        for (size_t i = o; i < dir->size; i++) {
            if (data[i]) {
                free(data);
                free(list);
                return -1;
            }
        }
    }
    free(data);
    *out = list;
    *count = n;
    return 0;
}

int udf_list(Udf *u, const UdfNode *dir, UdfDirEntry **out, size_t *count)
{
    return udf_list_mode(u, dir, out, count, 0);
}

int udf_list_strict(Udf *u, const UdfNode *dir, UdfDirEntry **out, size_t *count)
{
    return udf_list_mode(u, dir, out, count, 1);
}

void udf_dir_free(UdfDirEntry *entries) { free(entries); }

typedef struct {
    uint16_t ref;
    uint32_t lbn;
} UdfNodeId;

typedef int (*UdfNodeVisitor)(const UdfNode *, void *, char *, size_t);

static int udf_walk_tree(Udf *u, const UdfNode *dir, UdfNodeId *parents,
                         size_t depth, UdfNodeVisitor visitor, void *ctx,
                         char *err, size_t errcap)
{
    if (depth >= 128) {
        set_err(err, errcap, "UDF directory nesting is too deep");
        return -1;
    }
    for (size_t i = 0; i < depth; i++) {
        if (parents[i].ref == dir->ref && parents[i].lbn == dir->lbn) {
            set_err(err, errcap, "UDF directory tree contains a cycle");
            return -1;
        }
    }
    parents[depth] = (UdfNodeId){dir->ref, dir->lbn};
    UdfDirEntry *entries = NULL;
    size_t nentries = 0;
    if (udf_list_mode(u, dir, &entries, &nentries, 1)) {
        set_err(err, errcap, "cannot completely read UDF directory '%s'",
                dir->name);
        return -1;
    }
    for (size_t i = 0; i < nentries; i++) {
        UdfDirEntry *entry = &entries[i];
        UdfNode *child = load_node(u, entry->ref, entry->lbn, entry->name);
        int rc;
        if (!!entry->is_dir != !!child->is_dir) {
            set_err(err, errcap, "UDF directory entry '%s' has the wrong type",
                    entry->name);
            rc = -1;
        } else {
            rc = visitor(child, ctx, err, errcap);
        }
        if (!rc && child->is_dir)
            rc = udf_walk_tree(u, child, parents, depth + 1, visitor, ctx,
                               err, errcap);
        udf_node_free(child);
        if (rc) {
            free(entries);
            return -1;
        }
    }
    free(entries);
    return 0;
}

typedef struct {
    UdfNode *const *nodes;
    size_t count;
    size_t *seen;
} UdfLinkCheck;

static int udf_note_link(const UdfNode *entry, void *opaque,
                         char *err, size_t errcap)
{
    UdfLinkCheck *check = (UdfLinkCheck *)opaque;
    for (size_t i = 0; i < check->count; i++) {
        if (entry->ref == check->nodes[i]->ref &&
            entry->lbn == check->nodes[i]->lbn && ++check->seen[i] > 1) {
            set_err(err, errcap, "UDF file '%s' has multiple directory entries",
                    check->nodes[i]->name);
            return -1;
        }
    }
    return 0;
}

int udf_check_unshared(Udf *u, UdfNode *const *nodes, size_t count,
                       char *err, size_t errcap)
{
    if (!u || !nodes || !count || count > SIZE_MAX / sizeof(size_t)) {
        set_err(err, errcap, "invalid UDF file-entry list");
        return -1;
    }
    for (size_t i = 0; i < count; i++) {
        if (!nodes[i] || nodes[i]->is_dir) {
            set_err(err, errcap, "invalid UDF file entry");
            return -1;
        }
        for (size_t j = 0; j < i; j++) {
            if (nodes[i]->ref == nodes[j]->ref &&
                nodes[i]->lbn == nodes[j]->lbn) {
                set_err(err, errcap, "UDF target file entries are shared");
                return -1;
            }
        }
    }
    size_t *seen = (size_t *)calloc(count, sizeof(*seen));
    if (!seen) {
        set_err(err, errcap, "cannot allocate UDF link counters");
        return -1;
    }
    UdfNodeId parents[128];
    UdfLinkCheck check = {nodes, count, seen};
    int rc = udf_walk_tree(u, u->root, parents, 0, udf_note_link, &check,
                           err, errcap);
    if (!rc) {
        for (size_t i = 0; i < count; i++) {
            if (seen[i] != 1) {
                set_err(err, errcap, "UDF file '%s' is not uniquely linked",
                        nodes[i]->name);
                rc = -1;
                break;
            }
        }
    }
    free(seen);
    return rc;
}

static int udf_extent_phys_compare(const void *a, const void *b)
{
    const PfExtent *x = (const PfExtent *)a, *y = (const PfExtent *)b;
    return (x->phys > y->phys) - (x->phys < y->phys);
}

static int udf_ranges_overlap(const PfExtent *ranges, size_t count,
                              uint64_t phys, uint64_t len)
{
    if (!len || len > UINT64_MAX - phys)
        return len != 0;
    size_t lo = 0, hi = count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (ranges[mid].phys < phys + len) lo = mid + 1;
        else hi = mid;
    }
    return lo && ranges[lo - 1].phys + ranges[lo - 1].len > phys;
}

static int udf_data_node_overlaps(const UdfNode *node, const PfExtent *ranges,
                                  size_t nranges, UdfNode *const *allowed,
                                  size_t nallowed, char *err, size_t errcap)
{
    for (size_t i = 0; i < nallowed; i++)
        if (node->ref == allowed[i]->ref && node->lbn == allowed[i]->lbn)
            return 0;
    for (size_t i = 0; i < node->next; i++) {
        const PfExtent *extent = &node->ext[i];
        if (extent->phys == UINT64_MAX || !extent->len)
            continue;
        if (extent->len > UINT64_MAX - extent->phys) {
            set_err(err, errcap, "UDF file '%s' has an invalid extent", node->name);
            return -1;
        }
        if (udf_ranges_overlap(ranges, nranges, extent->phys, extent->len)) {
            set_err(err, errcap, "UDF file '%s' shares the target data",
                    node->name);
            return -1;
        }
    }
    return 0;
}

typedef struct {
    const PfExtent *ranges;
    size_t nranges;
    UdfNode *const *allowed;
    size_t nallowed;
} UdfDataCheck;

static int udf_check_node_data(const UdfNode *node, void *opaque,
                               char *err, size_t errcap)
{
    UdfDataCheck *check = (UdfDataCheck *)opaque;
    return udf_data_node_overlaps(node, check->ranges, check->nranges,
                                  check->allowed, check->nallowed, err, errcap);
}

int udf_check_data_unshared(Udf *u, const PfExtent *ranges, size_t nranges,
                            UdfNode *const *allowed, size_t nallowed,
                            char *err, size_t errcap)
{
    if (!u || !ranges || !nranges ||
        nranges > SIZE_MAX / sizeof(*ranges) || (nallowed && !allowed)) {
        set_err(err, errcap, "invalid UDF data-sharing arguments");
        return -1;
    }
    for (size_t i = 0; i < nallowed; i++) {
        if (!allowed[i] || allowed[i]->is_dir) {
            set_err(err, errcap, "invalid UDF allowed file entry");
            return -1;
        }
    }
    PfExtent *sorted = (PfExtent *)malloc(nranges * sizeof(*sorted));
    if (!sorted) {
        set_err(err, errcap, "cannot allocate UDF data range index");
        return -1;
    }
    for (size_t i = 0; i < nranges; i++) {
        if (ranges[i].phys == UINT64_MAX || !ranges[i].len ||
            ranges[i].phys > u->img_size ||
            ranges[i].len > u->img_size - ranges[i].phys) {
            set_err(err, errcap, "invalid UDF data range");
            free(sorted);
            return -1;
        }
        sorted[i] = ranges[i];
    }
    qsort(sorted, nranges, sizeof(*sorted), udf_extent_phys_compare);
    for (size_t i = 1; i < nranges; i++) {
        if (sorted[i - 1].phys + sorted[i - 1].len > sorted[i].phys) {
            set_err(err, errcap, "overlapping UDF data ranges");
            free(sorted);
            return -1;
        }
    }
    if (udf_ranges_overlap(sorted, nranges,
                           (uint64_t)u->vds_loc * UDF_BLOCK, u->vds_len) ||
        udf_ranges_overlap(sorted, nranges,
                           (uint64_t)u->res_loc * UDF_BLOCK, u->res_len) ||
        udf_ranges_overlap(sorted, nranges,
                           (uint64_t)u->avdp_sec * UDF_BLOCK, UDF_BLOCK) ||
        (u->img_size >= 256u * UDF_BLOCK &&
         udf_ranges_overlap(sorted, nranges,
                            u->img_size - 256u * UDF_BLOCK, UDF_BLOCK)) ||
        (u->img_size >= UDF_BLOCK &&
         udf_ranges_overlap(sorted, nranges, u->img_size - UDF_BLOCK,
                            UDF_BLOCK))) {
        set_err(err, errcap, "target data overlaps UDF volume descriptors");
        free(sorted);
        return -1;
    }
    for (size_t i = 0; i < u->nlvid; i++) {
        if (udf_ranges_overlap(sorted, nranges,
                               (uint64_t)u->lvid_loc[i] * UDF_BLOCK,
                               u->lvid_len[i])) {
            set_err(err, errcap, "target data overlaps UDF integrity data");
            free(sorted);
            return -1;
        }
    }
    for (size_t i = 0; i < u->nmaps; i++) {
        UdfMap *map = &u->maps[i];
        if (map->kind != 1)
            continue;
        if (map->part >= UDF_MAX_PARTS || !u->parts[map->part].valid) {
            set_err(err, errcap, "invalid UDF metadata partition");
            free(sorted);
            return -1;
        }
        uint64_t start = (uint64_t)u->parts[map->part].start * UDF_BLOCK;
        if ((map->meta_lbn != UINT32_MAX &&
             udf_ranges_overlap(sorted, nranges,
                                start + (uint64_t)map->meta_lbn * UDF_BLOCK,
                                UDF_BLOCK)) ||
            (map->mirror_lbn != UINT32_MAX &&
             udf_ranges_overlap(sorted, nranges,
                                start + (uint64_t)map->mirror_lbn * UDF_BLOCK,
                                UDF_BLOCK))) {
            set_err(err, errcap, "target data overlaps UDF metadata file entries");
            free(sorted);
            return -1;
        }
        for (size_t j = 0; j < map->next + map->nmirror; j++) {
            UdfMetaExtent *e = j < map->next ? &map->ext[j]
                                             : &map->mirror[j - map->next];
            if (udf_ranges_overlap(sorted, nranges,
                                   start + (uint64_t)e->lbn * UDF_BLOCK,
                                   (uint64_t)e->blocks * UDF_BLOCK)) {
                set_err(err, errcap, "target data overlaps the UDF metadata partition");
                free(sorted);
                return -1;
            }
        }
    }
    UdfNodeId parents[128];
    UdfDataCheck check = {sorted, nranges, allowed, nallowed};
    int rc = udf_check_node_data(u->root, &check, err, errcap);
    if (!rc)
        rc = udf_walk_tree(u, u->root, parents, 0, udf_check_node_data, &check,
                           err, errcap);
    free(sorted);
    return rc;
}

UdfNode *udf_lookup(Udf *u, const char *path)
{
    while (*path == '/')
        path++;
    if (!*path)
        return NULL;

    UdfNode *cur = u->root;
    UdfNode *owned = NULL;
    const char *p = path;

    while (*p) {
        char token[256];
        size_t n = 0;
        while (*p && *p != '/') {
            if (n + 1 < sizeof(token))
                token[n++] = *p;
            p++;
        }
        token[n] = 0;
        while (*p == '/')
            p++;

        UdfDirEntry *list = NULL;
        size_t count = 0;
        if (udf_list(u, cur, &list, &count) != 0) {
            if (owned)
                udf_node_free(owned);
            return NULL;
        }
        UdfDirEntry *hit = NULL;
        for (size_t i = 0; i < count; i++) {
            if (name_eq(list[i].name, token)) {
                hit = &list[i];
                break;
            }
        }
        if (!hit) {
            udf_dir_free(list);
            if (owned)
                udf_node_free(owned);
            return NULL;
        }
        UdfNode *next = load_node(u, hit->ref, hit->lbn, hit->name);
        udf_dir_free(list);
        if (owned)
            udf_node_free(owned);
        owned = next;
        cur = next;
    }
    return owned;
}

UdfNode *udf_root(Udf *u) { return u->root; }

const char *udf_volume_id(const Udf *u) { return u->volume_id; }
const char *udf_version(const Udf *u) { return u->version; }
int udf_is_encrypted(const Udf *u) { return u->encrypted; }
const char *udf_encryption_reason(const Udf *u) { return u->encryption_reason; }

static void detect_encryption(Udf *u)
{
    static const char *paths[] = { "AACS", "BDMV/AACS", "BDPLUS", "BDMV/BDPLUS" };
    for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
        UdfNode *n = udf_lookup(u, paths[i]);
        if (n) {
            u->encrypted = 1;
            snprintf(u->encryption_reason, sizeof(u->encryption_reason),
                     "%s present", paths[i]);
            udf_node_free(n);
            return;
        }
    }
}

/* ── making room ────────────────────────────────────────────────────── */

/* Files up to this size are moved behind the other data when they are in the
 * way; larger ones are shifted, so the image grows only by what is new. */
#define UDF_SMALL_GROUP (UINT64_C(64) * 1024 * 1024)

/* Files that share data, such as an SSIF and the two views it interleaves,
 * must move together. */
typedef struct {
    uint64_t lo, hi;            /* physical span */
    uint64_t bytes;
    int      own;               /* the files room is made for */
    int      placed;
    uint64_t shift;             /* distance for a shifted group */
    uint64_t to;                /* new place of a relocated group */
} RoomGroup;

typedef struct {
    uint64_t lo, hi;
    size_t   node;
} RoomRange;

typedef struct {
    Udf      *u;
    UdfNode **node;
    size_t    n, cap;
} NodeList;

static int in_metadata(const Udf *u, uint64_t phys)
{
    for (size_t i = 0; i < u->nmaps; i++) {
        const UdfMap *m = &u->maps[i];
        if (m->kind != 1)
            continue;
        for (size_t k = 0; k < m->next; k++) {
            uint64_t lo = ((uint64_t)u->parts[m->part].start +
                           m->ext[k].lbn) * UDF_BLOCK;
            if (phys >= lo && phys - lo < (uint64_t)m->ext[k].blocks *
                                              UDF_BLOCK)
                return 1;
        }
    }
    return 0;
}

static int collect_node(const UdfNode *n, void *opaque, char *err,
                        size_t errcap)
{
    NodeList *l = (NodeList *)opaque;
    if (n->ref >= l->u->nmaps || l->u->maps[n->ref].kind != 1) {
        set_err(err, errcap, "'%s' has its file entry outside the metadata "
                "partition", n->name);
        return -1;
    }
    for (size_t i = 0; i < l->n; i++)
        if (l->node[i]->ref == n->ref && l->node[i]->lbn == n->lbn)
            return 0;
    if (l->n == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 256;
        l->node = (UdfNode **)xrealloc(l->node, l->cap * sizeof(*l->node));
    }
    l->node[l->n++] = load_node(l->u, n->ref, n->lbn, n->name);
    return 0;
}

static int room_range_compare(const void *a, const void *b)
{
    const RoomRange *x = (const RoomRange *)a, *y = (const RoomRange *)b;
    return (x->lo > y->lo) - (x->lo < y->lo);
}

static size_t room_root(size_t *up, size_t i)
{
    while (up[i] != i)
        i = up[i] = up[up[i]];
    return i;
}

/* The blocks of the metadata file entries, the metadata itself and the fixed
 * volume structures.  what: 0 fixed, 1 metadata contents, 2 file entries. */
static int system_overlap(const Udf *u, int what, uint64_t lo, uint64_t hi)
{
    PfExtent want = {0, lo, hi - lo};
    if (what == 0) {
        if (udf_ranges_overlap(&want, 1, (uint64_t)u->vds_loc * UDF_BLOCK,
                               u->vds_len) ||
            udf_ranges_overlap(&want, 1, (uint64_t)u->avdp_sec * UDF_BLOCK,
                               UDF_BLOCK))
            return 1;
        for (size_t i = 0; i < u->nlvid; i++)
            if (udf_ranges_overlap(&want, 1,
                                   (uint64_t)u->lvid_loc[i] * UDF_BLOCK,
                                   u->lvid_len[i]))
                return 1;
        return 0;
    }
    for (size_t i = 0; i < u->nmaps; i++) {
        const UdfMap *m = &u->maps[i];
        if (m->kind != 1)
            continue;
        uint64_t start = (uint64_t)u->parts[m->part].start * UDF_BLOCK;
        if (what == 2) {
            if ((m->meta_lbn != UINT32_MAX &&
                 udf_ranges_overlap(&want, 1, start + (uint64_t)m->meta_lbn *
                                    UDF_BLOCK, UDF_BLOCK)) ||
                (m->mirror_lbn != UINT32_MAX &&
                 udf_ranges_overlap(&want, 1, start + (uint64_t)m->mirror_lbn *
                                    UDF_BLOCK, UDF_BLOCK)))
                return 1;
            continue;
        }
        for (size_t k = 0; k < m->next + m->nmirror; k++) {
            const UdfMetaExtent *e = k < m->next ? &m->ext[k]
                                                 : &m->mirror[k - m->next];
            if (udf_ranges_overlap(&want, 1,
                                   start + (uint64_t)e->lbn * UDF_BLOCK,
                                   (uint64_t)e->blocks * UDF_BLOCK))
                return 1;
        }
    }
    return 0;
}

/* Put the file entries of the metadata file and its mirror into new blocks
 * and enter those in every logical volume descriptor. */
static int move_metadata_entries(Udf *u, char *err, size_t errcap)
{
    for (size_t i = 0; i < u->nmaps; i++) {
        UdfMap *m = &u->maps[i];
        uint64_t base = 0;
        uint32_t was[2] = {m->meta_lbn, m->mirror_lbn}, now[2];
        if (m->kind != 1)
            continue;
        if (grow_tail(u, 2, &base, err, errcap) != 0)
            return -1;
        uint32_t start = u->parts[m->part].start;
        for (int k = 0; k < 2; k++) {
            uint8_t fe[UDF_BLOCK];
            now[k] = was[k];
            if (was[k] == UINT32_MAX)
                continue;
            if (read_sector(u, (uint64_t)start + was[k], fe) != 0) {
                set_err(err, errcap, "cannot read a metadata file entry");
                return -1;
            }
            if (tag_id(fe) != UDF_TAG_FE && tag_id(fe) != UDF_TAG_EFE)
                continue;       /* an unusable mirror stays unusable */
            now[k] = (uint32_t)(base + (uint64_t)k - start);
            put32(fe + 12, now[k]);
            seal_desc(fe, le16(fe + 10));
            if (write_sector(u, base + (uint64_t)k, fe, err, errcap) != 0)
                return -1;
        }

        int changed = 0;
        for (uint32_t s = 0; s < u->vds_len / UDF_BLOCK; s++) {
            uint8_t lvd[UDF_BLOCK];
            if (read_sector(u, (uint64_t)u->vds_loc + s, lvd) != 0 ||
                tag_id(lvd) != UDF_TAG_LVD)
                continue;
            size_t off = 440;
            uint32_t maps = le32(lvd + 268);
            for (uint32_t k = 0; k < maps && off + 2 <= UDF_BLOCK; k++) {
                size_t len = lvd[off + 1];
                if (len < 2 || off + len > UDF_BLOCK)
                    break;
                if (k == i && lvd[off] == 2 && len >= 64) {
                    put32(lvd + off + 40, now[0]);
                    put32(lvd + off + 44, now[1]);
                    changed = 1;
                }
                off += len;
            }
            seal_desc(lvd, le16(lvd + 10));
            if (write_sector(u, (uint64_t)u->vds_loc + s, lvd, err,
                             errcap) != 0)
                return -1;
        }
        if (!changed) {
            set_err(err, errcap, "logical volume descriptor not found");
            return -1;
        }
        m->meta_lbn = now[0];
        m->mirror_lbn = now[1];
        if (write_reserve_vds(u, u->img_size / UDF_BLOCK - UDF_ANCHOR_BLOCKS,
                              err, errcap) != 0)
            return -1;
    }
    return 0;
}

int udf_make_room(Udf *u, UdfNode *const *own, size_t nown, uint64_t start,
                  uint64_t size, uint64_t extra, UdfRoom *out, char *err,
                  size_t errcap)
{
    NodeList list = {u, NULL, 0, 0};
    RoomRange *range = NULL;
    size_t nrange = 0, *up = NULL, moves_cap = 0;
    RoomGroup *group = NULL;
    size_t *of = NULL, ngroup = 0;
    UdfNodeId parents[128];
    int rc = -1;

    memset(out, 0, sizeof(*out));
    if (!nown || !size || start % UDF_BLOCK || size % UDF_BLOCK ||
        extra % UDF_BLOCK) {
        set_err(err, errcap, "invalid space request");
        return -1;
    }
    if (udf_walk_tree(u, u->root, parents, 0, collect_node, &list, err,
                      errcap) != 0)
        goto done;

    /* Physical ranges of all file data, then groups of files sharing some. */
    for (size_t i = 0; i < list.n; i++)
        nrange += list.node[i]->next;
    range = (RoomRange *)xmalloc((nrange + 1) * sizeof(*range));
    nrange = 0;
    for (size_t i = 0; i < list.n; i++)
        for (size_t k = 0; k < list.node[i]->next; k++) {
            const PfExtent *e = &list.node[i]->ext[k];
            if (e->phys == UINT64_MAX || !e->len || in_metadata(u, e->phys))
                continue;
            range[nrange].lo = e->phys;
            range[nrange].hi = e->phys + (e->len + UDF_BLOCK - 1) /
                                             UDF_BLOCK * UDF_BLOCK;
            range[nrange++].node = i;
        }
    qsort(range, nrange, sizeof(*range), room_range_compare);
    up = (size_t *)xmalloc((list.n + 1) * sizeof(*up));
    for (size_t i = 0; i < list.n; i++)
        up[i] = i;
    for (size_t i = 0, far = 0; i < nrange; i++) {
        if (i && range[i].lo < range[far].hi)
            up[room_root(up, range[i].node)] = room_root(up, range[far].node);
        if (!i || range[i].hi > range[far].hi)
            far = i;
    }

    group = (RoomGroup *)xmalloc((list.n + 1) * sizeof(*group));
    memset(group, 0, (list.n + 1) * sizeof(*group));
    of = (size_t *)xmalloc((list.n + 1) * sizeof(*of));
    for (size_t i = 0; i < list.n; i++)
        if (room_root(up, i) == i)
            of[i] = ngroup++;
    for (size_t i = 0; i < list.n; i++)
        of[i] = of[room_root(up, i)];
    for (size_t i = 0; i < ngroup; i++)
        group[i].lo = UINT64_MAX;
    for (size_t i = 0; i < list.n; i++)
        for (size_t k = 0; k < nown; k++)
            if (list.node[i]->ref == own[k]->ref &&
                list.node[i]->lbn == own[k]->lbn)
                group[of[i]].own = 1;
    for (size_t i = 0; i < nrange; i++) {
        RoomGroup *g = &group[of[range[i].node]];
        uint64_t from = range[i].lo < g->hi ? g->hi : range[i].lo;
        if (range[i].hi > from)
            g->bytes += range[i].hi - from;
        if (range[i].lo < g->lo)
            g->lo = range[i].lo;
        if (range[i].hi > g->hi)
            g->hi = range[i].hi;
    }
    for (size_t i = 0; i < list.n; i++) {
        if (!group[of[i]].own)
            continue;
        size_t k = 0;
        while (k < nown && (list.node[i]->ref != own[k]->ref ||
                            list.node[i]->lbn != own[k]->lbn))
            k++;
        if (k == nown) {
            set_err(err, errcap, "file '%s' shares data with the 3D video",
                    list.node[i]->name);
            goto done;
        }
    }

    /* Shift large groups in rising order, each just past what precedes it.
     * claimed ends where the last shifted one does. */
    uint64_t part_end = 0, claimed = start + size;
    for (size_t i = 0; i < u->nmaps; i++)
        if (u->maps[i].kind == 0)
            part_end = ((uint64_t)u->parts[u->maps[i].part].start +
                        u->parts[u->maps[i].part].length) * UDF_BLOCK;
    for (;;) {
        size_t best = ngroup;
        for (size_t i = 0; i < nrange && range[i].lo < claimed; i++) {
            size_t at = of[range[i].node];
            const RoomGroup *g = &group[at];
            if (range[i].hi > start && !g->own && !g->shift &&
                g->bytes > UDF_SMALL_GROUP &&
                (best == ngroup || g->lo < group[best].lo))
                best = at;
        }
        if (best == ngroup)
            break;
        group[best].shift = (claimed - group[best].lo + 65535) / 65536 * 65536;
        claimed = group[best].hi + group[best].shift;
        out->shifted += group[best].bytes;
    }

    /* Everything small inside the used span goes behind it. */
    uint64_t small = 0;
    for (size_t i = 0; i < nrange && range[i].lo < claimed; i++) {
        RoomGroup *g = &group[of[range[i].node]];
        if (range[i].hi <= start || g->own || g->shift || g->placed)
            continue;
        g->placed = 1;
        g->to = small;          /* one run per group, in its old order */
        small += g->bytes;
    }
    if (system_overlap(u, 0, start, claimed)) {
        set_err(err, errcap, "volume structures are in the way");
        goto done;
    }

    uint64_t image = u->img_size, tail = claimed > image ? claimed : image;
    if (small || extra || claimed > part_end ||
        ((uint64_t)u->res_loc * UDF_BLOCK < claimed &&
         (uint64_t)u->res_loc * UDF_BLOCK + u->res_len > start)) {
        uint64_t off = 0, want = tail - image + small + extra;
        if (udf_append_data(u, (want ? want : UDF_BLOCK) / UDF_BLOCK, &off,
                            err, errcap) != 0)
            goto done;
    }
    out->extra = tail + small;

    /* Metadata last: it is appended behind the space just reserved. */
    if (system_overlap(u, 1, start, claimed)) {
        if (extend_metadata(u, 1, err, errcap) != 0)
            goto done;
    }
    if (system_overlap(u, 2, start, claimed) &&
        move_metadata_entries(u, err, errcap) != 0)
        goto done;

    uint64_t covered = 0;
    for (size_t i = 0; i < nrange; i++) {
        /* A range already covered by its predecessors is moved with them. */
        uint64_t before = covered;
        if (range[i].hi > covered)
            covered = range[i].hi;
        RoomGroup *g = &group[of[range[i].node]];
        if (!g->shift && !g->placed)
            continue;
        uint64_t lo = range[i].lo, hi = range[i].hi;
        if (lo < before)
            lo = before;
        if (lo >= hi)
            continue;
        if (out->nmoves == moves_cap) {
            moves_cap = moves_cap ? moves_cap * 2 : 64;
            out->moves = (PfMove *)xrealloc(out->moves,
                                            moves_cap * sizeof(*out->moves));
        }
        PfMove *m = &out->moves[out->nmoves++];
        memset(m, 0, sizeof(*m));
        m->src = lo;
        m->len = hi - lo;
        if (g->shift) {
            m->dst = lo + g->shift;
        } else {
            m->dst = tail + g->to;
            g->to += m->len;
            out->relocated++;
        }
    }

    for (size_t i = 0; i < list.n; i++) {
        const RoomGroup *g = &group[of[i]];
        UdfNode *n = list.node[i];
        PfExtent *next = NULL;
        size_t count = 0, cap = 0;
        if ((!g->shift && !g->placed) || !n->next)
            continue;
        for (size_t k = 0; k < n->next; k++) {
            uint64_t off = 0, len = n->ext[k].len;
            if (n->ext[k].phys == UINT64_MAX) {
                free(next);
                set_err(err, errcap, "'%s' has holes and cannot be moved",
                        n->name);
                goto done;
            }
            while (off < len) {
                uint64_t at = n->ext[k].phys + off;
                size_t j = 0, end = out->nmoves;
                while (j < end) {       /* moves are sorted by source */
                    size_t mid = j + (end - j) / 2;
                    if (out->moves[mid].src + out->moves[mid].len <= at)
                        j = mid + 1;
                    else
                        end = mid;
                }
                if (j == out->nmoves || at < out->moves[j].src) {
                    free(next);
                    set_err(err, errcap, "cannot map the data of '%s'",
                            n->name);
                    goto done;
                }
                uint64_t skip = at - out->moves[j].src;
                uint64_t take = out->moves[j].len - skip;
                if (take > len - off)
                    take = len - off;
                PfExtent *last = count ? &next[count - 1] : NULL;
                uint64_t phys = out->moves[j].dst + skip;
                /* The file keeps its own cuts: they fit its chunks. */
                if (last && off && last->phys + last->len == phys) {
                    last->len += take;
                } else {
                    if (count == cap) {
                        cap = cap ? cap * 2 : 16;
                        next = (PfExtent *)xrealloc(next,
                                                    cap * sizeof(*next));
                    }
                    next[count++] = (PfExtent){n->ext[k].logical + off, phys,
                                               take};
                }
                off += take;
            }
        }
        int bad = udf_rewrite_file(u, n, next, count, n->size, err, errcap);
        free(next);
        if (bad)
            goto done;
    }
    rc = 0;

done:
    for (size_t i = 0; i < list.n; i++)
        udf_node_free(list.node[i]);
    free(list.node);
    free(range);
    free(up);
    free(group);
    free(of);
    if (rc) {
        free(out->moves);
        memset(out, 0, sizeof(*out));
    }
    return rc;
}

void udf_node_reload(Udf *u, UdfNode *n)
{
    UdfNode *fresh = load_node(u, n->ref, n->lbn, n->name);
    UdfNode old = *n;
    *n = *fresh;
    *fresh = old;
    udf_node_free(fresh);
}

Udf *udf_open(PfImage *img)
{
    Udf *u = (Udf *)xmalloc(sizeof(*u));
    memset(u, 0, sizeof(*u));
    u->img = img;
    u->img_size = pf_image_size(img);

    uint64_t sectors = u->img_size / UDF_BLOCK;
    uint8_t blk[UDF_BLOCK];
    uint8_t *avdp = NULL;

    uint64_t candidates[3];
    candidates[0] = 256;
    candidates[1] = sectors > 256 ? sectors - 256 : 0;
    candidates[2] = sectors ? sectors - 1 : 0;
    for (int i = 0; i < 3; i++) {
        if (candidates[i] >= sectors)
            continue;
        if (read_sector(u, candidates[i], blk) != 0)
            continue;
        if (tag_id(blk) == UDF_TAG_AVDP) {
            avdp = (uint8_t *)xmalloc(UDF_BLOCK);
            memcpy(avdp, blk, UDF_BLOCK);
            u->avdp_sec = (uint32_t)candidates[i];
            break;
        }
    }
    if (!avdp)
        pf_fatal("UDF: no anchor volume descriptor found; not a valid Blu-ray ISO");

    uint32_t vds_len = le32(avdp + 16);
    uint32_t vds_loc = le32(avdp + 20);
    uint32_t res_len = le32(avdp + 24);
    uint32_t res_loc = le32(avdp + 28);
    free(avdp);
    u->vds_loc = vds_loc;
    u->vds_len = vds_len;
    u->res_loc = res_loc;
    u->res_len = res_len;

    if (vds_len == 0 || vds_len > 1024u * 1024u)
        pf_fatal("UDF: invalid volume descriptor sequence length");

    uint8_t *lvd = NULL;
    for (int pass = 0; pass < 2; pass++) {
        uint32_t loc = pass == 0 ? vds_loc : res_loc;
        uint32_t len = pass == 0 ? vds_len : res_len;
        if (loc == 0 || len == 0)
            continue;
        for (uint32_t i = 0; i < (len + UDF_BLOCK - 1) / UDF_BLOCK; i++) {
            if (read_sector(u, (uint64_t)loc + i, blk) != 0)
                break;
            uint16_t tag = tag_id(blk);
            if (tag == UDF_TAG_PD) {
                uint16_t part = le16(blk + 22);
                if (part < UDF_MAX_PARTS) {
                    u->parts[part].valid = 1;
                    u->parts[part].start = le32(blk + 188);
                    u->parts[part].length = le32(blk + 192);
                }
                if (u->npd < sizeof(u->pd_sectors) / sizeof(u->pd_sectors[0]))
                    u->pd_sectors[u->npd++] = (uint32_t)((uint64_t)loc + i);
            } else if (tag == UDF_TAG_LVD) {
                uint32_t iloc = le32(blk + 436);
                uint32_t ilen = le32(blk + 432);
                if (!lvd) {
                    lvd = (uint8_t *)xmalloc(UDF_BLOCK);
                    memcpy(lvd, blk, UDF_BLOCK);
                }
                if (iloc && ilen && u->nlvid < 2) {
                    int seen = 0;
                    for (size_t k = 0; k < u->nlvid; k++)
                        if (u->lvid_loc[k] == iloc)
                            seen = 1;
                    if (!seen) {
                        u->lvid_loc[u->nlvid] = iloc;
                        u->lvid_len[u->nlvid] = ilen;
                        u->nlvid++;
                    }
                }
            } else if (tag == UDF_TAG_TD) {
                break;
            }
        }
    }
    if (!lvd)
        pf_fatal("UDF: volume descriptor sequence has no logical volume descriptor");

    if (le32(lvd + 212) != UDF_BLOCK)
        pf_fatal("UDF: logical block size %u is not supported",
                 le32(lvd + 212));

    uint16_t revision = le16(lvd + 240);
    snprintf(u->version, sizeof(u->version), "%u.%02x",
             revision >> 8, revision & 0xFF);

    u->fsd_lbn = le32(lvd + 252);
    u->fsd_ref = le16(lvd + 256);

    uint32_t nmaps = le32(lvd + 268);
    if (nmaps > UDF_MAX_MAPS)
        pf_fatal("UDF: too many partition maps (%u)", nmaps);

    size_t off = 440;
    for (uint32_t i = 0; i < nmaps; i++) {
        if (off + 2 > UDF_BLOCK)
            pf_fatal("UDF: partition map table is truncated");
        uint8_t type = lvd[off];
        uint8_t len = lvd[off + 1];
        if (len < 2 || off + len > UDF_BLOCK)
            pf_fatal("UDF: invalid partition map length");
        UdfMap *m = &u->maps[u->nmaps];
        memset(m, 0, sizeof(*m));
        if (type == 1) {
            if (len < 6)
                pf_fatal("UDF: invalid physical partition map");
            m->kind = 0;
            m->part = le16(lvd + off + 4);
            m->phys_ref = -1;
            u->nmaps++;
        } else if (type == 2 && len >= 64 &&
                   memcmp(lvd + off + 5, "*UDF Metadata Partition", 23) == 0) {
            m->kind = 1;
            m->part = le16(lvd + off + 38);
            m->phys_ref = -1;
            m->meta_lbn = le32(lvd + off + 40);
            m->mirror_lbn = le32(lvd + off + 44);
            m->alloc_unit = le32(lvd + off + 52);
            m->align_unit = le16(lvd + off + 56);
            m->ext = NULL;
            m->mirror = NULL;
            u->nmaps++;
        } else {
            pf_fatal("UDF: unsupported partition map type %u", type);
        }
        off += len;
    }

    setup_metadata_maps(u);

    /* File set descriptor and root directory. */
    uint64_t fsd_sec = part_sector(u, u->fsd_ref, u->fsd_lbn);
    if (read_sector(u, fsd_sec, blk) != 0 || tag_id(blk) != UDF_TAG_FSD)
        pf_fatal("UDF: file set descriptor not found");
    uint32_t root_lbn = le32(blk + 404);
    uint16_t root_ref = le16(blk + 408);
    u->root = load_node(u, root_ref, root_lbn, "/");

    /* Volume identifier: the logical volume descriptor holds the full name. */
    decode_dstring(lvd + 84, 128, u->volume_id, sizeof(u->volume_id));
    if (!u->volume_id[0]) {
        for (uint32_t i = 0; i < (vds_len + UDF_BLOCK - 1) / UDF_BLOCK; i++) {
            if (read_sector(u, (uint64_t)vds_loc + i, blk) != 0)
                break;
            uint16_t tag = tag_id(blk);
            if (tag == UDF_TAG_PVD) {
                decode_dstring(blk + 24, 32, u->volume_id, sizeof(u->volume_id));
                break;
            }
            if (tag == UDF_TAG_TD)
                break;
        }
    }

    free(lvd);
    detect_encryption(u);
    return u;
}

static void free_map(UdfMap *m)
{
    free(m->ext);
    free(m->mirror);
}

void udf_close(Udf *u)
{
    if (!u)
        return;
    udf_node_free(u->root);
    for (size_t i = 0; i < u->nmaps; i++)
        free_map(&u->maps[i]);
    free(u);
}
