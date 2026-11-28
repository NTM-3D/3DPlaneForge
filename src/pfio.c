/* 64-bit image I/O, sector cache and undo journal. */
#include "pfio.h"
#include "pf.h"

#include <stdlib.h>
#include <string.h>
#include <errno.h>

#ifdef _WIN32
#  include <io.h>
#  define PF_SEEK(f, o) _fseeki64((f), (long long)(o), SEEK_SET)
#  define PF_SEEK_END(f) _fseeki64((f), 0, SEEK_END)
#  define PF_TELL(f)    _ftelli64(f)
#  define PF_SYNC(f)    _commit(_fileno(f))
#  define PF_TRUNC(f, n) _chsize_s(_fileno(f), (long long)(n))
#else
#  include <unistd.h>
#  define PF_SEEK(f, o) fseeko((f), (off_t)(o), SEEK_SET)
#  define PF_SEEK_END(f) fseeko((f), 0, SEEK_END)
#  define PF_TELL(f)    ((long long)ftello(f))
#  define PF_SYNC(f)    fsync(fileno(f))
#  define PF_TRUNC(f, n) ftruncate(fileno(f), (off_t)(n))
#endif

#define PF_CACHE_SLOTS 256
#define PF_JOURNAL_MAGIC "PFUNDO01"
#define PF_PENDING_MEMORY_SECTORS 4096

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

    PfIoStats stats;
};

static void *xmalloc(size_t n)
{
    void *p = malloc(n ? n : 1);
    if (!p)
        pf_fatal("out of memory");
    return p;
}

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

static PfPending *pending_create(PfImage *img, uint64_t sec, size_t within,
                                 const void *buf, size_t len)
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
    if (read_original(img, sec, p->bytes) != 0) {
        free(p->bytes);
        free(p);
        return NULL;
    }
    memcpy(p->bytes + PF_SECTOR_SIZE, p->bytes, PF_SECTOR_SIZE);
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

int pf_image_read(PfImage *img, uint64_t off, void *buf, size_t len)
{
    if (len == 0)
        return 0;
    if (off > img->size || len > img->size - off)
        return -1;

    /* Large reads bypass the sector cache but still reflect buffered edits. */
    if (len >= 4096) {
        if (raw_read_at(img, off, buf, len) != 0)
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
            if (raw_read_at(img, sec * PF_SECTOR_SIZE, secbuf, PF_SECTOR_SIZE) != 0)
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
            p = pending_create(img, sec, within, src, n);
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

int pf_image_has_changes(const PfImage *img) { return img->pending_count != 0; }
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

/* Open an existing journal and collect its header and sector set. */
static int journal_open(const char *jpath, uint64_t *orig_size,
                        uint32_t *count, SecSet *seen, FILE **out)
{
    FILE *j = fopen(jpath, "r+b");
    if (!j)
        return -1;

    char magic[8];
    if (fread(magic, 1, 8, j) != 8 || memcmp(magic, PF_JOURNAL_MAGIC, 8) != 0 ||
        fread(orig_size, 1, 8, j) != 8 ||
        fread(count, 1, 4, j) != 4 || *count > 100000000u) {
        fclose(j);
        return -2;
    }

    if (PF_SEEK_END(j) != 0) {
        fclose(j);
        return -2;
    }
    long long end = PF_TELL(j);
    uint64_t expected = 20u + (uint64_t)*count * (8u + PF_SECTOR_SIZE);
    if (end < 0 || (uint64_t)end != expected ||
        PF_SEEK(j, 20) != 0) {
        fclose(j);
        return -2;
    }

    secset_init(seen, *count);
    for (uint32_t i = 0; i < *count; i++) {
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

static int pending_compare(const void *a, const void *b)
{
    const PfPending *x = *(PfPending *const *)a;
    const PfPending *y = *(PfPending *const *)b;
    return x->sec < y->sec ? -1 : x->sec > y->sec;
}

int pf_image_commit(PfImage *img)
{
    if (img->pending_count == 0)
        return 0;
    if (!img->writable)
        return -1;

    char jpath[4096];
    pf_image_journal_path(img->path, jpath, sizeof(jpath));

    uint64_t orig_size = img->orig_size;
    uint32_t count = 0;
    SecSet seen;
    memset(&seen, 0, sizeof(seen));
    FILE *j = NULL;
    int append = 0;

    FILE *probe = fopen(jpath, "rb");
    if (probe) {
        fclose(probe);
        int rc = journal_open(jpath, &orig_size, &count, &seen, &j);
        if (rc == -2) {
            fprintf(stderr, "undo journal '%s' is invalid\n", jpath);
            return -1;
        }
        if (rc != 0) {
            fprintf(stderr, "cannot open undo journal '%s'\n", jpath);
            return -1;
        }
        append = 1;
    }

    PfPending **ordered = (PfPending **)xmalloc(
        img->pending_count * sizeof(*ordered));
    size_t nordered = 0;
    for (size_t i = 0; i < img->pending_cap; i++)
        if (img->pending[i])
            ordered[nordered++] = img->pending[i];
    qsort(ordered, nordered, sizeof(*ordered), pending_compare);

    uint32_t fresh = 0;
    for (size_t i = 0; i < nordered; i++) {
        PfPending *p = ordered[i];
        if (p->sec * PF_SECTOR_SIZE < orig_size &&
            (!append || !secset_has(&seen, p->sec)))
            fresh++;
    }

    long long old_end = 0;
    int ok = 1;
    if (append) {
        old_end = 20 + (long long)count * (8 + PF_SECTOR_SIZE);
        if (PF_SEEK(j, old_end) != 0)
            ok = 0;
    } else {
        j = fopen(jpath, "wb");
        if (!j) {
            fprintf(stderr, "cannot create undo journal '%s'\n", jpath);
            secset_free(&seen);
            free(ordered);
            return -1;
        }
        if (fwrite(PF_JOURNAL_MAGIC, 1, 8, j) != 8 ||
            fwrite(&orig_size, 1, 8, j) != 8 ||
            fwrite(&fresh, 1, 4, j) != 4)
            ok = 0;
    }

    uint8_t secbuf[2 * PF_SECTOR_SIZE];
    for (size_t i = 0; ok && i < nordered; i++) {
        PfPending *p = ordered[i];
        if (p->sec * PF_SECTOR_SIZE >= orig_size ||
            (append && secset_has(&seen, p->sec)))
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
    if (ok && (fflush(j) != 0 || PF_SYNC(j) != 0))
        ok = 0;
    if (fclose(j) != 0)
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
    secset_free(&seen);

    uint64_t image_pos = UINT64_MAX;
    for (size_t i = 0; i < nordered; i++) {
        PfPending *p = ordered[i];
        uint64_t off = p->sec * PF_SECTOR_SIZE;
        size_t n = 0;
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
            free(ordered);
            return -1;
        }
        if ((image_pos != off && PF_SEEK(img->fp, off) != 0) ||
            fwrite(secbuf + PF_SECTOR_SIZE, 1, n, img->fp) != n) {
            fprintf(stderr, "cannot write image sector %llu\n",
                    (unsigned long long)p->sec);
            free(ordered);
            return -1;
        }
        image_pos = off + n;
        img->stats.sectors_written++;
        img->stats.bytes_written += n;
    }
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
    if (img->pending_stage) {
        fclose(img->pending_stage);
        img->pending_stage = NULL;
        img->pending_stage_size = 0;
        img->pending_stage_pos = 0;
        img->pending_stage_op = STAGE_NONE;
    }
    return 0;
}

int pf_image_undo(const char *path)
{
    char jpath[4096];
    pf_image_journal_path(path, jpath, sizeof(jpath));

    FILE *j = fopen(jpath, "rb");
    if (!j) {
        fprintf(stderr, "no undo journal found: %s\n", jpath);
        return -1;
    }
    char magic[8];
    uint64_t orig_size = 0;
    uint32_t count = 0;
    if (fread(magic, 1, 8, j) != 8 || memcmp(magic, PF_JOURNAL_MAGIC, 8) != 0 ||
        fread(&orig_size, 1, 8, j) != 8 ||
        fread(&count, 1, 4, j) != 4) {
        fclose(j);
        fprintf(stderr, "undo journal is invalid: %s\n", jpath);
        return -1;
    }
    if (count > 100000000u) {
        fclose(j);
        fprintf(stderr, "undo journal is implausibly large: %s\n", jpath);
        return -1;
    }

    FILE *img = fopen(path, "r+b");
    if (!img) {
        fclose(j);
        fprintf(stderr, "cannot open '%s' for undo\n", path);
        return -1;
    }

    int ok = 1;
    uint8_t secbuf[PF_SECTOR_SIZE];
    for (uint32_t i = 0; i < count && ok; i++) {
        uint64_t sec = 0;
        if (fread(&sec, 1, 8, j) != 8 ||
            fread(secbuf, 1, PF_SECTOR_SIZE, j) != PF_SECTOR_SIZE ||
            PF_SEEK(img, sec * PF_SECTOR_SIZE) != 0 ||
            fwrite(secbuf, 1, PF_SECTOR_SIZE, img) != PF_SECTOR_SIZE)
            ok = 0;
    }
    if (ok && fflush(img) != 0)
        ok = 0;
    if (ok && PF_TRUNC(img, orig_size) != 0)
        ok = 0;
    if (ok && PF_SYNC(img) != 0)
        ok = 0;
    fclose(img);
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
