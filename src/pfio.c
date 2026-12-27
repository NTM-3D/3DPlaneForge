/* 64-bit image I/O, sector cache and undo journal. */
#include "pfio.h"
#include "pf.h"

#include <stdlib.h>
#include <string.h>
#include <errno.h>

#ifdef _WIN32
#  define WIN32_LEAN_AND_MEAN
#  include <windows.h>
#  include <io.h>
#  define PF_SEEK(f, o) _fseeki64((f), (long long)(o), SEEK_SET)
#  define PF_SEEK_END(f) _fseeki64((f), 0, SEEK_END)
#  define PF_TELL(f)    _ftelli64(f)
#  define PF_SYNC(f)    _commit(_fileno(f))
#  define PF_TRUNC(f, n) _chsize_s(_fileno(f), (long long)(n))
#else
#  include <sys/statvfs.h>
#  include <unistd.h>
#  define PF_SEEK(f, o) fseeko((f), (off_t)(o), SEEK_SET)
#  define PF_SEEK_END(f) fseeko((f), 0, SEEK_END)
#  define PF_TELL(f)    ((long long)ftello(f))
#  define PF_SYNC(f)    fsync(fileno(f))
#  define PF_TRUNC(f, n) ftruncate(fileno(f), (off_t)(n))
#endif

#define PF_CACHE_SLOTS 256
#define PF_JOURNAL_MAGIC    "PFUNDO02"
#define PF_JOURNAL_MAGIC_V1 "PFUNDO01"
#define PF_PENDING_MEMORY_SECTORS 4096
#define PF_SEEN_LIMIT 200000u

enum { STAGE_NONE, STAGE_READ, STAGE_WRITE };

typedef struct {
    uint64_t sec;
    uint64_t stamp;
    int      valid;
    uint8_t  data[PF_SECTOR_SIZE];
} PfCacheSlot;

typedef struct {
    uint64_t sec;
    uint64_t stage_off;
    uint8_t *bytes;
} PfPending;

struct PfImage {
    char    *path;
    FILE    *fp;
    uint64_t size;
    uint64_t orig_size;
    int      writable;

    PfCacheSlot cache[PF_CACHE_SLOTS];
    uint64_t    clock;

    PfPending **pending;
    size_t      pending_cap;
    size_t      pending_count;
    FILE       *pending_stage;
    uint64_t    pending_stage_size;
    uint64_t    pending_stage_pos;
    int         pending_stage_op;

    PfMove     *moves;          /* sorted by target, without overlap */
    size_t      nmoves;
    FILE      **files;          /* closed with the image */
    size_t      nfiles;
    PfWriteProgress progress;
    void       *progress_ctx;
    int         skip_undo;

    PfIoStats stats;
};

static void *xmalloc(size_t n)
{
    void *p = malloc(n ? n : 1);
    if (!p)
        pf_fatal("out of memory");
    return p;
}

static int base_read(PfImage *img, uint64_t off, uint8_t *buf, size_t len);
static int move_covers(const PfImage *img, uint64_t off);

static uint64_t hash_sector(uint64_t sec)
{
    return sec * UINT64_C(11400714819323198485);
}

static PfPending *pending_find(PfImage *img, uint64_t sec)
{
    if (img->pending_cap == 0)
        return NULL;
    size_t mask = img->pending_cap - 1;
    size_t i = (size_t)(hash_sector(sec) & mask);
    for (;;) {
        PfPending *p = img->pending[i];
        if (!p)
            return NULL;
        if (p->sec == sec)
            return p;
        i = (i + 1) & mask;
    }
}

static void pending_grow(PfImage *img)
{
    size_t ncap = img->pending_cap ? img->pending_cap * 2 : 1024;
    PfPending **nt = (PfPending **)calloc(ncap, sizeof(PfPending *));
    if (!nt)
        pf_fatal("out of memory");
    size_t mask = ncap - 1;
    for (size_t k = 0; k < img->pending_cap; k++) {
        PfPending *p = img->pending[k];
        if (!p)
            continue;
        size_t i = (size_t)(hash_sector(p->sec) & mask);
        while (nt[i])
            i = (i + 1) & mask;
        nt[i] = p;
    }
    free(img->pending);
    img->pending = nt;
    img->pending_cap = ncap;
}

static int raw_read_at(PfImage *img, uint64_t off, void *buf, size_t len)
{
    if (PF_SEEK(img->fp, off) != 0)
        return -1;
    size_t got = fread(buf, 1, len, img->fp);
    uint64_t original_left = off < img->orig_size ? img->orig_size - off : 0;
    size_t required = original_left < len ? (size_t)original_left : len;
    if (got < required || ferror(img->fp))
        return -1;
    if (got < len)
        memset((uint8_t *)buf + got, 0, len - got);
    img->stats.bytes_read += got;
    return 0;
}

/* Original contents of one sector, read straight from the image file. */
static int read_original(PfImage *img, uint64_t sec, uint8_t *out)
{
    uint64_t off = sec * PF_SECTOR_SIZE;
    memset(out, 0, PF_SECTOR_SIZE);
    if (off >= img->size)
        return 0;
    size_t n = (size_t)(img->size - off);
    if (n > PF_SECTOR_SIZE)
        n = PF_SECTOR_SIZE;
    return raw_read_at(img, off, out, n);
}

static int pending_spill(PfImage *img)
{
    FILE *stage = tmpfile();
    if (!stage)
        return -1;
    uint64_t off = 0;
    for (size_t i = 0; i < img->pending_cap; i++) {
        PfPending *p = img->pending[i];
        if (!p)
            continue;
        p->stage_off = off;
        if (fwrite(p->bytes, 1, 2 * PF_SECTOR_SIZE, stage) !=
            2 * PF_SECTOR_SIZE) {
            fclose(stage);
            return -1;
        }
        off += 2 * PF_SECTOR_SIZE;
    }
    if (fflush(stage) != 0) {
        fclose(stage);
        return -1;
    }
    for (size_t i = 0; i < img->pending_cap; i++) {
        PfPending *p = img->pending[i];
        if (p) {
            free(p->bytes);
            p->bytes = NULL;
        }
    }
    img->pending_stage = stage;
    img->pending_stage_size = off;
    img->pending_stage_pos = off;
    img->pending_stage_op = STAGE_WRITE;
    return 0;
}

static int stage_seek(PfImage *img, uint64_t off, int op)
{
    FILE *stage = img->pending_stage;
    if (!stage || off > INT64_MAX)
        return -1;
    if ((img->pending_stage_pos != off || img->pending_stage_op != op) &&
        PF_SEEK(stage, off) != 0) {
        img->pending_stage_pos = UINT64_MAX;
        img->pending_stage_op = STAGE_NONE;
        return -1;
    }
    return 0;
}

static int stage_result(PfImage *img, uint64_t off, size_t len, size_t done,
                        int op)
{
    if (done != len) {
        img->pending_stage_pos = UINT64_MAX;
        img->pending_stage_op = STAGE_NONE;
        return -1;
    }
    img->pending_stage_pos = off + len;
    img->pending_stage_op = op;
    return 0;
}

static int stage_read(PfImage *img, uint64_t off, void *buf, size_t len)
{
    if (off > INT64_MAX || len > (uint64_t)INT64_MAX - off ||
        stage_seek(img, off, STAGE_READ) != 0)
        return -1;
    return stage_result(img, off, len, fread(buf, 1, len, img->pending_stage),
                        STAGE_READ);
}

static int stage_write(PfImage *img, uint64_t off, const void *buf, size_t len)
{
    if (off > INT64_MAX || len > (uint64_t)INT64_MAX - off ||
        stage_seek(img, off, STAGE_WRITE) != 0)
        return -1;
    return stage_result(img, off, len, fwrite(buf, 1, len, img->pending_stage),
                        STAGE_WRITE);
}

static int pending_read(PfImage *img, const PfPending *p, size_t off,
                        void *buf, size_t len)
{
    size_t pos = PF_SECTOR_SIZE + off;
    if (p->bytes) {
        memcpy(buf, p->bytes + pos, len);
        return 0;
    }
    return stage_read(img, p->stage_off + pos, buf, len);
}

static int pending_write(PfImage *img, PfPending *p, size_t off,
                         const void *buf, size_t len)
{
    size_t pos = PF_SECTOR_SIZE + off;
    if (p->bytes) {
        memcpy(p->bytes + pos, buf, len);
        return 0;
    }
    return stage_write(img, p->stage_off + pos, buf, len);
}

static int pending_read_pair(PfImage *img, const PfPending *p, uint8_t *buf)
{
    if (p->bytes) {
        memcpy(buf, p->bytes, 2 * PF_SECTOR_SIZE);
        return 0;
    }
    return stage_read(img, p->stage_off, buf, 2 * PF_SECTOR_SIZE);
}

/* 'original' is the sector as stored in the image, or NULL to read it. */
static PfPending *pending_create(PfImage *img, uint64_t sec, size_t within,
                                 const void *buf, size_t len,
                                 const void *original)
{
    if (!img->pending_stage &&
        img->pending_count >= PF_PENDING_MEMORY_SECTORS &&
        pending_spill(img) != 0)
        return NULL;
    if (img->pending_cap == 0 ||
        (img->pending_count + 1) * 10 >= img->pending_cap * 7)
        pending_grow(img);

    PfPending *p = (PfPending *)xmalloc(sizeof(*p));
    memset(p, 0, sizeof(*p));
    p->sec = sec;
    p->bytes = (uint8_t *)xmalloc(2 * PF_SECTOR_SIZE);
    if (original)
        memcpy(p->bytes, original, PF_SECTOR_SIZE);
    else if (read_original(img, sec, p->bytes) != 0) {
        free(p->bytes);
        free(p);
        return NULL;
    }
    if (move_covers(img, sec * PF_SECTOR_SIZE)) {
        if (base_read(img, sec * PF_SECTOR_SIZE, p->bytes + PF_SECTOR_SIZE,
                      PF_SECTOR_SIZE) != 0) {
            free(p->bytes);
            free(p);
            return NULL;
        }
    } else {
        memcpy(p->bytes + PF_SECTOR_SIZE, p->bytes, PF_SECTOR_SIZE);
    }
    memcpy(p->bytes + PF_SECTOR_SIZE + within, buf, len);
    if (img->pending_stage) {
        p->stage_off = img->pending_stage_size;
        if (stage_write(img, p->stage_off, p->bytes, 2 * PF_SECTOR_SIZE) != 0) {
            free(p->bytes);
            free(p);
            return NULL;
        }
        img->pending_stage_size += 2 * PF_SECTOR_SIZE;
        free(p->bytes);
        p->bytes = NULL;
    }

    size_t mask = img->pending_cap - 1;
    size_t i = (size_t)(hash_sector(sec) & mask);
    while (img->pending[i])
        i = (i + 1) & mask;
    img->pending[i] = p;
    img->pending_count++;

    for (int k = 0; k < PF_CACHE_SLOTS; k++)
        if (img->cache[k].valid && img->cache[k].sec == sec)
            img->cache[k].valid = 0;
    return p;
}

PfImage *pf_image_open(const char *path, int writable)
{
    PfImage *img = (PfImage *)xmalloc(sizeof(*img));
    memset(img, 0, sizeof(*img));
    size_t plen = strlen(path);
    img->path = (char *)xmalloc(plen + 1);
    memcpy(img->path, path, plen + 1);

    img->fp = fopen(path, writable ? "r+b" : "rb");
    if (img->fp && writable)
        img->writable = 1;
    else if (!img->fp && writable)
        img->fp = fopen(path, "rb");
    if (!img->fp) {
        free(img->path);
        free(img);
        return NULL;
    }

    if (PF_SEEK_END(img->fp) == 0) {
        long long n = PF_TELL(img->fp);
        if (n > 0)
            img->size = (uint64_t)n;
    }
    img->orig_size = img->size;
    return img;
}

void pf_image_close(PfImage *img)
{
    if (!img)
        return;
    if (img->fp)
        fclose(img->fp);
    if (img->pending) {
        for (size_t i = 0; i < img->pending_cap; i++) {
            if (img->pending[i])
                free(img->pending[i]->bytes);
            free(img->pending[i]);
        }
        free(img->pending);
    }
    if (img->pending_stage)
        fclose(img->pending_stage);
    for (size_t i = 0; i < img->nfiles; i++)
        fclose(img->files[i]);
    free(img->files);
    free(img->moves);
    free(img->path);
    free(img);
}

const char *pf_image_path(const PfImage *img) { return img->path; }
uint64_t pf_image_size(const PfImage *img) { return img->size; }
uint64_t pf_image_original_size(const PfImage *img) { return img->orig_size; }
int pf_image_writable(const PfImage *img) { return img->writable; }

static int cache_lookup(PfImage *img, uint64_t sec, uint8_t *out)
{
    for (int i = 0; i < PF_CACHE_SLOTS; i++) {
        PfCacheSlot *c = &img->cache[i];
        if (c->valid && c->sec == sec) {
            c->stamp = ++img->clock;
            memcpy(out, c->data, PF_SECTOR_SIZE);
            return 1;
        }
    }
    return 0;
}

static void cache_store(PfImage *img, uint64_t sec, const uint8_t *data)
{
    int slot = 0;
    uint64_t oldest = UINT64_MAX;
    for (int i = 0; i < PF_CACHE_SLOTS; i++) {
        if (!img->cache[i].valid) { slot = i; break; }
        if (img->cache[i].stamp < oldest) {
            oldest = img->cache[i].stamp;
            slot = i;
        }
    }
    img->cache[slot].valid = 1;
    img->cache[slot].sec = sec;
    img->cache[slot].stamp = ++img->clock;
    memcpy(img->cache[slot].data, data, PF_SECTOR_SIZE);
}

static int overlay_pending(PfImage *img, uint64_t off, uint8_t *buf, size_t len)
{
    if (img->pending_count == 0 || len == 0)
        return 0;
    uint64_t first = off / PF_SECTOR_SIZE;
    uint64_t last = (off + len - 1) / PF_SECTOR_SIZE;
    for (uint64_t sec = first; sec <= last; sec++) {
        PfPending *p = pending_find(img, sec);
        if (!p)
            continue;
        uint64_t base = sec * PF_SECTOR_SIZE;
        uint64_t s = off > base ? off : base;
        uint64_t e = off + len;
        uint64_t end = base + PF_SECTOR_SIZE;
        if (e > end)
            e = end;
        if (s < e &&
            pending_read(img, p, (size_t)(s - base),
                         buf + (size_t)(s - off), (size_t)(e - s)) != 0)
            return -1;
    }
    return 0;
}

/* ── moved ranges ───────────────────────────────────────────────────── */

/* Large rewrites are not staged sector by sector.  A move only records where
 * the new contents of an image range come from: another range of the image as
 * it was opened, or a file.  Reads see the result at once; the data is copied
 * when the changes are committed. */

/* First move that ends behind off. */
static size_t move_find(const PfImage *img, uint64_t off)
{
    size_t lo = 0, hi = img->nmoves;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (img->moves[mid].dst + img->moves[mid].len <= off)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

static int move_covers(const PfImage *img, uint64_t off)
{
    size_t i = move_find(img, off);
    return i < img->nmoves && img->moves[i].dst <= off;
}

static int file_read_at(FILE *fp, uint64_t off, void *buf, size_t len)
{
    return PF_SEEK(fp, off) == 0 && fread(buf, 1, len, fp) == len ? 0 : -1;
}

/* Image contents without the staged sectors: moved ranges, else the file. */
static int base_read(PfImage *img, uint64_t off, uint8_t *buf, size_t len)
{
    size_t i = move_find(img, off);
    while (len) {
        const PfMove *m = i < img->nmoves ? &img->moves[i] : NULL;
        size_t n = len;
        int rc;
        if (m && m->dst <= off) {
            uint64_t left = m->dst + m->len - off;
            if (n > left)
                n = (size_t)left;
            uint64_t src = m->src + (off - m->dst);
            rc = m->file ? file_read_at(m->file, src, buf, n)
                         : raw_read_at(img, src, buf, n);
            i++;
        } else {
            if (m && n > m->dst - off)
                n = (size_t)(m->dst - off);
            rc = raw_read_at(img, off, buf, n);
        }
        if (rc != 0)
            return -1;
        buf += n;
        off += n;
        len -= n;
    }
    return 0;
}

static int move_compare(const void *a, const void *b)
{
    const PfMove *x = (const PfMove *)a, *y = (const PfMove *)b;
    return (x->dst > y->dst) - (x->dst < y->dst);
}

static void move_push(PfMove **v, size_t *n, size_t *cap, PfMove m)
{
    if (!m.len)
        return;
    if (*n == *cap) {
        *cap = *cap ? *cap * 2 : 64;
        PfMove *nv = (PfMove *)realloc(*v, *cap * sizeof(*nv));
        if (!nv)
            pf_fatal("out of memory");
        *v = nv;
    }
    (*v)[(*n)++] = m;
}

int pf_image_move(PfImage *img, const PfMove *moves, size_t count)
{
    if (!img->writable)
        return -1;
    if (!count)
        return 0;

    PfMove *want = (PfMove *)xmalloc(count * sizeof(*want));
    memcpy(want, moves, count * sizeof(*want));
    qsort(want, count, sizeof(*want), move_compare);
    for (size_t i = 0; i < count; i++) {
        const PfMove *m = &want[i];
        if (!m->len || m->dst % PF_SECTOR_SIZE || m->len % PF_SECTOR_SIZE ||
            m->src % PF_SECTOR_SIZE || m->dst > img->size ||
            m->len > img->size - m->dst ||
            (!m->file && (m->src > img->size || m->len > img->size - m->src)) ||
            (i && want[i - 1].dst + want[i - 1].len > m->dst)) {
            free(want);
            return -1;
        }
    }

    /* Resolve image sources through earlier moves to where the bytes are. */
    PfMove *next = NULL;
    size_t nnext = 0, cap = 0;
    for (size_t i = 0; i < count; i++) {
        PfMove m = want[i];
        if (m.file) {
            move_push(&next, &nnext, &cap, m);
            continue;
        }
        size_t k = move_find(img, m.src);
        while (m.len) {
            const PfMove *old = k < img->nmoves ? &img->moves[k] : NULL;
            PfMove part = m;
            if (old && old->dst <= m.src) {
                uint64_t left = old->dst + old->len - m.src;
                if (part.len > left)
                    part.len = left;
                part.file = old->file;
                part.src = old->src + (m.src - old->dst);
                k++;
            } else if (old && part.len > old->dst - m.src) {
                part.len = old->dst - m.src;
            }
            move_push(&next, &nnext, &cap, part);
            m.dst += part.len;
            m.src += part.len;
            m.len -= part.len;
        }
    }

    /* Staged sectors travel with their range; those a move covers are gone. */
    typedef struct { uint64_t dst; uint8_t data[PF_SECTOR_SIZE]; } Carried;
    Carried *carried = NULL;
    size_t ncarried = 0, ccap = 0;
    PfPending **old_table = img->pending;
    size_t old_cap = img->pending_cap;
    int ok = 1;
    for (size_t i = 0; ok && i < old_cap; i++) {
        PfPending *p = old_table[i];
        if (!p)
            continue;
        uint64_t off = p->sec * PF_SECTOR_SIZE;
        for (size_t k = 0; k < count; k++) {
            if (want[k].file || off < want[k].src ||
                off - want[k].src >= want[k].len)
                continue;
            if (ncarried == ccap) {
                ccap = ccap ? ccap * 2 : 16;
                Carried *nc = (Carried *)realloc(carried, ccap * sizeof(*nc));
                if (!nc)
                    pf_fatal("out of memory");
                carried = nc;
            }
            carried[ncarried].dst = want[k].dst + (off - want[k].src);
            if (pending_read(img, p, 0, carried[ncarried].data,
                             PF_SECTOR_SIZE) != 0)
                ok = 0;
            ncarried++;
        }
    }
    if (!ok) {
        free(carried);
        free(next);
        free(want);
        return -1;
    }

    /* What is left of the earlier moves. */
    for (size_t i = 0; i < img->nmoves; i++) {
        PfMove m = img->moves[i];
        for (size_t k = 0; k < count && m.len; k++) {
            uint64_t end = want[k].dst + want[k].len;
            if (end <= m.dst)
                continue;
            if (want[k].dst >= m.dst + m.len)
                break;
            if (want[k].dst > m.dst) {
                PfMove head = m;
                head.len = want[k].dst - m.dst;
                move_push(&next, &nnext, &cap, head);
            }
            uint64_t cut = end - m.dst;
            if (cut > m.len)
                cut = m.len;
            m.dst += cut;
            m.src += cut;
            m.len -= cut;
        }
        move_push(&next, &nnext, &cap, m);
    }
    qsort(next, nnext, sizeof(*next), move_compare);

    img->pending = NULL;
    img->pending_cap = 0;
    size_t kept = 0;
    for (size_t i = 0; i < old_cap; i++) {
        PfPending *p = old_table[i];
        if (!p)
            continue;
        uint64_t off = p->sec * PF_SECTOR_SIZE;
        size_t lo = 0, hi = count;
        while (lo < hi) {
            size_t mid = lo + (hi - lo) / 2;
            if (want[mid].dst + want[mid].len <= off)
                lo = mid + 1;
            else
                hi = mid;
        }
        if (lo < count && want[lo].dst <= off) {
            free(p->bytes);
            free(p);
            continue;
        }
        if (img->pending_cap == 0 || (kept + 1) * 10 >= img->pending_cap * 7)
            pending_grow(img);
        size_t mask = img->pending_cap - 1;
        size_t at = (size_t)(hash_sector(p->sec) & mask);
        while (img->pending[at])
            at = (at + 1) & mask;
        img->pending[at] = p;
        kept++;
    }
    free(old_table);
    img->pending_count = kept;

    free(img->moves);
    img->moves = next;
    img->nmoves = nnext;
    for (int k = 0; k < PF_CACHE_SLOTS; k++)
        img->cache[k].valid = 0;

    for (size_t i = 0; ok && i < ncarried; i++)
        if (pf_image_write(img, carried[i].dst, carried[i].data,
                           PF_SECTOR_SIZE) != 0)
            ok = 0;
    free(carried);
    free(want);
    return ok ? 0 : -1;
}

void pf_image_on_progress(PfImage *img, PfWriteProgress fn, void *ctx)
{
    img->progress = fn;
    img->progress_ctx = ctx;
}

void pf_image_own_file(PfImage *img, FILE *fp)
{
    FILE **nf = (FILE **)realloc(img->files,
                                 (img->nfiles + 1) * sizeof(*nf));
    if (!nf)
        pf_fatal("out of memory");
    img->files = nf;
    img->files[img->nfiles++] = fp;
}

int pf_image_read(PfImage *img, uint64_t off, void *buf, size_t len)
{
    if (len == 0)
        return 0;
    if (off > img->size || len > img->size - off)
        return -1;

    /* Large reads bypass the sector cache but still reflect buffered edits. */
    if (len >= 4096) {
        if (base_read(img, off, (uint8_t *)buf, len) != 0)
            return -1;
        return overlay_pending(img, off, (uint8_t *)buf, len);
    }

    uint8_t *dst = (uint8_t *)buf;
    uint64_t pos = off;
    size_t left = len;
    while (left) {
        uint64_t sec = pos / PF_SECTOR_SIZE;
        size_t within = (size_t)(pos % PF_SECTOR_SIZE);
        size_t n = PF_SECTOR_SIZE - within;
        if (n > left)
            n = left;

        PfPending *p = pending_find(img, sec);
        uint8_t secbuf[PF_SECTOR_SIZE];
        if (p) {
            if (pending_read(img, p, 0, secbuf, PF_SECTOR_SIZE) != 0)
                return -1;
        } else if (!cache_lookup(img, sec, secbuf)) {
            if (base_read(img, sec * PF_SECTOR_SIZE, secbuf,
                          PF_SECTOR_SIZE) != 0)
                return -1;
            cache_store(img, sec, secbuf);
        }
        memcpy(dst, secbuf + within, n);
        dst += n;
        pos += n;
        left -= n;
    }
    return 0;
}

int pf_image_write(PfImage *img, uint64_t off, const void *buf, size_t len)
{
    if (!img->writable)
        return -1;
    if (len == 0)
        return 0;
    if (off > img->size || len > img->size - off)
        return -1;
    const uint8_t *src = (const uint8_t *)buf;
    uint64_t pos = off;
    size_t left = len;
    while (left) {
        uint64_t sec = pos / PF_SECTOR_SIZE;
        size_t within = (size_t)(pos % PF_SECTOR_SIZE);
        size_t n = PF_SECTOR_SIZE - within;
        if (n > left)
            n = left;

        PfPending *p = pending_find(img, sec);
        if (!p)
            p = pending_create(img, sec, within, src, n, NULL);
        else if (pending_write(img, p, within, src, n) != 0)
            p = NULL;
        if (!p) {
            fprintf(stderr, "cannot stage image sector %llu\n",
                    (unsigned long long)sec);
            return -1;
        }

        src += n;
        pos += n;
        left -= n;
    }
    return 0;
}

int pf_image_replace_sector(PfImage *img, uint64_t off, const void *buf,
                            const void *current)
{
    uint64_t sec = off / PF_SECTOR_SIZE;
    if (!img->writable || off % PF_SECTOR_SIZE || off > img->size ||
        img->size - off < PF_SECTOR_SIZE)
        return -1;
    /* A sector that is already staged keeps its first original. */
    if (pending_find(img, sec) || move_covers(img, off))
        return pf_image_write(img, off, buf, PF_SECTOR_SIZE);
    return pending_create(img, sec, 0, buf, PF_SECTOR_SIZE, current) ? 0 : -1;
}

int pf_image_extend(PfImage *img, uint64_t new_size)
{
    if (!img->writable || !img->fp)
        return -1;
    if (new_size <= img->size || new_size % PF_SECTOR_SIZE != 0)
        return -1;
    img->size = new_size;
    return 0;
}

void pf_image_stats(const PfImage *img, PfIoStats *out)
{
    *out = img->stats;
}

void pf_image_print_stats(const PfImage *img)
{
    double rb = (double)img->stats.bytes_read / (1024.0 * 1024.0);
    double wb = (double)img->stats.bytes_written / (1024.0 * 1024.0);
    fprintf(stderr, "I/O: read %.1f MiB, wrote %llu sectors (%.1f MiB)\n",
            rb, (unsigned long long)img->stats.sectors_written, wb);
}

int pf_image_has_changes(const PfImage *img)
{
    return img->pending_count != 0 || img->nmoves != 0;
}
size_t pf_image_pending_sectors(const PfImage *img) { return img->pending_count; }

void pf_image_journal_path(const char *path, char *out, size_t cap)
{
    snprintf(out, cap, "%s.pf-undo", path);
}

/* Set of sector numbers already recorded in an undo journal.  A journal
 * accumulates records across several write commands, and only the first
 * snapshot of a sector holds its original contents. */
typedef struct {
    uint64_t *keys;
    size_t    cap;
} SecSet;

static size_t sec_hash(uint64_t v)
{
    v ^= v >> 33;
    v *= 0xff51afd7ed558ccdULL;
    v ^= v >> 33;
    v *= 0xc4ceb9fe1a85ec53ULL;
    v ^= v >> 33;
    return (size_t)v;
}

static void secset_init(SecSet *s, uint32_t want)
{
    size_t cap = 1024;
    while ((uint64_t)cap < (uint64_t)want * 2)
        cap <<= 1;
    s->keys = (uint64_t *)xmalloc(cap * sizeof(*s->keys));
    memset(s->keys, 0xff, cap * sizeof(*s->keys));
    s->cap = cap;
}

static void secset_free(SecSet *s)
{
    free(s->keys);
    s->keys = NULL;
    s->cap = 0;
}

static int secset_has(const SecSet *s, uint64_t v)
{
    size_t i = sec_hash(v) & (s->cap - 1);
    while (s->keys[i] != UINT64_MAX) {
        if (s->keys[i] == v)
            return 1;
        i = (i + 1) & (s->cap - 1);
    }
    return 0;
}

static void secset_add(SecSet *s, uint64_t v)
{
    size_t i = sec_hash(v) & (s->cap - 1);
    while (s->keys[i] != UINT64_MAX) {
        if (s->keys[i] == v)
            return;
        i = (i + 1) & (s->cap - 1);
    }
    s->keys[i] = v;
}

/* Journal header.  Version 2 adds the identity of the image, so a journal is
 * never applied to another image that took over the file name.  Version 1
 * journals carry no identity and stay readable. */
typedef struct {
    int      version;
    uint64_t orig_size;
    uint32_t count;
    uint64_t identity;      /* 0 when unknown */
    uint64_t size;          /* header bytes before the first record */
} JournalHeader;

static uint32_t image_le32(const uint8_t *p)
{
    return p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

/* Hash of the UDF primary volume descriptor, which holds the volume names and
 * the recording time.  No edit rewrites that descriptor.  Returns 0 when the
 * file has none. */
static uint64_t image_identity(FILE *fp)
{
    uint8_t blk[PF_SECTOR_SIZE];
    if (PF_SEEK(fp, UINT64_C(256) * PF_SECTOR_SIZE) != 0 ||
        fread(blk, 1, sizeof(blk), fp) != sizeof(blk) ||
        blk[0] != 2 || blk[1] != 0)
        return 0;
    uint32_t blocks = image_le32(blk + 16) / PF_SECTOR_SIZE;
    uint64_t loc = image_le32(blk + 20);
    if (blocks > 256)
        blocks = 256;
    for (uint32_t i = 0; i < blocks; i++) {
        if (PF_SEEK(fp, (loc + i) * PF_SECTOR_SIZE) != 0 ||
            fread(blk, 1, sizeof(blk), fp) != sizeof(blk))
            return 0;
        if (blk[0] != 1 || blk[1] != 0)
            continue;
        uint64_t h = UINT64_C(14695981039346656037);
        for (size_t k = 16; k < 512; k++)
            h = (h ^ blk[k]) * UINT64_C(1099511628211);
        return h ? h : 1;
    }
    return 0;
}

static int journal_read_header(FILE *j, JournalHeader *h)
{
    char magic[8];
    memset(h, 0, sizeof(*h));
    if (fread(magic, 1, 8, j) != 8)
        return -1;
    if (memcmp(magic, PF_JOURNAL_MAGIC, 8) == 0)
        h->version = 2;
    else if (memcmp(magic, PF_JOURNAL_MAGIC_V1, 8) == 0)
        h->version = 1;
    else
        return -1;
    if (fread(&h->orig_size, 1, 8, j) != 8 ||
        fread(&h->count, 1, 4, j) != 4 || h->count > 100000000u)
        return -1;
    h->size = 20;
    if (h->version == 2) {
        if (fread(&h->identity, 1, 8, j) != 8)
            return -1;
        h->size += 8;
    }
    return 0;
}

/* Refuse a journal that cannot belong to the open image.  Edits never make an
 * image smaller than it was when the journal was created. */
static int journal_check_image(const JournalHeader *h, FILE *img,
                               const char *path, const char *jpath)
{
    long long size = PF_SEEK_END(img) == 0 ? PF_TELL(img) : -1;
    if (size < 0 || (uint64_t)size < h->orig_size ||
        (h->identity && image_identity(img) != h->identity)) {
        fprintf(stderr, "undo journal '%s' belongs to a different image than "
                "'%s'; nothing was changed\n", jpath, path);
        return -1;
    }
    return 0;
}

/* Open an existing journal and collect its header and sector set. */
static int journal_open(const char *jpath, JournalHeader *head, SecSet *seen,
                        FILE **out)
{
    FILE *j = fopen(jpath, "r+b");
    if (!j)
        return -1;

    if (journal_read_header(j, head) != 0 || PF_SEEK_END(j) != 0) {
        fclose(j);
        return -2;
    }
    long long end = PF_TELL(j);
    uint64_t expected = head->size +
                        (uint64_t)head->count * (8u + PF_SECTOR_SIZE);
    if (end < 0 || (uint64_t)end != expected ||
        PF_SEEK(j, head->size) != 0) {
        fclose(j);
        return -2;
    }

    /* A long journal is not read back.  A sector may then be recorded twice;
     * undo runs from the end, so its first record still wins. */
    if (head->count > PF_SEEN_LIMIT) {
        *out = j;
        return 0;
    }
    secset_init(seen, head->count);
    for (uint32_t i = 0; i < head->count; i++) {
        uint64_t sec = 0;
        if (fread(&sec, 1, 8, j) != 8 ||
            PF_SEEK(j, PF_TELL(j) + PF_SECTOR_SIZE) != 0) {
            secset_free(seen);
            fclose(j);
            return -2;
        }
        secset_add(seen, sec);
    }
    *out = j;
    return 0;
}

/* ── applying moves ─────────────────────────────────────────────────── */

#define MOVE_BATCH  (32u * 1024 * 1024)
#define BLOCK_BYTES (1024u * 1024)
#define BLOCK_SLOTS 96

/* Sectors saved because a later step still reads them from the image. */
typedef struct {
    uint64_t off;               /* image offset of the original bytes */
    uint64_t len;
    uint64_t at;                /* offset in the temporary file */
} SavedRun;

typedef struct {
    PfImage  *img;
    uint8_t  *block[BLOCK_SLOTS];
    uint64_t  no[BLOCK_SLOTS];
    uint64_t  stamp[BLOCK_SLOTS];
    uint64_t  clock;
    FILE     *saved;
    uint64_t  saved_size;
    SavedRun *runs;
    size_t    nruns, runcap;
} Originals;

/* Contents of the image before this commit.  Neighbouring ranges are needed
 * twice, for the journal and as a source, so whole blocks are kept. */
static int originals_read(Originals *o, uint64_t off, uint8_t *buf, size_t len)
{
    while (len) {
        size_t n = len;
        const SavedRun *hit = NULL;
        for (size_t i = 0; i < o->nruns; i++) {
            const SavedRun *r = &o->runs[i];
            if (off >= r->off && off - r->off < r->len)
                hit = r;
            else if (r->off > off && r->off - off < n)
                n = (size_t)(r->off - off);
        }
        if (hit) {
            uint64_t left = hit->off + hit->len - off;
            if (n > left)
                n = (size_t)left;
            if (file_read_at(o->saved, hit->at + (off - hit->off), buf, n))
                return -1;
        } else {
            uint64_t no = off / BLOCK_BYTES;
            size_t within = (size_t)(off % BLOCK_BYTES);
            int slot = 0;
            if (n > BLOCK_BYTES - within)
                n = BLOCK_BYTES - within;
            for (int k = 0; k < BLOCK_SLOTS; k++) {
                if (o->block[k] && o->no[k] == no) {
                    slot = k;
                    break;
                }
                if (!o->block[slot])
                    continue;
                if (!o->block[k] || o->stamp[k] < o->stamp[slot])
                    slot = k;
            }
            if (!o->block[slot] || o->no[slot] != no) {
                if (!o->block[slot])
                    o->block[slot] = (uint8_t *)xmalloc(BLOCK_BYTES);
                o->no[slot] = UINT64_MAX;
                if (raw_read_at(o->img, no * BLOCK_BYTES, o->block[slot],
                                BLOCK_BYTES) != 0)
                    return -1;
                o->no[slot] = no;
            }
            o->stamp[slot] = ++o->clock;
            memcpy(buf, o->block[slot] + within, n);
        }
        off += n;
        buf += n;
        len -= n;
    }
    return 0;
}

static int originals_save(Originals *o, uint64_t off, const uint8_t *buf,
                          uint64_t len)
{
    if (!o->saved && !(o->saved = tmpfile()))
        return -1;
    if (PF_SEEK(o->saved, o->saved_size) != 0 ||
        fwrite(buf, 1, (size_t)len, o->saved) != len || fflush(o->saved) != 0)
        return -1;
    if (o->nruns == o->runcap) {
        o->runcap = o->runcap ? o->runcap * 2 : 64;
        SavedRun *nr = (SavedRun *)realloc(o->runs,
                                           o->runcap * sizeof(*nr));
        if (!nr)
            pf_fatal("out of memory");
        o->runs = nr;
    }
    o->runs[o->nruns++] = (SavedRun){off, len, o->saved_size};
    o->saved_size += len;
    return 0;
}

static int journal_sync(FILE *j)
{
    return fflush(j) == 0 && PF_SYNC(j) == 0 ? 0 : -1;
}

/* Order in which moves are carried out.  Data that moves towards the end is
 * copied last part first, data that moves towards the start first part first,
 * so a copy rarely overwrites what is still to be read.  Neighbouring moves
 * of one direction form a group; groups are done from the end. */
typedef struct {
    PfMove *left;               /* what remains of every move */
    size_t  group;              /* moves before the current group */
    size_t  begin, end;         /* unfinished moves of the group */
    int     up;                 /* the group moves towards the end */
} MoveOrder;

static int next_piece(MoveOrder *o, uint64_t limit, PfMove *piece)
{
    if (o->begin == o->end) {
        int dir = 0;
        o->end = o->begin = o->group;
        while (o->begin) {
            const PfMove *m = &o->left[o->begin - 1];
            int d = m->file || m->src == m->dst ? 0 : m->dst > m->src ? 1 : -1;
            if (d && dir && d != dir)
                break;
            if (d)
                dir = d;
            o->begin--;
        }
        if (o->begin == o->end)
            return 0;
        o->group = o->begin;
        o->up = dir >= 0;
    }
    PfMove *m = &o->left[o->up ? o->end - 1 : o->begin];
    *piece = *m;
    if (piece->len > limit)
        piece->len = limit;
    m->len -= piece->len;
    if (o->up) {
        piece->dst += m->len;
        piece->src += m->len;
        if (!m->len)
            o->end--;
    } else {
        m->dst += piece->len;
        m->src += piece->len;
        if (!m->len)
            o->begin++;
    }
    return 1;
}

/* An unfinished move still reads from this image range. */
static int still_needed(const PfMove *left, size_t n, uint64_t off,
                        uint64_t len)
{
    for (size_t i = 0; i < n; i++)
        if (!left[i].file && left[i].src < off + len &&
            left[i].src + left[i].len > off)
            return 1;
    return 0;
}

/* Copy every move.  The originals of a batch reach the journal before the
 * batch overwrites them, so an interrupted run can be undone.
 * Without a journal (j is NULL) the old contents are read only where another
 * move still needs them. */
static int apply_moves(PfImage *img, FILE *j, const JournalHeader *head,
                       const SecSet *seen, uint32_t *count)
{
    Originals orig;
    memset(&orig, 0, sizeof(orig));
    orig.img = img;
    uint8_t *fresh = (uint8_t *)xmalloc(MOVE_BATCH);
    uint8_t *old = (uint8_t *)xmalloc(MOVE_BATCH);
    uint8_t *rec = (uint8_t *)xmalloc(PF_IO_CHUNK);
    size_t piece_cap = 0, npiece;
    MoveOrder order;
    memset(&order, 0, sizeof(order));
    order.left = (PfMove *)xmalloc(img->nmoves * sizeof(*order.left));
    if (img->nmoves)
        memcpy(order.left, img->moves, img->nmoves * sizeof(*order.left));
    PfMove *piece = NULL;
    uint64_t total = 0, done = 0;
    int ok = 1;

    for (size_t i = 0; i < img->nmoves; i++)
        total += img->moves[i].len;
    order.group = order.begin = order.end = img->nmoves;
    if (img->progress)
        img->progress(0, total, img->progress_ctx);

    while (ok) {
        size_t used = 0;
        PfMove m1;
        npiece = 0;
        while (used < MOVE_BATCH && next_piece(&order, MOVE_BATCH - used, &m1)) {
            move_push(&piece, &npiece, &piece_cap, m1);
            used += (size_t)m1.len;
        }
        if (!npiece)
            break;
        qsort(piece, npiece, sizeof(*piece), move_compare);

        size_t at = 0;
        for (size_t k = 0; ok && k < npiece; k++) {
            const PfMove *m = &piece[k];
            size_t n = (size_t)m->len;
            if ((m->file ? file_read_at(m->file, m->src, fresh + at, n)
                         : originals_read(&orig, m->src, fresh + at, n)) != 0 ||
                overlay_pending(img, m->dst, fresh + at, n) != 0)
                ok = 0;
            size_t have = m->dst >= img->orig_size ? 0
                          : m->dst + n > img->orig_size
                              ? (size_t)(img->orig_size - m->dst) : n;
            memset(old + at + have, 0, n - have);
            if (ok && have &&
                (j || still_needed(order.left, img->nmoves, m->dst, m->len)) &&
                originals_read(&orig, m->dst, old + at, have))
                ok = 0;
            at += n;
        }

        /* Keep what an unfinished move still has to read from here. */
        at = 0;
        for (size_t k = 0; ok && k < npiece; k++) {
            const PfMove *m = &piece[k];
            for (size_t i = 0; ok && i < img->nmoves; i++) {
                const PfMove *r = &order.left[i];
                uint64_t a = r->src > m->dst ? r->src : m->dst;
                uint64_t b = r->src + r->len < m->dst + m->len
                                 ? r->src + r->len : m->dst + m->len;
                if (!r->file && a < b &&
                    originals_save(&orig, a, old + at + (a - m->dst),
                                   b - a) != 0)
                    ok = 0;
            }
            at += (size_t)m->len;
        }

        /* Journal, then image; equal sectors are left alone. */
        for (int pass = j ? 0 : 1; ok && pass < 2; pass++) {
            uint32_t added = 0;
            size_t rlen = 0;
            uint64_t run_off = 0;
            at = 0;
            for (size_t k = 0; ok && k < npiece; k++) {
                const PfMove *m = &piece[k];
                for (uint64_t s = 0; ok && s < m->len; s += PF_SECTOR_SIZE) {
                    uint64_t off = m->dst + s;
                    int original = off < img->orig_size;
                    int same = j && original &&
                               memcmp(fresh + at + s, old + at + s,
                                      PF_SECTOR_SIZE) == 0;
                    uint64_t sec = off / PF_SECTOR_SIZE;
                    size_t need = pass ? PF_SECTOR_SIZE : 8 + PF_SECTOR_SIZE;
                    if (same || (!pass && (!original ||
                                           off >= head->orig_size ||
                                           (seen->keys &&
                                            secset_has(seen, sec)))))
                        continue;
                    if (rlen && (rlen + need > PF_IO_CHUNK ||
                                 (pass && off != run_off + rlen))) {
                        if ((pass && PF_SEEK(img->fp, run_off) != 0) ||
                            fwrite(rec, 1, rlen, pass ? img->fp : j) != rlen)
                            ok = 0;
                        rlen = 0;
                    }
                    if (!rlen)
                        run_off = off;
                    if (!pass) {
                        memcpy(rec + rlen, &sec, 8);
                        memcpy(rec + rlen + 8, old + at + s, PF_SECTOR_SIZE);
                        added++;
                    } else {
                        memcpy(rec + rlen, fresh + at + s, PF_SECTOR_SIZE);
                        img->stats.sectors_written++;
                        img->stats.bytes_written += PF_SECTOR_SIZE;
                    }
                    rlen += need;
                }
                at += (size_t)m->len;
            }
            if (ok && rlen &&
                ((pass && PF_SEEK(img->fp, run_off) != 0) ||
                 fwrite(rec, 1, rlen, pass ? img->fp : j) != rlen))
                ok = 0;
            if (!pass && added) {
                uint32_t sum = *count + added;
                if (!ok || journal_sync(j) != 0 || PF_SEEK(j, 16) != 0 ||
                    fwrite(&sum, 1, 4, j) != 4 || journal_sync(j) != 0 ||
                    PF_SEEK_END(j) != 0)
                    ok = 0;
                else
                    *count = sum;
            } else if (pass && ok && fflush(img->fp) != 0) {
                ok = 0;
            }
        }
        done += used;
        if (ok && img->progress)
            img->progress(done, total, img->progress_ctx);
    }

    for (int k = 0; k < BLOCK_SLOTS; k++)
        free(orig.block[k]);
    if (orig.saved)
        fclose(orig.saved);
    free(orig.runs);
    free(piece);
    free(order.left);
    free(rec);
    free(old);
    free(fresh);
    return ok ? 0 : -1;
}

/* Free bytes on the volume that holds path, or UINT64_MAX when unknown. */
static uint64_t free_space(const char *path)
{
    char dir[4096];
    snprintf(dir, sizeof(dir), "%s", path);
    char *cut = strrchr(dir, '/');
#ifdef _WIN32
    char *back = strrchr(dir, '\\');
    if (back && (!cut || back > cut))
        cut = back;
    ULARGE_INTEGER avail;
    if (cut)
        cut[1] = '\0';
    return GetDiskFreeSpaceExA(cut ? dir : NULL, &avail, NULL, NULL)
               ? (uint64_t)avail.QuadPart : UINT64_MAX;
#else
    struct statvfs st;
    if (cut)
        cut[1] = '\0';
    return statvfs(cut ? dir : ".", &st) == 0
               ? (uint64_t)st.f_bavail * st.f_frsize : UINT64_MAX;
#endif
}

static int pending_compare(const void *a, const void *b)
{
    const PfPending *x = *(PfPending *const *)a;
    const PfPending *y = *(PfPending *const *)b;
    return x->sec < y->sec ? -1 : x->sec > y->sec;
}

void pf_image_skip_undo(PfImage *img)
{
    img->skip_undo = 1;
}

int pf_image_has_journal(const PfImage *img)
{
    char jpath[4096];
    pf_image_journal_path(img->path, jpath, sizeof(jpath));
    FILE *f = fopen(jpath, "rb");
    if (f)
        fclose(f);
    return f != NULL;
}

uint64_t pf_image_free_space(const PfImage *img)
{
    return free_space(img->path);
}

static int commit_changes(PfImage *img, int *touched)
{
    if (!pf_image_has_changes(img))
        return 0;
    if (!img->writable)
        return -1;

    char jpath[4096];
    pf_image_journal_path(img->path, jpath, sizeof(jpath));

    JournalHeader head;
    memset(&head, 0, sizeof(head));
    head.orig_size = img->orig_size;
    SecSet seen;
    memset(&seen, 0, sizeof(seen));
    FILE *j = NULL;
    int append = 0;

    FILE *probe = fopen(jpath, "rb");
    if (probe && img->skip_undo) {
        fclose(probe);
        fprintf(stderr, "'%s' has an undo file that would no longer fit; "
                "nothing was changed\n", img->path);
        return -1;
    }
    if (probe) {
        fclose(probe);
        int rc = journal_open(jpath, &head, &seen, &j);
        if (rc == -2) {
            fprintf(stderr, "undo journal '%s' is invalid\n", jpath);
            return -1;
        }
        if (rc != 0) {
            fprintf(stderr, "cannot open undo journal '%s'\n", jpath);
            return -1;
        }
        if (journal_check_image(&head, img->fp, img->path, jpath) != 0) {
            fclose(j);
            secset_free(&seen);
            return -1;
        }
        append = 1;
    }
    uint64_t orig_size = head.orig_size;
    uint32_t count = head.count;

    /* A rewrite of whole films needs that much room for its journal. */
    uint64_t rewritten = 0;
    for (size_t i = 0; i < img->nmoves; i++)
        rewritten += img->moves[i].len;
    if (rewritten) {
        uint64_t grown = img->size > img->orig_size
                             ? img->size - img->orig_size : 0;
        uint64_t need = grown + (img->skip_undo
                                     ? 0 : rewritten + rewritten / 128);
        uint64_t have = free_space(img->path);
        if (have < need) {
            fprintf(stderr, "not enough free space to write "
                    "'%s': %.1f GB needed, %.1f GB free; nothing was "
                    "changed\n", img->path, (double)need / 1e9,
                    (double)have / 1e9);
            if (append)
                fclose(j);
            secset_free(&seen);
            return -1;
        }
    }

    /* Staged sectors inside a moved range are written with it. */
    PfPending **ordered = (PfPending **)xmalloc(
        (img->pending_count + 1) * sizeof(*ordered));
    size_t nordered = 0;
    for (size_t i = 0; i < img->pending_cap; i++)
        if (img->pending[i] &&
            !move_covers(img, img->pending[i]->sec * PF_SECTOR_SIZE))
            ordered[nordered++] = img->pending[i];
    qsort(ordered, nordered, sizeof(*ordered), pending_compare);

    uint32_t fresh = 0;
    for (size_t i = 0; i < nordered; i++) {
        PfPending *p = ordered[i];
        if (p->sec * PF_SECTOR_SIZE < orig_size &&
            (!seen.keys || !secset_has(&seen, p->sec)))
            fresh++;
    }

    long long old_end = 0;
    int ok = 1;
    if (append) {
        old_end = (long long)head.size + (long long)count * (8 + PF_SECTOR_SIZE);
        if (PF_SEEK(j, old_end) != 0)
            ok = 0;
    } else if (!img->skip_undo) {
        j = fopen(jpath, "wb");
        if (!j) {
            fprintf(stderr, "cannot create undo journal '%s'\n", jpath);
            secset_free(&seen);
            free(ordered);
            return -1;
        }
        uint64_t identity = image_identity(img->fp);
        if (fwrite(PF_JOURNAL_MAGIC, 1, 8, j) != 8 ||
            fwrite(&orig_size, 1, 8, j) != 8 ||
            fwrite(&fresh, 1, 4, j) != 4 ||
            fwrite(&identity, 1, 8, j) != 8)
            ok = 0;
    }

    uint8_t secbuf[2 * PF_SECTOR_SIZE];
    for (size_t i = 0; j && ok && i < nordered; i++) {
        PfPending *p = ordered[i];
        if (p->sec * PF_SECTOR_SIZE >= orig_size ||
            (seen.keys && secset_has(&seen, p->sec)))
            continue;
        if (pending_read_pair(img, p, secbuf) != 0) {
            fprintf(stderr, "cannot read staged image sector %llu\n",
                    (unsigned long long)p->sec);
            ok = 0;
        } else if (fwrite(&p->sec, 1, 8, j) != 8 ||
            fwrite(secbuf, 1, PF_SECTOR_SIZE, j) != PF_SECTOR_SIZE)
            ok = 0;
    }

    if (ok && append) {
        uint32_t total = count + fresh;
        if (PF_SEEK(j, 16) != 0 ||
            fwrite(&total, 1, 4, j) != 4)
            ok = 0;
    }
    if (j && ok && (fflush(j) != 0 || PF_SYNC(j) != 0))
        ok = 0;
    if (j && fclose(j) != 0)
        ok = 0;
    if (!ok) {
        if (append) {
            FILE *fix = fopen(jpath, "r+b");
            if (fix) {
                int repaired = PF_SEEK(fix, 16) == 0 &&
                               fwrite(&count, 1, 4, fix) == 4 &&
                               fflush(fix) == 0 &&
                               PF_TRUNC(fix, (uint64_t)old_end) == 0 &&
                               PF_SYNC(fix) == 0;
                if (!repaired)
                    fprintf(stderr, "cannot restore undo journal '%s'\n",
                            jpath);
                fclose(fix);
            } else
                fprintf(stderr, "cannot restore undo journal '%s'\n", jpath);
        } else {
            if (remove(jpath) != 0 && errno != ENOENT)
                fprintf(stderr, "cannot remove incomplete undo journal '%s'\n",
                        jpath);
        }
        secset_free(&seen);
        free(ordered);
        fprintf(stderr, "cannot write undo journal '%s'\n", jpath);
        return -1;
    }

    *touched = 1;
    if (img->nmoves) {
        uint32_t recorded = append ? count + fresh : fresh;
        int bad = 1;
        j = img->skip_undo ? NULL : fopen(jpath, "r+b");
        if (img->skip_undo) {
            bad = apply_moves(img, NULL, &head, &seen, &recorded) != 0;
        } else if (j) {
            bad = PF_SEEK_END(j) != 0 ||
                  apply_moves(img, j, &head, &seen, &recorded) != 0;
            if (fclose(j) != 0)
                bad = 1;
        }
        if (bad) {
            secset_free(&seen);
            free(ordered);
            return -1;
        }
    }
    secset_free(&seen);

    uint8_t *run = (uint8_t *)xmalloc(PF_IO_CHUNK);
    uint64_t run_off = 0;
    size_t run_len = 0;
    for (size_t i = 0; i <= nordered; i++) {
        PfPending *p = i < nordered ? ordered[i] : NULL;
        uint64_t off = p ? p->sec * PF_SECTOR_SIZE : 0;
        size_t n = 0;
        /* Neighbouring sectors go out in one write. */
        if (run_len && (!p || off != run_off + run_len ||
                        run_len + PF_SECTOR_SIZE > PF_IO_CHUNK)) {
            if (PF_SEEK(img->fp, run_off) != 0 ||
                fwrite(run, 1, run_len, img->fp) != run_len) {
                fprintf(stderr, "cannot write image sector %llu\n",
                        (unsigned long long)(run_off / PF_SECTOR_SIZE));
                free(run);
                free(ordered);
                return -1;
            }
            run_len = 0;
        }
        if (!p)
            break;
        if (off < img->size) {
            n = PF_SECTOR_SIZE;
            if (n > img->size - off)
                n = (size_t)(img->size - off);
        }
        if (n == 0)
            continue;
        if (pending_read_pair(img, p, secbuf) != 0) {
            fprintf(stderr, "cannot read staged image sector %llu\n",
                    (unsigned long long)p->sec);
            free(run);
            free(ordered);
            return -1;
        }
        if (!run_len)
            run_off = off;
        memcpy(run + run_len, secbuf + PF_SECTOR_SIZE, n);
        run_len += n;
        img->stats.sectors_written++;
        img->stats.bytes_written += n;
    }
    free(run);
    /* Flush the data before resizing: buffered writes would otherwise move
     * the end of file past the truncation point. */
    if (fflush(img->fp) != 0) {
        fprintf(stderr, "cannot flush image '%s'\n", img->path);
        free(ordered);
        return -1;
    }
    if (PF_TRUNC(img->fp, img->size) != 0) {
        fprintf(stderr, "cannot resize image '%s'\n", img->path);
        free(ordered);
        return -1;
    }
    if (PF_SYNC(img->fp) != 0) {
        fprintf(stderr, "cannot flush image '%s'\n", img->path);
        free(ordered);
        return -1;
    }

    free(ordered);
    for (size_t i = 0; i < img->pending_cap; i++) {
        if (img->pending[i])
            free(img->pending[i]->bytes);
        free(img->pending[i]);
    }
    memset(img->pending, 0, img->pending_cap * sizeof(PfPending *));
    img->pending_count = 0;
    free(img->moves);
    img->moves = NULL;
    img->nmoves = 0;
    if (img->pending_stage) {
        fclose(img->pending_stage);
        img->pending_stage = NULL;
        img->pending_stage_size = 0;
        img->pending_stage_pos = 0;
        img->pending_stage_op = STAGE_NONE;
    }
    return 0;
}

int pf_image_commit(PfImage *img)
{
    int touched = 0;
    int rc = commit_changes(img, &touched);
    if (rc && touched)
        fprintf(stderr, img->skip_undo
                ? "cannot finish writing '%s'; it is damaged and has no "
                  "undo file\n"
                : "cannot finish writing '%s'; run -undo to restore it\n",
                img->path);
    return rc;
}

static int image_undo(const char *path, int dry_run, uint32_t *sectors,
                      uint64_t *orig_size)
{
    char jpath[4096];
    pf_image_journal_path(path, jpath, sizeof(jpath));

    FILE *j = fopen(jpath, "rb");
    if (!j) {
        fprintf(stderr, "no undo journal found: %s\n", jpath);
        return -1;
    }
    JournalHeader head;
    if (journal_read_header(j, &head) != 0) {
        fclose(j);
        fprintf(stderr, "undo journal is invalid: %s\n", jpath);
        return -1;
    }

    FILE *img = fopen(path, dry_run ? "rb" : "r+b");
    if (!img) {
        fclose(j);
        fprintf(stderr, "cannot open '%s' for undo\n", path);
        return -1;
    }
    if (journal_check_image(&head, img, path, jpath) != 0) {
        fclose(img);
        fclose(j);
        return -1;
    }
    if (sectors)
        *sectors = head.count;
    if (orig_size)
        *orig_size = head.orig_size;
    if (dry_run) {
        if (!sectors)
            printf("Dry run: would restore %lu sector(s) and the original size of "
                   "%llu bytes in '%s'; nothing written\n",
                   (unsigned long)head.count,
                   (unsigned long long)head.orig_size, path);
        fclose(img);
        fclose(j);
        return 0;
    }

    /* Blocks of records from the end, so the first record of a sector is
     * restored last.  Rising sectors in a block go out in long writes. */
    enum { RECORD = 8 + PF_SECTOR_SIZE, RECORDS = PF_IO_CHUNK / RECORD };
    int ok = 1;
    uint8_t *run = (uint8_t *)xmalloc(2 * PF_IO_CHUNK);
    uint8_t *joined = run + PF_IO_CHUNK;
    for (uint32_t left = head.count; left && ok;) {
        uint32_t n = left < RECORDS ? left : RECORDS;
        left -= n;
        if (PF_SEEK(j, head.size + (uint64_t)left * RECORD) != 0 ||
            fread(run, RECORD, n, j) != n) {
            ok = 0;
            break;
        }
        uint64_t prev = 0, sec = 0;
        int rising = 1;
        for (uint32_t i = 0; i < n; i++, prev = sec) {
            memcpy(&sec, run + (size_t)i * RECORD, 8);
            if (i && sec <= prev)
                rising = 0;
        }
        for (uint32_t i = 0; i < n && ok;) {
            uint32_t k = rising ? i : n - 1 - i, len = 0;
            uint64_t first, next;
            memcpy(&first, run + (size_t)k * RECORD, 8);
            do {
                memcpy(joined + (size_t)len * PF_SECTOR_SIZE,
                       run + (size_t)(k + len) * RECORD + 8, PF_SECTOR_SIZE);
                len++;
                if (rising && i + len < n)
                    memcpy(&next, run + (size_t)(k + len) * RECORD, 8);
            } while (rising && i + len < n && next == first + len);
            if (PF_SEEK(img, first * PF_SECTOR_SIZE) != 0 ||
                fwrite(joined, PF_SECTOR_SIZE, len, img) != len)
                ok = 0;
            i += len;
        }
    }
    free(run);
    if (ok && fflush(img) != 0)
        ok = 0;
    if (ok && PF_TRUNC(img, head.orig_size) != 0)
        ok = 0;
    if (ok && PF_SYNC(img) != 0)
        ok = 0;
    if (fclose(img) != 0)
        ok = 0;
    fclose(j);

    if (!ok) {
        fprintf(stderr, "cannot restore '%s' from '%s'\n", path, jpath);
        return -1;
    }

    char done[4200];
    snprintf(done, sizeof(done), "%s.done", jpath);
    remove(done);
    if (rename(jpath, done) != 0)
        remove(jpath);
    return 0;
}

int pf_image_undo(const char *path)
{
    return image_undo(path, 0, NULL, NULL);
}

int pf_image_undo_preview(const char *path)
{
    return image_undo(path, 1, NULL, NULL);
}

int pf_image_undo_quiet(const char *path, int dry_run, uint32_t *sectors,
                        uint64_t *orig_size)
{
    return image_undo(path, dry_run, sectors, orig_size);
}

/* ── extent-backed files ────────────────────────────────────────────── */
void pf_file_set(PfFile *f, PfImage *img, PfExtent *ext, int n, uint64_t size)
{
    f->img = img;
    f->ext = ext;
    f->n = n;
    f->size = size;
}

int pf_file_map(const PfFile *f, uint64_t off, uint64_t len,
                uint64_t *phys, uint64_t *avail)
{
    if (len == 0)
        return 0;
    for (int i = 0; i < f->n; i++) {
        const PfExtent *e = &f->ext[i];
        if (off >= e->logical && off < e->logical + e->len) {
            uint64_t a = e->logical + e->len - off;
            *phys = e->phys + (off - e->logical);
            *avail = a;
            return len <= a;
        }
    }
    return 0;
}

/* Logical offset inside the extent that backs it. */
static int file_locate(const PfFile *f, uint64_t off, uint64_t *phys,
                       uint64_t *avail)
{
    for (int i = 0; i < f->n; i++) {
        const PfExtent *e = &f->ext[i];
        if (off >= e->logical && off < e->logical + e->len) {
            *phys = e->phys + (off - e->logical);
            *avail = e->logical + e->len - off;
            return 1;
        }
    }
    return 0;
}

int pf_seek_from_end(FILE *f, uint32_t back)
{
    if (PF_SEEK_END(f) != 0)
        return -1;
    long long end = PF_TELL(f);
    if (end < (long long)back)
        return -1;
    return PF_SEEK(f, end - (long long)back) != 0 ? -1 : 0;
}

int pf_file_read(PfFile *f, uint64_t off, void *buf, size_t len)
{
    if (off > f->size || len > f->size - off)
        return -1;
    uint8_t *dst = (uint8_t *)buf;
    uint64_t pos = off;
    size_t left = len;
    while (left) {
        uint64_t phys = 0, avail = 0;
        if (!file_locate(f, pos, &phys, &avail))
            return -1;
        uint64_t n = left < avail ? left : avail;
        if (pf_image_read(f->img, phys, dst, (size_t)n) != 0)
            return -1;
        dst += n;
        pos += n;
        left -= (size_t)n;
    }
    return 0;
}

int pf_file_write(PfFile *f, uint64_t off, const void *buf, size_t len)
{
    if (off > f->size || len > f->size - off)
        return -1;
    const uint8_t *src = (const uint8_t *)buf;
    uint64_t pos = off;
    size_t left = len;
    while (left) {
        uint64_t phys = 0, avail = 0;
        if (!file_locate(f, pos, &phys, &avail))
            return -1;
        uint64_t n = left < avail ? left : avail;
        if (pf_image_write(f->img, phys, src, (size_t)n) != 0)
            return -1;
        src += n;
        pos += n;
        left -= (size_t)n;
    }
    return 0;
}
