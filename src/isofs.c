/* ISO command implementations. */
#include "isofs.h"
#include "bdmv.h"
#include "m2ts.h"
#include "pf.h"
#include "tswrite.h"

#include <stdarg.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>


typedef struct {
    PfImage *img;
    Udf     *udf;
    Bdmv    *bdmv;
    struct ClipMsgs *msgs;      /* plane messages of the clips read so far */
} Iso;

/* One plane message and where its bytes live in the image. */
typedef struct {
    uint8_t   *nal;
    size_t     len;
    M2tsSpan  *spans;
    size_t     nspans;
    uint8_t   *rbsp;
    size_t     rlen;
    size_t     idx;             /* offset of the OFMD block in rbsp */
    OfmdFields f;
    int        valid;
    int        duplicate;
    int        priority;        /* sent in priority packets */
} OfmdMsg;

typedef struct ClipMsgs {
    char             id[BDMV_ID_LEN];
    OfmdMsg         *v;
    size_t           n;
    size_t           cap;
    int              indexed;   /* found through the entry points */
    struct ClipMsgs *next;
} ClipMsgs;

static int full_scan;           /* -full-scan: do not use entry points */
static int undo_decided;        /* -no-undo given, or the user was asked */
static int scan_debug;
static int json_only;           /* -json: keep plain text off stdout */

/* Progress and result text of an edit; silent when JSON was asked for. */
static void say(const char *fmt, ...)
{
    if (json_only)
        return;
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
}

typedef struct {
    char        id[BDMV_ID_LEN];
    const BdmvClipPair *pair;
    ScanResult  sr;
} ClipScan;

typedef struct {
    ClipScan *v;
    size_t    n;
    size_t    cap;
} ScanCache;

/* ── small helpers ─────────────────────────────────────────────────── */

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

static void json_str(FILE *o, const char *s)
{
    fputc('"', o);
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        unsigned char c = *p;
        switch (c) {
        case '"':  fputs("\\\"", o); break;
        case '\\': fputs("\\\\", o); break;
        case '\n': fputs("\\n", o); break;
        case '\r': fputs("\\r", o); break;
        case '\t': fputs("\\t", o); break;
        case '\b': fputs("\\b", o); break;
        case '\f': fputs("\\f", o); break;
        default:
            if (c < 0x20) fprintf(o, "\\u%04x", c);
            else          fputc(c, o);
        }
    }
    fputc('"', o);
}

static void opt_int(FILE *o, int v)
{
    if (v >= 0)
        fprintf(o, "%d", v);
    else
        fputs("null", o);
}

/* ── image setup ───────────────────────────────────────────────────── */

static void write_progress(uint64_t done, uint64_t total, void *ctx)
{
    PfProgress *p = (PfProgress *)ctx;
    if (!done)
        pf_progress_start(p, "Writing", (long long)total);
    else if (done < total)
        pf_progress_tick(p, (long long)done);
    else
        pf_progress_end(p);
}

static void iso_open(Iso *iso, const char *path, int writable)
{
    memset(iso, 0, sizeof(*iso));
    iso->img = pf_image_open(path, writable);
    if (!iso->img)
        pf_fatal("cannot open '%s'", path);
    if (writable && !pf_image_writable(iso->img))
        pf_fatal("'%s' is read-only; close it or fix its permissions", path);

    static PfProgress writing;
    pf_image_on_progress(iso->img, write_progress, &writing);

    iso->udf = udf_open(iso->img);
    if (udf_is_encrypted(iso->udf))
        pf_fatal("'%s' is encrypted (%s); decrypt the image before use",
                 path, udf_encryption_reason(iso->udf));

    iso->bdmv = bdmv_open(iso->udf);
}

/* Drop all messages from 'keep' on. */
static void clip_msgs_cut(ClipMsgs *c, size_t keep)
{
    for (size_t i = keep; i < c->n; i++) {
        free(c->v[i].nal);
        free(c->v[i].spans);
        free(c->v[i].rbsp);
    }
    if (keep < c->n)
        c->n = keep;
}

static void clip_msgs_clear(ClipMsgs *c)
{
    clip_msgs_cut(c, 0);
    free(c->v);
    c->v = NULL;
    c->n = c->cap = 0;
}

/* Forget what was read from the streams, after they were rebuilt. */
static void iso_forget_msgs(Iso *iso)
{
    while (iso->msgs) {
        ClipMsgs *next = iso->msgs->next;
        clip_msgs_clear(iso->msgs);
        free(iso->msgs);
        iso->msgs = next;
    }
}

static void iso_close(Iso *iso)
{
    iso_forget_msgs(iso);
    bdmv_close(iso->bdmv);
    udf_close(iso->udf);
    pf_image_close(iso->img);
    memset(iso, 0, sizeof(*iso));
}

static int extent_range(const PfExtent *ext, size_t n, uint64_t off,
                        uint64_t len, uint64_t logical, PfExtent **out,
                        size_t *count, size_t *cap);
static int write_changed(PfFile *dst, uint64_t off, const uint8_t *buf,
                         size_t len, uint8_t *old, size_t oldcap);
static size_t without_priority(const struct ClipMsgs *msgs, size_t *units);

static void mux_error(char *err, size_t errcap, const char *message)
{
    if (err && errcap)
        snprintf(err, errcap, "%s", message);
}

static int mux_streams_equal(const BdmvStream *a, size_t na,
                             const BdmvStream *b, size_t nb, int entry_type)
{
    if (na != nb)
        return 0;
    for (size_t i = 0; i < na; i++) {
        if (a[i].pid != b[i].pid ||
            (entry_type && a[i].entry_type != b[i].entry_type) ||
            a[i].coding_type != b[i].coding_type ||
            a[i].is_secondary != b[i].is_secondary ||
            a[i].category != b[i].category ||
            memcmp(a[i].language, b[i].language, sizeof(a[i].language)))
            return 0;
    }
    return 1;
}

static int next_video_slice(M2ts *m, M2tsNal *nal)
{
    int rc;
    while ((rc = m2ts_next_nal(m, nal)) == 1)
        if (pf_is_video_slice(nal->nal_type))
            return 1;
    return rc;
}

static int mux_video_equal(PfImage *image, const PfExtent *el, size_t nl,
                           uint64_t left_size, PfImage *mux_image,
                           const PfExtent *er, size_t nr, uint64_t right_size,
                           uint16_t pid, char *err, size_t errcap)
{
    M2ts *a = m2ts_open(image, el, nl, left_size);
    M2ts *b = m2ts_open(mux_image, er, nr, right_size);
    int result = -1;
    if (!a || !b || m2ts_set_pid(a, pid) || m2ts_set_pid(b, pid)) {
        mux_error(err, errcap, "cannot initialize mux video comparison");
        goto done;
    }
    size_t slices = 0;
    for (;;) {
        M2tsNal x, y;
        int ar = next_video_slice(a, &x), br = next_video_slice(b, &y);
        if (ar < 0 || br < 0 || ar != br) {
            mux_error(err, errcap, "mux video slice count or stream differs");
            break;
        }
        if (!ar) {
            if (slices)
                result = 0;
            else
                mux_error(err, errcap, "mux video has no slices");
            break;
        }
        if (x.len != y.len || memcmp(x.data, y.data, x.len)) {
            mux_error(err, errcap, "mux video slice data differs");
            break;
        }
        slices++;
    }
done:
    if (a) m2ts_close(a);
    if (b) m2ts_close(b);
    return result;
}

int iso_validate_mux(PfImage *image, Bdmv *target, BdmvPlaylist *playlist,
                     PfImage *mux_image, Bdmv *mux_bdmv,
                     BdmvPlaylist *mux_playlist, char *err, size_t errcap)
{
    if (!image || !target || !playlist || !mux_image || !mux_bdmv ||
        !mux_playlist || image == mux_image ||
        playlist->nitems != 1 || playlist->nclips != 1 ||
        mux_playlist->nitems != 1 || mux_playlist->nclips != 1) {
        mux_error(err, errcap, "mux adoption requires two single-clip playlists");
        return -1;
    }
    if (!bdmv_playlist_inventory_complete(target) ||
        !bdmv_playlist_inventory_complete(mux_bdmv)) {
        mux_error(err, errcap, "mux adoption requires complete playlist inventories");
        return -1;
    }
    BdmvClipPair *pair = &playlist->clips[0];
    BdmvClipPair *mux_pair = &mux_playlist->clips[0];
    if (!pair->base_m2ts || !pair->dependent_m2ts || !pair->ssif ||
        !mux_pair->base_m2ts || !mux_pair->dependent_m2ts || !mux_pair->ssif ||
        strcmp(pair->base, mux_pair->base) ||
        strcmp(pair->dependent, mux_pair->dependent)) {
        mux_error(err, errcap, "mux clip identities or SSIF files do not match");
        return -1;
    }
    int found_playlist = 0, found_mux_playlist = 0;
    for (size_t i = 0; i < bdmv_playlist_count(target); i++) {
        BdmvPlaylist *other = bdmv_playlist_at(target, i);
        if (other == playlist) {
            found_playlist = 1;
            continue;
        }
        for (size_t j = 0; j < other->nitems; j++) {
            if (!strcmp(other->items[j].clip_id, pair->base) ||
                !strcmp(other->items[j].clip_id, pair->dependent) ||
                !strcmp(other->items[j].dependent_clip, pair->base) ||
                !strcmp(other->items[j].dependent_clip, pair->dependent)) {
                mux_error(err, errcap, "mux clip is referenced by another playlist");
                return -1;
            }
        }
        for (size_t j = 0; j < other->nclips; j++) {
            if (!strcmp(other->clips[j].base, pair->base) ||
                !strcmp(other->clips[j].base, pair->dependent) ||
                !strcmp(other->clips[j].dependent, pair->base) ||
                !strcmp(other->clips[j].dependent, pair->dependent)) {
                mux_error(err, errcap, "mux clip is referenced by another playlist");
                return -1;
            }
        }
    }
    for (size_t i = 0; i < bdmv_playlist_count(mux_bdmv); i++)
        if (bdmv_playlist_at(mux_bdmv, i) == mux_playlist)
            found_mux_playlist = 1;
    if (!found_playlist || !found_mux_playlist) {
        mux_error(err, errcap, "mux playlists do not belong to their images");
        return -1;
    }
    BdmvPlayItem *a = &playlist->items[0], *b = &mux_playlist->items[0];
    if (strcmp(a->clip_id, b->clip_id) ||
        strcmp(a->dependent_clip, b->dependent_clip) ||
        memcmp(a->codec, b->codec, sizeof(a->codec)) ||
        a->in_time != b->in_time || a->out_time != b->out_time ||
        a->connection_condition != b->connection_condition ||
        !mux_streams_equal(a->streams, a->nstreams, b->streams, b->nstreams, 1)) {
        mux_error(err, errcap, "mux playlist timing or streams do not match");
        return -1;
    }
    BdmvClip *clips[] = {bdmv_find_clip(target, pair->base),
                         bdmv_find_clip(target, pair->dependent)};
    BdmvClip *mux_clips[] = {bdmv_find_clip(mux_bdmv, mux_pair->base),
                             bdmv_find_clip(mux_bdmv, mux_pair->dependent)};
    for (int i = 0; i < 2; i++) {
        BdmvClip *x = clips[i], *y = mux_clips[i];
        if (!x || !y || !x->clpi || !y->clpi ||
            x->application_type != y->application_type ||
            x->clip_stream_type != y->clip_stream_type ||
            x->ts_recording_rate != y->ts_recording_rate ||
            x->presentation_start != y->presentation_start ||
            x->presentation_end != y->presentation_end ||
            !mux_streams_equal(x->streams, x->nstreams, y->streams, y->nstreams, 1) ||
            !mux_streams_equal(x->mvc_streams, x->nmvc_streams,
                               y->mvc_streams, y->nmvc_streams, 1)) {
            mux_error(err, errcap, "mux clip timing or streams do not match");
            return -1;
        }
    }
    if (clips[1]->nstreams != 0 || clips[1]->nmvc_streams != 1 ||
        clips[1]->mvc_streams[0].coding_type != 0x20 ||
        clips[1]->mvc_streams[0].is_secondary ||
        clips[0]->nmvc_streams != 0 ||
        !mux_streams_equal(a->streams, a->nstreams,
                           clips[0]->streams, clips[0]->nstreams, 0)) {
        mux_error(err, errcap, "unsupported mux clip stream layout");
        return -1;
    }
    size_t video = 0;
    for (size_t i = 0; i < clips[0]->nstreams; i++) {
        BdmvStream *s = &clips[0]->streams[i];
        if (s->is_secondary ||
            !((s->category == BDMV_STREAM_VIDEO && s->coding_type == 0x1b) ||
              (s->category == BDMV_STREAM_AUDIO && s->coding_type == 0x81) ||
              (s->category == BDMV_STREAM_PG && s->coding_type == 0x90))) {
            mux_error(err, errcap, "unsupported mux stream codec or category");
            return -1;
        }
        if (s->category == BDMV_STREAM_VIDEO) video++;
        if (s->pid == clips[1]->mvc_streams[0].pid) {
            mux_error(err, errcap, "mux video views share a PID");
            return -1;
        }
        for (size_t j = 0; j < i; j++) {
            if (s->pid == clips[0]->streams[j].pid) {
                mux_error(err, errcap, "mux tracks share a PID");
                return -1;
            }
        }
    }
    if (video != 1) {
        mux_error(err, errcap, "mux requires one AVC base video stream");
        return -1;
    }
    for (int view = 0; view < 2; view++) {
        UdfNode *left = view ? pair->dependent_m2ts : pair->base_m2ts;
        UdfNode *right = view ? mux_pair->dependent_m2ts : mux_pair->base_m2ts;
        size_t nl, nr;
        const PfExtent *el = udf_node_extents(left, &nl);
        const PfExtent *er = udf_node_extents(right, &nr);
        BdmvStream *streams = view ? clips[1]->mvc_streams : clips[0]->streams;
        size_t count = view ? clips[1]->nmvc_streams : clips[0]->nstreams;
        for (size_t i = 0; i < count; i++) {
            if (pf_ts_compare_pes_times(image, el, nl, udf_node_size(left),
                                        mux_image, er, nr, udf_node_size(right),
                                        streams[i].pid, err, errcap))
                return -1;
            if (!view && streams[i].category != BDMV_STREAM_VIDEO &&
                pf_ts_compare_pes_payload(image, el, nl, udf_node_size(left),
                                          mux_image, er, nr, udf_node_size(right),
                                          streams[i].pid, err, errcap))
                return -1;
            if ((view || streams[i].category == BDMV_STREAM_VIDEO) &&
                mux_video_equal(image, el, nl, udf_node_size(left), mux_image,
                                er, nr, udf_node_size(right), streams[i].pid,
                                err, errcap))
                return -1;
        }
    }
    return 0;
}

int iso_stage_mux(PfImage *image, Udf *target, const IsoMuxFiles *dest,
                  Udf *source, const IsoMuxFiles *src,
                  char *err, size_t errcap)
{
    PfExtent *base = NULL, *dependent = NULL, *destination = NULL;
    size_t nbase = 0, ndependent = 0, ndestination = 0, destination_cap = 0;
    uint8_t *buf = NULL, *old = NULL;
    int rc = -1;
    uint64_t clpi_padded[4], total, offset;
    const UdfNode *target_views[2], *source_views[2];

    if (!image || !target || !dest || !source || target == source ||
        !src || !dest->ssif ||
        !dest->base || !dest->dependent || !src->ssif || !src->base ||
        !src->dependent || !pf_image_writable(image)) {
        mux_error(err, errcap, "invalid mux transplant arguments");
        return -1;
    }
    for (int i = 0; i < 4; i++) {
        if (!dest->clpi[i] || !src->clpi[i]) {
            mux_error(err, errcap, "mux transplant requires primary and backup CLPI files");
            return -1;
        }
    }
    UdfNode *target_nodes[] = { dest->ssif, dest->base, dest->dependent,
                                dest->clpi[0], dest->clpi[1],
                                dest->clpi[2], dest->clpi[3] };
    if (udf_check_unshared(target, target_nodes,
                           sizeof(target_nodes) / sizeof(target_nodes[0]),
                           err, errcap))
        return -1;
    size_t nold;
    const PfExtent *old_ssif = udf_node_extents(dest->ssif, &nold);
    UdfNode *allowed[] = {dest->ssif, dest->base, dest->dependent};
    if (udf_check_data_unshared(target, old_ssif, nold, allowed, 3,
                                err, errcap))
        return -1;
    target_views[0] = dest->base;
    target_views[1] = dest->dependent;
    source_views[0] = src->base;
    source_views[1] = src->dependent;
    for (int side = 0; side < 2; side++) {
        const IsoMuxFiles *files = side ? src : dest;
        const UdfNode **views = side ? source_views : target_views;
        size_t ns, nb, nd;
        const PfExtent *ssif = udf_node_extents(files->ssif, &ns);
        const PfExtent *b = udf_node_extents(views[0], &nb);
        const PfExtent *d = udf_node_extents(views[1], &nd);
        if (pf_ssif_validate_views(ssif, ns, b, nb, d, nd, err, errcap))
            return -1;
        uint64_t ssif_size = udf_node_size(files->ssif);
        uint64_t base_size = udf_node_size(views[0]);
        uint64_t dep_size = udf_node_size(views[1]);
        if (!ns || !nb || !nd || ssif_size == 0 ||
            ssif_size % PF_SECTOR_SIZE ||
            ssif[ns - 1].logical + ssif[ns - 1].len != ssif_size ||
            b[nb - 1].logical + b[nb - 1].len != base_size ||
            d[nd - 1].logical + d[nd - 1].len != dep_size) {
            mux_error(err, errcap, "SSIF or view file length is not block aligned");
            return -1;
        }
    }
    uint64_t ssif_size = udf_node_size(src->ssif);
    uint64_t old_size = udf_node_size(dest->ssif);
    uint64_t keep = old_size < ssif_size ? old_size : ssif_size;
    uint64_t extra = ssif_size - keep;
    total = extra;
    for (int i = 0; i < 4; i++) {
        uint64_t size = udf_node_size(src->clpi[i]);
        if (!size || size > UINT64_MAX - (PF_SECTOR_SIZE - 1)) {
            mux_error(err, errcap, "invalid muxed CLPI length");
            return -1;
        }
        clpi_padded[i] = (size + PF_SECTOR_SIZE - 1) &
                         ~(uint64_t)(PF_SECTOR_SIZE - 1);
        if (clpi_padded[i] > UINT64_MAX - total) {
            mux_error(err, errcap, "mux transplant size overflow");
            return -1;
        }
        total += clpi_padded[i];
    }
    size_t nssif, nb, nd;
    const PfExtent *ssif = udf_node_extents(src->ssif, &nssif);
    const PfExtent *src_base = udf_node_extents(src->base, &nb);
    const PfExtent *src_dep = udf_node_extents(src->dependent, &nd);
    if (extent_range(old_ssif, nold, 0, keep, 0, &destination,
                     &ndestination, &destination_cap)) {
        mux_error(err, errcap, "cannot reuse target SSIF extents");
        goto done;
    }
    if (udf_append_data(target, total / PF_SECTOR_SIZE, &offset, err, errcap))
        goto done;
    if (extra) {
        if (ndestination == destination_cap) {
            destination_cap = destination_cap ? destination_cap * 2 : 16;
            destination = (PfExtent *)xrealloc(destination,
                                               destination_cap * sizeof(*destination));
        }
        destination[ndestination++] = (PfExtent){keep, offset, extra};
    }
    if (ndestination > INT_MAX) {
        mux_error(err, errcap, "too many destination SSIF extents");
        goto done;
    }
    if (pf_ssif_remap_view(ssif, nssif, destination, ndestination, src_base, nb,
                           &base, &nbase, err, errcap) ||
        pf_ssif_remap_view(ssif, nssif, destination, ndestination, src_dep, nd,
                           &dependent, &ndependent, err, errcap))
        goto done;
    if (nbase > INT_MAX || ndependent > INT_MAX) {
        mux_error(err, errcap, "too many remapped stream extents");
        goto done;
    }
    buf = (uint8_t *)malloc(PF_IO_CHUNK);
    old = (uint8_t *)malloc(PF_IO_CHUNK);
    if (!buf || !old) {
        mux_error(err, errcap, "cannot allocate mux transplant buffer");
        goto done;
    }
    PfFile dst;
    pf_file_set(&dst, image, destination, (int)ndestination, ssif_size);
    for (uint64_t pos = 0; pos < ssif_size;) {
        size_t amount = ssif_size - pos < PF_IO_CHUNK
                            ? (size_t)(ssif_size - pos) : PF_IO_CHUNK;
        if (udf_node_read(source, src->ssif, pos, buf, amount) ||
            write_changed(&dst, pos, buf, amount, old, PF_IO_CHUNK)) {
            mux_error(err, errcap, "cannot stage muxed SSIF data");
            goto done;
        }
        pos += amount;
    }
    if (udf_rewrite_file(target, dest->ssif, destination, ndestination,
                         ssif_size, err, errcap) ||
        udf_rewrite_file(target, dest->base, base, nbase,
                         udf_node_size(src->base), err, errcap) ||
        udf_rewrite_file(target, dest->dependent, dependent, ndependent,
                         udf_node_size(src->dependent), err, errcap))
        goto done;
    offset += extra;
    for (int i = 0; i < 4; i++) {
        uint64_t size = udf_node_size(src->clpi[i]);
        PfExtent extent = {0, offset, clpi_padded[i]};
        for (uint64_t pos = 0; pos < clpi_padded[i];) {
            size_t amount = clpi_padded[i] - pos < PF_IO_CHUNK
                                ? (size_t)(clpi_padded[i] - pos) : PF_IO_CHUNK;
            size_t read = pos < size
                              ? (size - pos < amount ? (size_t)(size - pos)
                                                     : amount)
                              : 0;
            memset(buf, 0, amount);
            if ((read && udf_node_read(source, src->clpi[i], pos, buf, read)) ||
                pf_image_write(image, offset + pos, buf, amount)) {
                mux_error(err, errcap, "cannot stage muxed CLPI data");
                goto done;
            }
            pos += amount;
        }
        if (udf_rewrite_file(target, dest->clpi[i], &extent, 1, size,
                             err, errcap))
            goto done;
        offset += clpi_padded[i];
    }
    rc = 0;
done:
    free(buf);
    free(old);
    free(destination);
    free(base);
    free(dependent);
    return rc;
}

typedef struct {
    BdmvPlaylist **v;
    size_t         n;
    size_t         cap;
    int            all;
} PlaylistSel;

static void selection_add(PlaylistSel *sel, BdmvPlaylist *p)
{
    for (size_t i = 0; i < sel->n; i++)
        if (sel->v[i] == p)
            return;
    if (sel->n == sel->cap) {
        sel->cap = sel->cap ? sel->cap * 2 : 8;
        sel->v = (BdmvPlaylist **)xrealloc(sel->v,
                                           sel->cap * sizeof(*sel->v));
    }
    sel->v[sel->n++] = p;
}

static BdmvPlaylist *playlist_by_token(Iso *iso, const char *token,
                                       size_t len)
{
    char name[64];
    char *end = NULL;
    long v;

    if (len >= sizeof(name))
        return NULL;
    memcpy(name, token, len);
    name[len] = 0;

    BdmvPlaylist *p = bdmv_find_playlist(iso->bdmv, name);
    if (p)
        return p;

    v = strtol(name, &end, 10);
    if (end && *end == '\0' && v >= 0 && v <= 99999) {
        char id[BDMV_ID_LEN + 1];
        snprintf(id, sizeof(id), "%05ld", v);
        p = bdmv_find_playlist(iso->bdmv, id);
    }
    return p;
}

static void resolve_selection(Iso *iso, const IsoRequest *req,
                              PlaylistSel *sel)
{
    memset(sel, 0, sizeof(*sel));

    if (!req->playlist) {
        BdmvPlaylist *p = bdmv_probable_playlist(iso->bdmv);
        if (!p)
            pf_fatal("the image has no playable playlist");
        selection_add(sel, p);
        return;
    }

    if (strcmp(req->playlist, "all") == 0) {
        sel->all = 1;
        return;
    }

    const char *s = req->playlist;
    while (*s) {
        const char *comma = strchr(s, ',');
        const char *end = comma ? comma : s + strlen(s);
        while (s < end && (*s == ' ' || *s == '\t'))
            s++;
        const char *stop = end;
        while (stop > s && (stop[-1] == ' ' || stop[-1] == '\t'))
            stop--;
        if (stop > s) {
            BdmvPlaylist *p = playlist_by_token(iso, s, (size_t)(stop - s));
            if (!p)
                pf_fatal("playlist '%.*s' not found in the image",
                         (int)(stop - s), s);
            selection_add(sel, p);
        }
        if (!comma)
            break;
        s = comma + 1;
    }
    if (sel->n == 0)
        pf_fatal("empty -playlist selection");
}

static void selection_free(PlaylistSel *sel)
{
    free(sel->v);
    memset(sel, 0, sizeof(*sel));
}

static BdmvPlaylist *selection_single(Iso *iso, const IsoRequest *req,
                                      const PlaylistSel *sel,
                                      const char *operation)
{
    (void)iso;
    (void)req;
    if (sel->all || sel->n != 1)
        pf_fatal("%s needs exactly one playlist; -playlist selected %s%s",
                 operation, sel->all ? "all playlists" : "several playlists",
                 " (use a single id for this command)");
    return sel->v[0];
}

static int playlist_selected(const BdmvPlaylist *p, const PlaylistSel *sel)
{
    if (sel->all)
        return 1;
    for (size_t i = 0; i < sel->n; i++)
        if (sel->v[i] == p)
            return 1;
    return 0;
}

/* ── dependent-view scanning ───────────────────────────────────────── */

static uint16_t pick_video_pid(const BdmvStream *streams, size_t count)
{
    uint16_t other = 0;
    uint16_t any = 0;

    for (size_t i = 0; i < count; i++) {
        if (streams[i].category != BDMV_STREAM_VIDEO)
            continue;
        if (streams[i].pid == 0x1012)
            return 0x1012;
        if (!any)
            any = streams[i].pid;
        if (streams[i].pid != 0x1011 && !other)
            other = streams[i].pid;
    }
    if (other)
        return other;
    return any;
}

static uint16_t dependent_pid(Bdmv *b, const BdmvClipPair *pair)
{
    BdmvClip *clip = pair->dependent[0] ? bdmv_find_clip(b, pair->dependent)
                                       : NULL;
    if (clip) {
        uint16_t pid = pick_video_pid(clip->mvc_streams, clip->nmvc_streams);
        if (!pid)
            pid = pick_video_pid(clip->streams, clip->nstreams);
        if (pid)
            return pid;
    }
    return 0x1012;
}

typedef struct {
    uint8_t *bytes;
    size_t size;
    uint64_t pts;
    int has_pts;
} OfmdDuplicate;

static void ofmd_duplicate_clear(OfmdDuplicate *state)
{
    free(state->bytes);
    memset(state, 0, sizeof(*state));
}

/* Some muxers keep a second copy of each message whose timestamp field is a
 * placeholder without the two marker bits. */
static int ofmd_has_timestamp(const uint8_t *ofmd)
{
    return (ofmd[6] & 0x80) && (ofmd[8] & 0x80);
}

/* Same message, apart from a placeholder timestamp in one of the copies. */
static int ofmd_same_message(const uint8_t *a, const uint8_t *b, size_t size)
{
    if (memcmp(a, b, 5) || memcmp(a + 10, b + 10, size - 10))
        return 0;
    return !memcmp(a + 5, b + 5, 5) ||
           ofmd_has_timestamp(a) != ofmd_has_timestamp(b);
}

static int ofmd_duplicate_note(OfmdDuplicate *state, const M2tsNal *nal)
{
    if (nal->nal_type == NAL_TYPE24 || nal->nal_type == 9 ||
        pf_is_video_slice(nal->nal_type)) {
        ofmd_duplicate_clear(state);
        return 0;
    }
    if (nal->nal_type != NAL_SEI || nal->len <= 1)
        return 0;
    size_t len;
    uint8_t *rbsp = ebsp_to_rbsp(nal->data + 1, nal->len - 1, &len);
    long idx = find_ofmd(rbsp, len);
    OfmdFields f;
    if (idx < 0) {
        free(rbsp);
        return 0;
    }
    if (ofmd_fields(rbsp + idx, len - (size_t)idx, &f) ||
        f.frame_rate < 1 || f.frame_rate > 7 || f.frames <= 0 ||
        f.planes <= 0) {
        free(rbsp);
        ofmd_duplicate_clear(state);
        return 0;
    }
    size_t size = OFMD_HDR + (size_t)f.planes * (size_t)f.frames;
    if (size > len - (size_t)idx) {
        free(rbsp);
        ofmd_duplicate_clear(state);
        return 0;
    }
    int duplicate = state->bytes && state->size == size &&
                    state->has_pts && nal->has_pts && state->pts == nal->pts &&
                    ofmd_same_message(state->bytes, rbsp + idx, size);
    if (!duplicate) {
        ofmd_duplicate_clear(state);
        state->bytes = (uint8_t *)xmalloc(size);
        memcpy(state->bytes, rbsp + idx, size);
        state->size = size;
        state->pts = nal->pts;
        state->has_pts = nal->has_pts;
    }
    free(rbsp);
    return duplicate;
}

/* ── plane-message index ───────────────────────────────────────────── */

#define PROBE_ENTRIES 64
#define ENTRY_WINDOW  32640u    /* bytes read at an entry point */
#define ENTRY_LIMIT   (8u << 20)

static uint32_t clpi_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | p[3];
}

/* Read the packet numbers of the video entry points of a dependent clip from
 * its CPI_SS table.  Every GOP starts at one.  Returns NULL when the table is
 * missing or unusual; the caller then reads the whole stream. */
static uint32_t *entry_points(const Iso *iso, const BdmvClipPair *pair,
                              uint16_t pid, size_t *count)
{
    *count = 0;
    BdmvClip *clip = bdmv_find_clip(iso->bdmv, pair->dependent);
    if (!clip || !clip->clpi)
        return NULL;
    uint64_t size64 = udf_node_size(clip->clpi);
    if (size64 < 60 || size64 > (64u << 20))
        return NULL;
    size_t n = (size_t)size64;
    uint8_t *d = (uint8_t *)xmalloc(n);
    uint32_t *spn = NULL;
    size_t nspn = 0;
    if (udf_node_read(iso->udf, clip->clpi, 0, d, n) != 0)
        goto done;

    uint64_t ext = clpi_be32(d + 24);
    if (!ext || ext + 12 > n)
        goto done;
    for (unsigned i = 0; i < d[ext + 11]; i++) {
        uint64_t e = ext + 12 + 12u * i;
        if (e + 12 > n)
            goto done;
        if (clpi_be32(d + e) != 0x00020006)
            continue;
        uint64_t map = ext + clpi_be32(d + e + 4) + 6;
        if (map + 2 > n)
            goto done;
        for (unsigned k = 0; k < d[map + 1]; k++) {
            uint64_t s = map + 2 + 12u * k;
            if (s + 12 > n)
                goto done;
            if (((unsigned)d[s] << 8 | d[s + 1]) != pid)
                continue;
            uint32_t ncoarse = (clpi_be32(d + s + 2) >> 2) & 0xffff;
            uint32_t nfine = clpi_be32(d + s + 4) & 0x3ffff;
            uint64_t one = map + clpi_be32(d + s + 8);
            if (!ncoarse || !nfine || spn || one + 4 + 8ull * ncoarse > n)
                goto bad;
            uint64_t fine = one + clpi_be32(d + one);
            if (fine + 4ull * nfine > n)
                goto bad;
            spn = (uint32_t *)xmalloc(nfine * sizeof(*spn));
            uint32_t c = 0;
            for (uint32_t f = 0; f < nfine; f++) {
                while (c + 1 < ncoarse &&
                       clpi_be32(d + one + 4 + 8ull * (c + 1)) >> 14 <= f)
                    c++;
                spn[f] = (clpi_be32(d + one + 8 + 8ull * c) & ~0x1ffffu) |
                         (clpi_be32(d + fine + 4ull * f) & 0x1ffffu);
                if (f && spn[f] <= spn[f - 1])
                    goto bad;
            }
            nspn = nfine;
        }
    }
    goto done;
bad:
    free(spn);
    spn = NULL;
    nspn = 0;
done:
    free(d);
    *count = nspn;
    return spn;
}

/* A valid OFMD message has a supported frame rate and positive counts. */
static int valid_ofmd(const uint8_t *rbsp, size_t rlen, long *idx,
                      OfmdFields *f)
{
    *idx = find_ofmd(rbsp, rlen);
    if (*idx < 0)
        return 0;
    if (ofmd_fields(rbsp + *idx, rlen - (size_t)*idx, f) != 0)
        return 0;
    return f->frame_rate >= 1 && f->frame_rate <= 7 &&
           f->frames > 0 && f->planes > 0;
}

static void clip_msgs_add(ClipMsgs *c, const M2tsNal *nal,
                          OfmdDuplicate *duplicate)
{
    int dup = ofmd_duplicate_note(duplicate, nal);
    if (nal->nal_type != NAL_SEI || nal->len <= 1)
        return;
    size_t rlen = 0;
    uint8_t *rbsp = ebsp_to_rbsp(nal->data + 1, nal->len - 1, &rlen);
    long idx;
    OfmdMsg msg;
    memset(&msg, 0, sizeof(msg));
    int valid = valid_ofmd(rbsp, rlen, &idx, &msg.f);
    if (idx < 0) {
        free(rbsp);
        return;
    }
    msg.rbsp = rbsp;
    msg.rlen = rlen;
    msg.idx = (size_t)idx;
    msg.duplicate = dup;
    msg.priority = nal->priority;
    msg.valid = valid && (size_t)msg.f.planes * (size_t)msg.f.frames <=
                    rlen - msg.idx - OFMD_HDR;
    msg.len = nal->len;
    msg.nal = (uint8_t *)xmalloc(nal->len);
    memcpy(msg.nal, nal->data, nal->len);
    msg.nspans = nal->nspans;
    msg.spans = (M2tsSpan *)xmalloc(nal->nspans * sizeof(*msg.spans));
    memcpy(msg.spans, nal->spans, nal->nspans * sizeof(*msg.spans));
    if (c->n == c->cap) {
        c->cap = c->cap ? c->cap * 2 : 256;
        c->v = (OfmdMsg *)xrealloc(c->v, c->cap * sizeof(*c->v));
    }
    c->v[c->n++] = msg;
}

/* Collect the messages from the current position: up to the first video slice
 * when one_unit is set, otherwise to the end.  *time receives the decode time
 * of the first PES.  Returns 1, 0 when no slice or time was found, or -1. */
static int read_msgs(M2ts *m, uint64_t start, int one_unit, ClipMsgs *c,
                     uint64_t *time, PfProgress *progress, long long completed)
{
    OfmdDuplicate duplicate = {0};
    M2tsNal nal;
    int r, have_time = 0, done = 0;

    m2ts_set_window(m, one_unit ? ENTRY_WINDOW : 0);
    if (m2ts_seek(m, start) != 0)
        return -1;
    while ((r = m2ts_next_nal(m, &nal)) == 1) {
        if (!have_time && (nal.has_dts || nal.has_pts)) {
            *time = nal.has_dts ? nal.dts : nal.pts;
            have_time = 1;
        }
        if (one_unit && (pf_is_video_slice(nal.nal_type) ||
                         nal.stream_offset > start + ENTRY_LIMIT)) {
            done = pf_is_video_slice(nal.nal_type);
            break;
        }
        clip_msgs_add(c, &nal, &duplicate);
        if (progress && nal.stream_offset != UINT64_MAX) {
            long long at = completed +
                           (long long)(nal.stream_offset + nal.len);
            pf_progress_tick(progress,
                             at < progress->total ? at : progress->total - 1);
        }
    }
    ofmd_duplicate_clear(&duplicate);
    if (r < 0)
        return -1;
    return have_time && (done || !one_unit);
}

static uint64_t rate_ticks(int code)
{
    /* Twice the frame duration in 90 kHz ticks, so 23.976 stays exact enough. */
    static const uint64_t ticks[8] = {0, 7508, 7500, 7200, 6006, 6000, 3600, 3003};
    return code >= 1 && code <= 7 ? ticks[code] : 0;
}

/* Frames and rate of the messages added since 'from'. */
static long long new_frames(const ClipMsgs *c, size_t from, int *rate)
{
    long long frames = 0;
    for (size_t i = from; i < c->n; i++) {
        if (!c->v[i].valid)
            return -1;
        if (!c->v[i].duplicate)
            frames += c->v[i].f.frames;
        *rate = c->v[i].f.frame_rate;
    }
    return frames;
}

/* Collect every message whose NAL starts in start..end. */
static int read_region(M2ts *m, uint64_t start, uint64_t end, ClipMsgs *c)
{
    OfmdDuplicate duplicate = {0};
    M2tsNal nal;
    int r;

    m2ts_set_window(m, ENTRY_WINDOW * 8);
    if (m2ts_seek(m, start) != 0)
        return -1;
    while ((r = m2ts_next_nal(m, &nal)) == 1 && nal.stream_offset < end)
        clip_msgs_add(c, &nal, &duplicate);
    ofmd_duplicate_clear(&duplicate);
    return r < 0 ? -1 : 1;
}

/* Read only the start of every GOP.  The messages of a GOP must cover the time
 * until the next entry point exactly, so a message elsewhere cannot be missed.
 * Real discs leave some GOPs out of the index: the stretch between two entry
 * points that does not add up is read completely instead.
 * Returns 1 when complete, 0 when the whole stream must be read, -1 on error. */
static int index_entries(M2ts *m, const uint32_t *spn, size_t n, ClipMsgs *c,
                         PfProgress *progress, long long completed)
{
    uint64_t time = 0, previous = 0;
    int rate = 0;
    long long frames = 0;

    int rc = read_msgs(m, (uint64_t)spn[0] * M2TS_PACKET_SIZE, 1, c, &time,
                       NULL, 0);
    if (rc < 0)
        return -1;
    if (c->n == 0) {
        /* No planes at the start: sample the clip before concluding that. */
        size_t probes = n < PROBE_ENTRIES ? n : PROBE_ENTRIES;
        for (size_t i = 1; i < probes; i++) {
            size_t at = probes == n ? i : (size_t)((uint64_t)i * (n - 1) /
                                                  (probes - 1));
            rc = read_msgs(m, (uint64_t)spn[at] * M2TS_PACKET_SIZE, 1, c,
                           &time, NULL, 0);
            if (rc <= 0 || c->n)
                return rc < 0 ? -1 : 0;
        }
        return 1;
    }
    clip_msgs_clear(c);

    size_t gaps = 0, before = 0;
    for (size_t i = 0; i < n; i++) {
        size_t from = c->n;
        int last = i + 1 == n;
        rc = read_msgs(m, (uint64_t)spn[i] * M2TS_PACKET_SIZE, !last, c,
                       &time, progress, completed);
        if (rc <= 0)
            return rc;
        if (i) {
            uint64_t passed = ((time - previous) &
                               ((UINT64_C(1) << 33) - 1)) * 2;
            uint64_t expected = (uint64_t)frames * rate_ticks(rate);
            uint64_t off = passed > expected ? passed - expected
                                             : expected - passed;
            if (off * 2 >= rate_ticks(rate)) {
                if (++gaps > n / 8 + 1)
                    return 0;           /* cheaper to read everything */
                clip_msgs_cut(c, before);
                if (read_region(m, (uint64_t)spn[i - 1] * M2TS_PACKET_SIZE,
                                (uint64_t)spn[i] * M2TS_PACKET_SIZE, c) < 0)
                    return -1;
                from = c->n;
                rc = read_msgs(m, (uint64_t)spn[i] * M2TS_PACKET_SIZE, !last,
                               c, &time, progress, completed);
                if (rc <= 0)
                    return rc;
            }
        }
        frames = new_frames(c, from, &rate);
        if (frames < 0)
            return 0;
        previous = time;
        before = from;
    }
    return 1;
}

static M2ts *open_dependent(const Iso *iso, const BdmvClipPair *pair,
                            uint16_t pid)
{
    size_t nextents = 0;
    const PfExtent *ext = udf_node_extents(pair->dependent_m2ts, &nextents);
    M2ts *m = m2ts_open(iso->img, ext, nextents,
                        udf_node_size(pair->dependent_m2ts));
    if (m2ts_set_pid(m, pid) != 0) {
        m2ts_close(m);
        pf_fatal("cannot start scanning dependent clip %s", pair->dependent);
    }
    return m;
}

static const ClipMsgs *cached_msgs(const Iso *iso, const BdmvClipPair *pair)
{
    for (const ClipMsgs *c = iso->msgs; c; c = c->next)
        if (strcmp(c->id, pair->dependent) == 0)
            return c;
    return NULL;
}

/* All plane messages of a dependent clip, read once and then kept.  With
 * progress NULL a separate indicator is shown. */
static const ClipMsgs *clip_msgs(const Iso *iso, const BdmvClipPair *pair,
                                 PfProgress *progress, long long completed)
{
    const ClipMsgs *known = cached_msgs(iso, pair);
    if (known)
        return known;

    PfProgress own;
    int owned = !progress;
    if (owned) {
        pf_progress_start(&own, "Reading planes",
                          (long long)udf_node_size(pair->dependent_m2ts));
        progress = &own;
        completed = 0;
    }

    ClipMsgs *c = (ClipMsgs *)xmalloc(sizeof(*c));
    memset(c, 0, sizeof(*c));
    snprintf(c->id, sizeof(c->id), "%s", pair->dependent);

    uint16_t pid = dependent_pid(iso->bdmv, pair);
    M2ts *m = open_dependent(iso, pair, pid);
    size_t n = 0;
    uint32_t *spn = full_scan ? NULL : entry_points(iso, pair, pid, &n);
    int rc = n ? index_entries(m, spn, n, c, progress, completed) : 0;
    free(spn);
    c->indexed = rc > 0;
    if (rc == 0) {
        uint64_t time;
        if (n && scan_debug)
            pf_warn("clip %s: entry points do not cover every plane message; "
                    "reading the whole stream", pair->dependent);
        clip_msgs_clear(c);
        rc = read_msgs(m, 0, 0, c, &time, progress, completed);
    }
    if (rc < 0) {
        const char *why = m2ts_error(m);
        if (progress->active) {
            fputc('\n', stderr);
            progress->active = 0;
        }
        pf_fatal("cannot scan dependent clip %s: %s", pair->dependent,
                 why ? why : "stream read failed");
    }
    m2ts_close(m);
    if (owned)
        pf_progress_end(progress);

    Iso *owner = (Iso *)iso;
    c->next = owner->msgs;
    owner->msgs = c;
    return c;
}

/* Plane count of the first message of a clip, or -1 when it has none. */
static int first_ofmd_planes(const Iso *iso, const BdmvClipPair *pair)
{
    if (!pair->dependent_m2ts)
        return -1;
    const ClipMsgs *c = cached_msgs(iso, pair);
    if (!c) {
        /* The first access unit answers most cases with one small read. */
        ClipMsgs head;
        uint64_t time;
        memset(&head, 0, sizeof(head));
        M2ts *m = open_dependent(iso, pair, dependent_pid(iso->bdmv, pair));
        int rc = read_msgs(m, 0, 1, &head, &time, NULL, 0);
        int planes = rc > 0 && head.n ? head.v[0].f.planes : -1;
        clip_msgs_clear(&head);
        m2ts_close(m);
        if (planes >= 0)
            return planes;
        c = clip_msgs(iso, pair, NULL, 0);
    }
    return c->n ? c->v[0].f.planes : -1;
}

static void scan_dependent(const Iso *iso, const BdmvClipPair *pair,
                           ScanResult *out, PfProgress *progress,
                           long long completed)
{
    memset(out, 0, sizeof(*out));
    out->first_sei_hdr = -1;
    out->frame_rate = -1;

    const ClipMsgs *c = clip_msgs(iso, pair, progress, completed);
    for (size_t i = 0; i < c->n; i++) {
        if (c->v[i].duplicate)
            out->ofmd_messages++;
        else
            pf_scan_note_nal(out, c->v[i].nal, c->v[i].len);
    }
}

static void merge_scan(ScanResult *dst, const ScanResult *src)
{
    dst->has_ofmd |= src->has_ofmd;
    dst->ofmd_messages += src->ofmd_messages;
    dst->total_frames += src->total_frames;
    if (dst->frame_rate < 0 && src->frame_rate >= 0)
        dst->frame_rate = src->frame_rate;

    if (src->planes > dst->planes) {
        int old = dst->planes;
        dst->ps = (PlaneStat *)xrealloc(dst->ps,
                                        sizeof(PlaneStat) * (size_t)src->planes);
        for (int p = old; p < src->planes; p++)
            memset(&dst->ps[p], 0, sizeof(PlaneStat));
        dst->planes = src->planes;
    }

    for (int p = 0; p < src->planes; p++) {
        PlaneStat *d = &dst->ps[p];
        const PlaneStat *s = &src->ps[p];

        if (s->have_minmax) {
            if (!d->have_minmax) {
                d->min = s->min;
                d->max = s->max;
                d->have_minmax = 1;
            } else {
                if (s->min < d->min) d->min = s->min;
                if (s->max > d->max) d->max = s->max;
            }
        }
        d->frames += s->frames;
        d->changes += s->changes;
        if (s->have_last) {
            d->last = s->last;
            d->have_last = 1;
        }
    }
}

static ClipScan *scan_cache_find(ScanCache *cache, const BdmvClipPair *pair)
{
    const char *key = pair->dependent[0] ? pair->dependent : pair->base;

    for (size_t i = 0; i < cache->n; i++)
        if (strcmp(cache->v[i].id, key) == 0)
            return &cache->v[i];
    return NULL;
}

static void scan_selected(const Iso *iso, const PlaylistSel *sel,
                          ScanCache *cache)
{
    long long total = 0;
    size_t count = bdmv_playlist_count(iso->bdmv);
    for (size_t i = 0; i < count; i++) {
        BdmvPlaylist *p = bdmv_playlist_at(iso->bdmv, i);
        if (!playlist_selected(p, sel))
            continue;
        for (size_t c = 0; c < p->nclips; c++) {
            const BdmvClipPair *pair = &p->clips[c];
            if (!pair->dependent_m2ts || scan_cache_find(cache, pair))
                continue;
            uint64_t size = udf_node_size(pair->dependent_m2ts);
            if (size > (uint64_t)(LLONG_MAX - total))
                pf_fatal("selected video streams are too large to analyze");
            total += (long long)size;
            if (cache->n == cache->cap) {
                cache->cap = cache->cap ? cache->cap * 2 : 8;
                cache->v = (ClipScan *)xrealloc(cache->v,
                                                cache->cap * sizeof(*cache->v));
            }
            ClipScan *e = &cache->v[cache->n++];
            memset(e, 0, sizeof(*e));
            snprintf(e->id, sizeof(e->id), "%s",
                     pair->dependent[0] ? pair->dependent : pair->base);
            e->pair = pair;
        }
    }

    PfProgress progress;
    pf_progress_start(&progress, "Analyzing", total);
    long long completed = 0;
    for (size_t i = 0; i < cache->n; i++) {
        ClipScan *e = &cache->v[i];
        scan_dependent(iso, e->pair, &e->sr, &progress, completed);
        completed += (long long)udf_node_size(e->pair->dependent_m2ts);
        if (completed < total)
            pf_progress_tick(&progress, completed);
    }
    pf_progress_end(&progress);
}

static void scan_cache_free(ScanCache *cache)
{
    for (size_t i = 0; i < cache->n; i++)
        scan_result_free(&cache->v[i].sr);
    free(cache->v);
    memset(cache, 0, sizeof(*cache));
}

static void summarize_playlist(ScanCache *cache, const BdmvPlaylist *p,
                               ScanResult *out)
{
    memset(out, 0, sizeof(*out));
    out->first_sei_hdr = -1;
    out->frame_rate = -1;

    for (size_t i = 0; i < p->nclips; i++) {
        if (p->clips[i].dependent_m2ts) {
            ClipScan *clip = scan_cache_find(cache, &p->clips[i]);
            if (!clip)
                pf_fatal("cannot find analyzed clip %s", p->clips[i].dependent);
            merge_scan(out, &clip->sr);
        }
    }
}

/* ── plane export ──────────────────────────────────────────────────── */

/* Accumulate the depth bytes of every OFMD message in one dependent clip.
 * Messages with an invalid frame rate or frame count are skipped, as in a
 * raw-stream export. */
static void collect_clip_planes(const Iso *iso, const BdmvClipPair *pair,
                                PlaneData *pd)
{
    const ClipMsgs *c = clip_msgs(iso, pair, NULL, 0);
    for (size_t i = 0; i < c->n; i++) {
        if (c->v[i].duplicate)
            pd->msgs++;
        else
            pf_planes_append(pd, c->v[i].rbsp + c->v[i].idx,
                             c->v[i].rlen - c->v[i].idx);
    }
}

static void collect_playlist_planes(const Iso *iso, const BdmvPlaylist *p,
                                    PlaneData *pd)
{
    pf_planes_init(pd);

    for (size_t i = 0; i < p->nclips; i++) {
        if (!p->clips[i].dependent_m2ts)
            continue;
        size_t before = pd->frames;
        collect_clip_planes(iso, &p->clips[i], pd);
        if (pd->frames == before && p->nclips > 1)
            pf_warn("clip %s has no 3D planes; its frames are not part of the "
                    "export", p->clips[i].dependent);
    }
}

/* Turn accumulated depth bytes into a plane set, applying the same rules as
 * a raw-stream export: drop empty planes, honour -plane/-fps/-dropframe and
 * verify each depth byte. */
static void build_plane_set(PlaneData *pd, PlaneSet *out,
                            const IsoRequest *req, const char *what)
{
    if (pd->np == 0 || pd->frame_rate < 0)
        pf_fatal("no 3D planes found in %s", what);

    if (req->have_plane && (req->plane < 0 || req->plane >= pd->np))
        pf_fatal("plane %d is not present (input has %d plane(s))",
                 req->plane, pd->np);

    int eff_fr = req->have_fps ? req->fps : pd->frame_rate;
    if (req->drop_frame && eff_fr != 4)
        pf_fatal("drop_frame requires a frame rate of 4 (29.97)");

    memset(out, 0, sizeof(*out));
    out->frame_rate = eff_fr;
    out->drop_frame = req->drop_frame ? 1 : 0;
    out->planes = (OfsPlane *)calloc((size_t)pd->np, sizeof(OfsPlane));
    if (!out->planes)
        pf_fatal("out of memory");

    int n = 0;
    for (int p = 0; p < pd->np; p++) {
        if (req->have_plane && p != req->plane)
            continue;
        int all_undefined = 1;
        for (size_t i = 0; i < pd->frames; i++)
            if (pd->bufs[p][i] != 0x80) {
                all_undefined = 0;
                break;
            }
        if (all_undefined)
            continue;

        OfsPlane *o = &out->planes[n];
        memset(o, 0, sizeof(*o));
        o->plane_id = p;
        pf_make_guid(o->guid, p);
        o->frame_rate = eff_fr;
        o->drop_frame = req->drop_frame ? 1 : 0;
        o->num_frames = (uint32_t)pd->frames;
        o->offsets = pd->bufs[p];
        pd->bufs[p] = NULL;
        /* Export is a lossless read of the disc: undefined frames (0x80) in a
         * populated plane stay undefined and are written as depth 0. */
        if (out->num_frames == 0)
            out->num_frames = o->num_frames;
        n++;
    }
    out->n = n;
}

static int iso_export_ofs(const Iso *iso, const IsoRequest *req,
                          const BdmvPlaylist *p)
{
    PlaneData pd;
    PlaneSet set;
    char what[64];

    snprintf(what, sizeof(what), "playlist %s", p->id);
    collect_playlist_planes(iso, p, &pd);
    build_plane_set(&pd, &set, req, what);
    long long msgs = pd.msgs;
    pf_planes_free(&pd);

    pf_ensure_dir(req->export_ofs);

    int written = 0;
    for (int i = 0; i < set.n; i++) {
        OfsPlane *o = &set.planes[i];
        char name[32], path[4096];
        snprintf(name, sizeof(name), "3D-Plane-%02d.ofs", o->plane_id);
        pf_join_path(path, sizeof(path), req->export_ofs, name);
        if (ofs_write(path, o) == 0) {
            written++;
        }
    }

    if (req->have_plane && written == 0)
        pf_fatal("plane %d has no defined depth data in playlist %s",
                 req->plane, p->id);

    printf("Exported %d plane(s) from playlist %s to '%s'\n",
           written, p->id, req->export_ofs);
    if (req->debug)
        pf_print_export_details(&set, msgs);

    planeset_free(&set);
    return 0;
}

static int iso_export_json(const Iso *iso, const IsoRequest *req,
                           const BdmvPlaylist *p)
{
    PlaneData pd;
    PlaneSet set;
    char what[64];

    snprintf(what, sizeof(what), "playlist %s", p->id);
    collect_playlist_planes(iso, p, &pd);
    build_plane_set(&pd, &set, req, what);
    long long msgs = pd.msgs;
    pf_planes_free(&pd);

    if (set.n == 0)
        pf_fatal("every plane in playlist %s is empty; nothing to export",
                 p->id);
    int combined = pf_path_has_ext(req->export_json, ".json");
    if (pjson_write(req->export_json, &set, combined) != 0) {
        planeset_free(&set);
        pf_fatal("cannot write plane JSON to '%s'", req->export_json);
    }

    if (req->have_plane && set.n == 0)
        pf_fatal("plane %d has no defined depth data in playlist %s",
                 req->plane, p->id);

    printf("Exported %d plane(s) from playlist %s to '%s'\n",
           set.n, p->id, req->export_json);
    if (req->debug)
        pf_print_export_details(&set, msgs);

    planeset_free(&set);
    return 0;
}

/* ── JSON output ───────────────────────────────────────────────────── */

static void write_plane_details(FILE *o, const ScanResult *sr, int show_empty)
{
    int first = 1;

    for (int p = 0; p < sr->planes; p++) {
        const PlaneStat *st = &sr->ps[p];
        int mn = st->have_minmax ? st->min : 0;
        int mx = st->have_minmax ? st->max : 0;
        const char *type = (mn == 0 && mx == 0) ? "empty"
                         : (mn == mx) ? "static" : "dynamic";

        if (!show_empty && strcmp(type, "empty") == 0)
            continue;
        if (!first)
            fputs(",\n", o);
        first = 0;
        fprintf(o, "\n        \"%d\": {\n", p);
        fprintf(o, "          \"type\": \"%s\",\n", type);
        fprintf(o, "          \"frames\": %lld,\n", st->frames);
        fprintf(o, "          \"min\": %d,\n", mn);
        fprintf(o, "          \"max\": %d,\n", mx);
        fprintf(o, "          \"changes\": %lld\n", st->changes);
        fputs("        }", o);
    }
    if (!first)
        fputs("\n      ", o);
}

typedef struct {
    const char *code;
    const char *name;
} LanguageName;

static const LanguageName language_names[] = {
    {"eng", "English"},        {"spa", "Spanish"},
    {"fra", "French"},         {"fre", "French"},
    {"deu", "German"},         {"ger", "German"},
    {"ita", "Italian"},        {"jpn", "Japanese"},
    {"kor", "Korean"},         {"zho", "Chinese"},
    {"chi", "Chinese"},        {"rus", "Russian"},
    {"por", "Portuguese"},     {"nld", "Dutch"},
    {"dut", "Dutch"},          {"swe", "Swedish"},
    {"nor", "Norwegian"},      {"dan", "Danish"},
    {"fin", "Finnish"},        {"pol", "Polish"},
    {"ces", "Czech"},          {"cze", "Czech"},
    {"slk", "Slovak"},         {"slo", "Slovak"},
    {"hun", "Hungarian"},      {"tur", "Turkish"},
    {"ell", "Greek"},          {"gre", "Greek"},
    {"heb", "Hebrew"},         {"ara", "Arabic"},
    {"hin", "Hindi"},          {"tha", "Thai"},
    {"vie", "Vietnamese"},     {"ind", "Indonesian"},
    {"msa", "Malay"},          {"may", "Malay"},
    {"ukr", "Ukrainian"},      {"ron", "Romanian"},
    {"rum", "Romanian"},       {"bul", "Bulgarian"},
    {"hrv", "Croatian"},       {"srp", "Serbian"},
    {"slv", "Slovenian"},      {"est", "Estonian"},
    {"lav", "Latvian"},        {"lit", "Lithuanian"},
    {"isl", "Icelandic"},      {"ice", "Icelandic"},
    {"gle", "Irish"},          {"cym", "Welsh"},
    {"wel", "Welsh"},          {"glg", "Galician"},
    {"cat", "Catalan"},        {"eus", "Basque"},
    {"baq", "Basque"},         {"fas", "Persian"},
    {"per", "Persian"},        {"urd", "Urdu"},
    {"ben", "Bengali"},        {"tam", "Tamil"},
    {"tel", "Telugu"},         {"mal", "Malayalam"},
    {"kan", "Kannada"},        {"mar", "Marathi"},
    {"guj", "Gujarati"},       {"pan", "Punjabi"},
    {"sin", "Sinhala"},        {"khm", "Khmer"},
    {"lao", "Lao"},            {"mya", "Burmese"},
    {"bur", "Burmese"},        {"nep", "Nepali"},
    {"amh", "Amharic"},        {"swa", "Swahili"},
    {"afr", "Afrikaans"},      {"sqi", "Albanian"},
    {"alb", "Albanian"},       {"hye", "Armenian"},
    {"arm", "Armenian"},       {"aze", "Azerbaijani"},
    {"bel", "Belarusian"},     {"bos", "Bosnian"},
    {"mkd", "Macedonian"},     {"mac", "Macedonian"},
    {"mlt", "Maltese"},        {"mon", "Mongolian"},
    {"fil", "Filipino"},       {"und", "Undetermined"},
    {"mul", "Multiple"},       {"zxx", "No linguistic content"},
    {"mis", "Miscellaneous"},
};

static const char *language_full_name(const char *code)
{
    if (!code || !code[0])
        return NULL;
    for (size_t i = 0; i < sizeof(language_names) / sizeof(language_names[0]);
         i++)
        if (strcmp(language_names[i].code, code) == 0)
            return language_names[i].name;
    return NULL;
}

static void write_language(FILE *o, const char *code)
{
    const char *name = language_full_name(code);

    if (!code || !code[0])
        fputs("\"Unknown\"", o);
    else if (name)
        fprintf(o, "\"%s (%s)\"", name, code);
    else
        fprintf(o, "\"Unknown (%s)\"", code);
}

static void language_text(char *dst, size_t cap, const char *code)
{
    const char *name = language_full_name(code);

    if (!code || !code[0])
        snprintf(dst, cap, "Unknown");
    else if (name)
        snprintf(dst, cap, "%s (%s)", name, code);
    else
        snprintf(dst, cap, "Unknown (%s)", code);
}

static void print_subtitle_table(const BdmvPlaylist *p, int debug)
{
    size_t count = bdmv_subtitle_track_count(p);
    if (!count) {
        puts("  No subtitle tracks found.");
        return;
    }
    printf("  %-5s  %-28s  %s\n", "Track", "Language", "Plane");
    puts("  -----  ----------------------------  -----");
    for (size_t track = 0; track < count; track++) {
        size_t index = 0;
        if (!bdmv_subtitle_track_index(p, track, &index))
            continue;
        const BdmvSubtitle *sub = &p->subs[index];
        char language[48], plane[16];
        language_text(language, sizeof(language), sub->language);
        if (sub->offset_sequence >= 0)
            snprintf(plane, sizeof(plane), "%d", sub->offset_sequence);
        else
            snprintf(plane, sizeof(plane), "None");
        printf("  %-5zu  %-28s  %s\n", track, language, plane);
        if (debug)
            printf("    PID 0x%04x, %s, stereo %s, SS plane %d, "
                   "top plane %d, bottom plane %d, dialog region %s\n",
                   (unsigned)sub->pid, sub->is_pg ? "PG" : "TextST",
                   sub->stereo ? "yes" : "no",
                   sub->ss_offset_sequence, sub->top_offset_sequence,
                   sub->bottom_offset_sequence,
                   sub->dialog_region_valid ? "yes" : "no");
    }
}

static void write_tracks(FILE *o, const BdmvPlaylist *p, const char *ind,
                         int debug)
{
    size_t count = bdmv_subtitle_track_count(p);

    if (debug)
        fprintf(o, "%s\"number_of_offset_sequences\": %d,\n",
                ind, p->plane_count);
    fprintf(o, "%s\"tracks\": [", ind);
    for (size_t track = 0; track < count; track++) {
        size_t index = 0;
        const BdmvSubtitle *s;

        if (!bdmv_subtitle_track_index(p, track, &index))
            continue;
        s = &p->subs[index];
        if (track)
            fputc(',', o);
        fprintf(o, "\n%s  {\n", ind);
        fprintf(o, "%s    \"track\": %zu,\n", ind, track);
        fprintf(o, "%s    \"language\": ", ind);
        write_language(o, s->language);
        fprintf(o, ",\n%s    \"plane\": ", ind);
        opt_int(o, s->offset_sequence);
        if (debug) {
            fprintf(o, ",\n%s    \"pid\": %u", ind, (unsigned)s->pid);
            fprintf(o, ",\n%s    \"pid_hex\": \"0x%04x\"", ind,
                    (unsigned)s->pid);
            fprintf(o, ",\n%s    \"type\": \"%s\"", ind,
                    s->is_pg ? "PG" : "TextST");
            fprintf(o, ",\n%s    \"stereo\": %s", ind,
                    s->stereo ? "true" : "false");
            fprintf(o, ",\n%s    \"ss_plane\": ", ind);
            opt_int(o, s->ss_offset_sequence);
            fprintf(o, ",\n%s    \"top_as_plane\": ", ind);
            opt_int(o, s->top_offset_sequence);
            fprintf(o, ",\n%s    \"bottom_as_plane\": ", ind);
            opt_int(o, s->bottom_offset_sequence);
            fprintf(o, ",\n%s    \"dialog_region\": %s", ind,
                    s->dialog_region_valid ? "true" : "false");
        }
        fprintf(o, "\n%s  }", ind);
    }
    if (count)
        fprintf(o, "\n%s", ind);
    fprintf(o, "]\n");
}

/* ── playlist inventory ────────────────────────────────────────────── */

static void hms_text(char *dst, size_t cap, double seconds)
{
    long long s = (long long)(seconds + 0.5);
    snprintf(dst, cap, "%lld:%02lld:%02lld", s / 3600, s / 60 % 60, s % 60);
}

static void write_audio_json(FILE *out, const char *audio)
{
    const char *p = audio;
    int first = 1;

    fputc('[', out);
    while (p && *p) {
        const char *end;
        while (*p == ' ')
            p++;
        if (!*p)
            break;
        end = strchr(p, ' ');
        if (!end)
            end = p + strlen(p);
        if (!first)
            fputs(", ", out);
        first = 0;
        char code[8];
        size_t n = (size_t)(end - p);
        if (n >= sizeof(code))
            n = sizeof(code) - 1;
        memcpy(code, p, n);
        code[n] = 0;
        json_str(out, code);
        p = end;
    }
    fputc(']', out);
}

static int iso_list_playlists(const Iso *iso, const IsoRequest *req)
{
    BdmvTitles *t = bdmv_titles(iso->bdmv, 120, 1);
    const BdmvTitle *probable = NULL;

    for (size_t i = 0; t && i < t->ntitles; i++)
        if (t->titles[i].is_main) {
            probable = &t->titles[i];
            break;
        }

    if (!req->report && !json_only) {
        if (req->debug)
            printf("Title  Playlist  Runtime       Chapters     Clips  Planes  "
                   "Type  Audio        Subs  Note\n");
        else
            printf("Title  Playlist  Duration     Format  Note\n"
                   "-----  --------  -----------  ------  ----\n");
        for (size_t i = 0; t && i < t->ntitles; i++) {
            const BdmvTitle *x = &t->titles[i];
            char runtime[32];
            hms_text(runtime, sizeof(runtime), x->seconds);
            if (req->debug)
                printf("%5d  %-8s  %-11s  %3zu %-8s  %4zu %-5s  %6d  %-4s  "
                       "%-11s  %4zu  (%s)\n",
                       x->number, x->id, runtime,
                       x->chapters, x->chapters == 1 ? "chapter" : "chapters",
                       x->clips, x->clips == 1 ? "clip" : "clips",
                       x->planes, x->is_3d ? "3D" : "2D",
                       x->audio && x->audio[0] ? x->audio : "-",
                       x->subtitle_tracks, x->note ? x->note : "");
            else
                printf("%5d  %-8s  %-11s  %-6s  %s\n",
                       x->number, x->id, runtime, x->is_3d ? "3D" : "2D",
                       x->note ? x->note : "");
        }
        bdmv_titles_free(t);
        return 0;
    }

    FILE *out = req->report ? fopen(req->report, "w") : stdout;
    if (!out)
        pf_fatal("cannot write '%s'", req->report);

    fprintf(out, "{\n  \"input\": ");
    json_str(out, req->input);
    fprintf(out, ",\n  \"container\": \"iso\",\n");
    fprintf(out, "  \"udf_version\": ");
    json_str(out, udf_version(iso->udf));
    fprintf(out, ",\n  \"volume_id\": ");
    json_str(out, udf_volume_id(iso->udf));
    fprintf(out, ",\n  \"min_title_length\": %.1f,\n", t->min_seconds);
    fprintf(out, "  \"min_applied\": %s,\n", t->min_applied ? "true" : "false");
    fprintf(out, "  \"main_titles\": %d,\n", t->main_titles);
    fprintf(out, "  \"probable_playlist\": ");
    if (probable)
        json_str(out, probable->id);
    else
        fputs("null", out);
    fprintf(out, ",\n  \"titles\": [");
    for (size_t i = 0; t && i < t->ntitles; i++) {
        const BdmvTitle *x = &t->titles[i];
        char runtime[32];
        hms_text(runtime, sizeof(runtime), x->seconds);
        if (i)
            fputc(',', out);
        fprintf(out, "\n    {\n      \"number\": %d,\n", x->number);
        fprintf(out, "      \"playlist\": ");
        json_str(out, x->id);
        fprintf(out, ",\n      \"runtime\": ");
        json_str(out, runtime);
        fprintf(out, ",\n      \"seconds\": %.3f,\n", x->seconds);
        fprintf(out, "      \"footage\": %.3f,\n", x->footage);
        fprintf(out, "      \"chapters\": %zu,\n", x->chapters);
        fprintf(out, "      \"clips\": %zu,\n", x->clips);
        fprintf(out, "      \"planes\": %d,\n", x->planes);
        fprintf(out, "      \"is_3d\": %s,\n", x->is_3d ? "true" : "false");
        fprintf(out, "      \"main\": %s,\n", x->is_main ? "true" : "false");
        fprintf(out, "      \"audio\": ");
        write_audio_json(out, x->audio);
        fprintf(out, ",\n      \"subtitles\": %zu,\n", x->subtitle_tracks);
        fprintf(out, "      \"note\": ");
        json_str(out, x->note ? x->note : "");
        fprintf(out, ",\n      \"version_of\": ");
        if (x->version_of)
            fprintf(out, "%d", x->version_of);
        else
            fputs("null", out);
        fprintf(out, ",\n      \"version_parts\": [");
        for (size_t k = 0; k < x->nversion_parts; k++) {
            if (k)
                fputc(',', out);
            fprintf(out, "\n        {\"start\": %.3f, \"end\": %.3f, "
                    "\"clips\": ", x->version_parts[k * 2],
                    x->version_parts[k * 2 + 1]);
            json_str(out, x->version_clips[k]);
            fputc('}', out);
        }
        if (x->nversion_parts)
            fprintf(out, "\n      ");
        fprintf(out, "]\n    }");
    }
    if (t && t->ntitles)
        fputs("\n  ", out);
    fprintf(out, "]\n}\n");
    fclose(out);
    printf("Wrote %s\n", req->report);
    bdmv_titles_free(t);
    return 0;
}

/* ── analyze ───────────────────────────────────────────────────────── */

static int iso_analyze(const Iso *iso, const IsoRequest *req,
                       const PlaylistSel *sel)
{
    FILE *out = stdout;
    if (req->report) {
        out = fopen(req->report, "w");
        if (!out)
            pf_fatal("cannot write '%s'", req->report);
    }

    if (!req->report && !req->json_output) {
        printf("File: %s\n", req->input);
        fflush(stdout);
    }
    ScanCache cache = {0};
    scan_selected(iso, sel, &cache);

    if (!req->report && !req->json_output) {
        size_t count = bdmv_playlist_count(iso->bdmv);
        for (size_t i = 0; i < count; i++) {
            BdmvPlaylist *p = bdmv_playlist_at(iso->bdmv, i);
            if (!playlist_selected(p, sel))
                continue;
            ScanResult sr;
            summarize_playlist(&cache, p, &sr);
            printf("\nPlaylist %s\n", p->id);
            pf_print_plane_summary(stdout, &sr, req->show_empty);
            if (req->debug) {
                printf("Details: %lld OFMD message(s), %d plane slots, "
                       "%d playlist offset sequences\n",
                       sr.ofmd_messages, sr.planes, p->plane_count);
                if (sr.frame_rate >= 0) {
                    printf("Frame rate code: %d\n", sr.frame_rate);
                }
                for (size_t c = 0; c < p->nclips; c++)
                    printf("Clip: base %s, dependent %s\n",
                           p->clips[c].base, p->clips[c].dependent);
            }
            puts("\nSubtitles");
            print_subtitle_table(p, req->debug);
            scan_result_free(&sr);
        }
        scan_cache_free(&cache);
        return 0;
    }

    fprintf(out, "{\n");
    fprintf(out, "  \"input\": ");
    json_str(out, req->input);
    fprintf(out, ",\n");
    fprintf(out, "  \"container\": \"iso\",\n");
    fprintf(out, "  \"udf_version\": ");
    json_str(out, udf_version(iso->udf));
    fprintf(out, ",\n");
    fprintf(out, "  \"volume_id\": ");
    json_str(out, udf_volume_id(iso->udf));
    fprintf(out, ",\n");
    fprintf(out, "  \"playlists\": [");

    size_t count = bdmv_playlist_count(iso->bdmv);
    int first = 1;

    for (size_t i = 0; i < count; i++) {
        BdmvPlaylist *p = bdmv_playlist_at(iso->bdmv, i);
        if (!playlist_selected(p, sel))
            continue;

        ScanResult sr;
        summarize_playlist(&cache, p, &sr);

        if (!first)
            fputc(',', out);
        first = 0;

        fprintf(out, "\n    {\n");
        fprintf(out, "      \"id\": ");
        json_str(out, p->id);
        fprintf(out, ",\n");
        fprintf(out, "      \"clips\": [");
        for (size_t c = 0; c < p->nclips; c++) {
            if (c)
                fputs(", ", out);
            fprintf(out, "{\"base\": ");
            json_str(out, p->clips[c].base);
            fprintf(out, ", \"dependent\": ");
            json_str(out, p->clips[c].dependent);
            fputc('}', out);
        }
        fprintf(out, "],\n");
        fprintf(out, "      \"ofmd_messages\": %lld,\n", sr.ofmd_messages);
        fprintf(out, "      \"planes\": %d,\n", sr.planes);
        fprintf(out, "      \"frame_rate\": ");
        if (sr.frame_rate >= 0) {
            char rate[32];
            pf_frame_rate_text(sr.frame_rate, rate, sizeof(rate));
            json_str(out, rate);
        } else {
            fputs("null", out);
        }
        fprintf(out, ",\n");
        fprintf(out, "      \"plane_details\": {");
        write_plane_details(out, &sr, req->show_empty);
        fprintf(out, "},\n");
        fprintf(out, "      \"subtitles\": {\n");
        write_tracks(out, p, "        ", req->debug);
        fprintf(out, "      }\n");
        fprintf(out, "    }");

        scan_result_free(&sr);
    }

    if (!first)
        fputs("\n  ", out);
    fprintf(out, "]\n}\n");

    scan_cache_free(&cache);

    if (req->report) {
        fclose(out);
        printf("Wrote %s\n", req->report);
    }
    return 0;
}

/* ── subtitle listing ──────────────────────────────────────────────── */

static void plane_text(char *dst, size_t cap, int v)
{
    if (v >= 0)
        snprintf(dst, cap, "%d", v);
    else
        snprintf(dst, cap, "-");
}

static int iso_list_subs(const Iso *iso, const IsoRequest *req,
                         const PlaylistSel *sel)
{
    size_t count = bdmv_playlist_count(iso->bdmv);
    int first = 1;

    for (size_t i = 0; i < count; i++) {
        BdmvPlaylist *p = bdmv_playlist_at(iso->bdmv, i);
        if (!playlist_selected(p, sel) || json_only)
            continue;

        if (!first)
            putchar('\n');
        first = 0;

        size_t ntracks = bdmv_subtitle_track_count(p);
        if (req->debug)
            printf("Playlist %s  (%d offset sequences)\n", p->id,
                   p->plane_count);
        else
            printf("Playlist %s\n", p->id);
        if (!req->debug) {
            print_subtitle_table(p, 0);
            continue;
        }
        if (ntracks == 0) {
            printf("  no subtitle tracks\n");
            continue;
        }

        printf("  %-5s %-24s %-5s %-7s %-6s %-6s %-8s\n",
               "Track", "Language", "Plane", "PID", "Type", "Stereo",
               "SS plane");
        for (size_t track = 0; track < ntracks; track++) {
            size_t index = 0;
            const BdmvSubtitle *sub;
            char language[48], plane[16];
            if (!bdmv_subtitle_track_index(p, track, &index))
                continue;
            sub = &p->subs[index];
            language_text(language, sizeof(language), sub->language);
            plane_text(plane, sizeof(plane), sub->offset_sequence);
            char pid[8], ss[16];
            snprintf(pid, sizeof(pid), "0x%04x", (unsigned)sub->pid);
            plane_text(ss, sizeof(ss), sub->ss_offset_sequence);
            printf("  %-5zu %-24s %-5s %-7s %-6s %-6s %-8s\n",
                   track, language, plane, pid,
                   sub->is_pg ? "PG" : "TextST",
                   sub->stereo ? "yes" : "no", ss);
        }
    }

    if (req->report || json_only) {
        FILE *out = req->report ? fopen(req->report, "w") : stdout;
        if (!out)
            pf_fatal("cannot write '%s'", req->report);

        fprintf(out, "{\n");
        fprintf(out, "  \"input\": ");
        json_str(out, req->input);
        fprintf(out, ",\n");
        fprintf(out, "  \"container\": \"iso\",\n");
        fprintf(out, "  \"playlists\": [");

        int first_playlist = 1;
        for (size_t i = 0; i < count; i++) {
            BdmvPlaylist *p = bdmv_playlist_at(iso->bdmv, i);
            if (!playlist_selected(p, sel))
                continue;

            if (!first_playlist)
                fputc(',', out);
            first_playlist = 0;
            fprintf(out, "\n    {\n");
            fprintf(out, "      \"id\": ");
            json_str(out, p->id);
            fprintf(out, ",\n");
            write_tracks(out, p, "      ", req->debug);
            fprintf(out, "    }");
        }
        if (!first_playlist)
            fputs("\n  ", out);
        fprintf(out, "]\n}\n");
        if (req->report) {
            fclose(out);
            printf("Wrote %s\n", req->report);
        }
    }
    return 0;
}

/* ── dump-sei ──────────────────────────────────────────────────────── */

static void dump_ofmd_msg(const OfmdMsg *msg)
{
    const uint8_t *rbsp = msg->rbsp;
    size_t rlen = msg->rlen;
    long idx = (long)msg->idx;
    uint8_t hb = msg->nal[0];
    printf("NAL header byte: 0x%02x  (nal_ref_idc=%d, type=%d)\n",
           hb, (hb >> 5) & 3, hb & 0x1f);
    printf("SEI NAL RBSP: %lu bytes, OFMD at offset %ld\n",
           (unsigned long)rlen, idx);

    size_t end = (size_t)idx + 20;
    if (end > rlen)
        end = rlen;
    for (size_t i = 0; i < end; i += 16) {
        printf("  %4lu: ", (unsigned long)i);
        for (size_t k = 0; k < 16 && i + k < end; k++) {
            if (k)
                putchar(' ');
            printf("%02x", rbsp[i + k]);
        }
        putchar('\n');
    }
}

static int dump_clip(const Iso *iso, const BdmvClipPair *pair)
{
    ClipMsgs head;
    uint64_t time;
    memset(&head, 0, sizeof(head));
    M2ts *m = open_dependent(iso, pair, dependent_pid(iso->bdmv, pair));
    read_msgs(m, 0, 1, &head, &time, NULL, 0);
    m2ts_close(m);
    const ClipMsgs *c = head.n ? &head : clip_msgs(iso, pair, NULL, 0);
    int found = c->n > 0;
    if (found)
        dump_ofmd_msg(&c->v[0]);
    clip_msgs_clear(&head);
    return found;
}

static int iso_dump_sei(const Iso *iso, const PlaylistSel *sel)
{
    size_t count = bdmv_playlist_count(iso->bdmv);

    for (size_t i = 0; i < count; i++) {
        BdmvPlaylist *p = bdmv_playlist_at(iso->bdmv, i);
        if (!playlist_selected(p, sel))
            continue;
        for (size_t c = 0; c < p->nclips; c++) {
            const BdmvClipPair *pair = &p->clips[c];
            if (!pair->dependent_m2ts)
                continue;
            if (dump_clip(iso, pair))
                return 0;
        }
    }

    printf("No SEI NAL with OFMD found.\n");
    return 0;
}

/* ── default subtitle selection ────────────────────────────────────── */
/* tsMuxer marks a stream as default with a SET_STREAM navigation command in
 * MovieObject.bdmv, immediately before the PlayPL command of the playlist.
 * The subtitle index is a 1-based 16-bit value in bytes 6-7; byte 6 carries
 * the selection flags. */

typedef struct {
    UdfNode *node;
    uint8_t *data;
    uint64_t size;
    size_t   cmd_off;
    int      changed;
} MobjEdit;

static uint16_t mobj_be16(const uint8_t *p)
{
    return (uint16_t)((p[0] << 8) | p[1]);
}

static uint32_t mobj_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | p[3];
}

static int mobj_is_set_stream(const uint8_t *c)
{
    return c[0] == 0x51 && c[1] == 0xC0 && c[2] == 0x00 && c[3] == 0x01;
}

static int mobj_is_no_blank(const uint8_t *c)
{
    return c[0] == 0x50 && c[1] == 0x40 && c[2] == 0x00 && c[3] == 0x01;
}

static void parse_default_sub(const char *s, unsigned *track, int *forced)
{
    char *end = NULL;
    unsigned long t = strtoul(s, &end, 10);

    if (end == s || t > 0xffff)
        pf_fatal("invalid -set-default-sub '%s' (expected TRACK[=all|=forced])",
                 s);
    if (*end == '\0' || strcmp(end, "=all") == 0)
        *forced = 0;
    else if (strcmp(end, "=forced") == 0)
        *forced = 1;
    else
        pf_fatal("invalid -set-default-sub mode '%s' (expected all or forced)",
                 end + 1);
    *track = (unsigned)t;
}

static void mobj_edit_build(MobjEdit *e, Iso *iso, const char *path,
                            unsigned playlist, unsigned sub_index,
                            int forced)
{
    UdfNode *n = udf_lookup(iso->udf, path);
    uint64_t size;
    uint8_t *buf;
    uint32_t payload;
    unsigned nobj, off, found = 0;
    uint8_t cmd[12] = {0x51, 0xC0, 0x00, 0x01, 0, 0, 0, 0, 0, 0, 0, 0};

    if (!n)
        pf_fatal("'%s' is missing from the image", path);
    size = udf_node_size(n);
    if (size < 50 || size > 65535)
        pf_fatal("'%s' has an unsupported size (%llu bytes)", path,
                 (unsigned long long)size);

    memset(e, 0, sizeof(*e));
    e->node = n;
    buf = (uint8_t *)xmalloc((size_t)size);
    memset(buf, 0, (size_t)size);
    if (udf_node_read(iso->udf, n, 0, buf, (size_t)size) != 0)
        pf_fatal("cannot read '%s'", path);
    if (memcmp(buf, "MOBJ", 4) != 0)
        pf_fatal("'%s' is not a MovieObject file", path);

    payload = mobj_be32(buf + 40);
    if (payload != size - 44)
        pf_fatal("'%s' has an invalid payload length", path);

    cmd[6] = (uint8_t)(0x80 | ((sub_index >> 8) & 0x0f));
    cmd[7] = (uint8_t)sub_index;
    if (!forced)
        cmd[6] |= 0x40;

    nobj = mobj_be16(buf + 48);
    off = 50;
    for (unsigned i = 0; i < nobj && off + 4 <= size; i++) {
        unsigned ncmd = mobj_be16(buf + off + 2);
        unsigned base = off + 4;

        if (base + (size_t)ncmd * 12 > size)
            pf_fatal("'%s' has a truncated object %u", path, i);
        for (unsigned k = 0; k < ncmd; k++) {
            uint8_t *c = buf + base + 12 * k;

            if (c[0] != 0x42 || c[1] != 0x82 ||
                mobj_be32(c + 4) != playlist)
                continue;

            {
                uint8_t *target = NULL;

                for (int j = (int)k - 1; j >= 0; j--) {
                    uint8_t *prev = buf + base + 12 * (unsigned)j;

                    if (mobj_is_set_stream(prev)) {
                        target = prev;
                        cmd[4] = prev[4];
                        cmd[5] = prev[5];
                        break;
                    }
                }
                if (!target)
                    for (int j = (int)k - 1; j >= 0; j--) {
                        uint8_t *prev = buf + base + 12 * (unsigned)j;

                        if (mobj_is_no_blank(prev)) {
                            target = prev;
                            break;
                        }
                    }
                if (!target)
                    pf_fatal("playlist %u has no SET_STREAM or no-blank command "
                             "in '%s'", playlist, path);

                e->changed = memcmp(target, cmd, sizeof(cmd)) != 0;
                memcpy(target, cmd, sizeof(cmd));
                e->cmd_off = (size_t)(target - buf);
                found = 1;
            }
            break;
        }
        if (found)
            break;
        off = base + (unsigned)ncmd * 12;
    }
    if (!found)
        pf_fatal("playlist %u is not referenced by '%s'", playlist, path);

    e->data = buf;
    e->size = size;
}

static void mobj_edit_write(MobjEdit *e, Iso *iso)
{
    PfFile f;
    size_t count = 0;
    const PfExtent *ext = udf_node_extents(e->node, &count);

    pf_file_set(&f, iso->img, (PfExtent *)ext, (int)count, e->size);
    if (pf_file_write(&f, e->cmd_off, e->data + e->cmd_off, 12) != 0)
        pf_fatal("cannot write '%s'", udf_node_name(e->node));
}

static void iso_set_default_sub(Iso *iso, const IsoRequest *req,
                                BdmvPlaylist *p)
{
    unsigned track, sub_index = 0, playlist;
    int forced;
    char *end = NULL;
    MobjEdit primary, backup;
    UdfNode *backup_node;
    int have_backup;

    parse_default_sub(req->set_default_sub, &track, &forced);

    {
        size_t index;
        if (!bdmv_subtitle_track_index(p, track, &index))
            pf_fatal("subtitle track %u not found in playlist %s", track, p->id);
        for (size_t i = 0; i <= index; i++)
            if (p->subs[i].play_item == 0)
                sub_index++;
        if (!sub_index || p->subs[index].play_item != 0)
            pf_fatal("subtitle track %u is not present in the first play item "
                     "of playlist %s", track, p->id);
    }

    playlist = (unsigned)strtoul(p->id, &end, 10);
    if (end == p->id || *end != '\0' || playlist > 99999)
        pf_fatal("playlist %s has an unsupported number", p->id);

    mobj_edit_build(&primary, iso, "BDMV/MovieObject.bdmv", playlist,
                    sub_index, forced);
    backup_node = udf_lookup(iso->udf, "BDMV/BACKUP/MovieObject.bdmv");
    have_backup = backup_node != NULL;
    if (have_backup) {
        udf_node_free(backup_node);
        mobj_edit_build(&backup, iso, "BDMV/BACKUP/MovieObject.bdmv",
                        playlist, sub_index, forced);
        if (backup.size != primary.size || backup.cmd_off != primary.cmd_off)
            pf_fatal("the MovieObject backup does not match the primary file");
    } else {
        pf_warn("BDMV/BACKUP/MovieObject.bdmv is missing");
    }

    if (!req->dry_run) {
        if (primary.changed)
            mobj_edit_write(&primary, iso);
        if (have_backup && backup.changed)
            mobj_edit_write(&backup, iso);
    }

    say("%s subtitle track %u as default in playlist %s%s\n",
           req->dry_run ? "Would mark" : "Marked", track, p->id,
           forced ? " (forced only)" : "");

    free(primary.data);
    udf_node_free(primary.node);
    if (have_backup) {
        free(backup.data);
        udf_node_free(backup.node);
    }
}

/* ── subtitle plane assignment ─────────────────────────────────────── */

typedef struct {
    unsigned track;
    int      plane;
} SubAssign;

typedef struct {
    BdmvPlaylist *playlist;
    size_t        index;
    int           old_plane;
    int           new_plane;
} SubChange;

static int parse_sub_assignments(const IsoRequest *req, SubAssign *out)
{
    for (int i = 0; i < req->nsub_plane; i++) {
        const char *s = req->sub_plane[i];
        char *end = NULL;

        unsigned long track = strtoul(s, &end, 10);
        if (end == s || *end != '=' || track > 0xffff)
            pf_fatal("invalid -set-sub-plane '%s' (expected TRACK=PLANE)", s);

        const char *ps = end + 1;
        long plane = strtol(ps, &end, 10);
        if (end == ps || *end != '\0' || plane < 0 || plane >= MAX_PLANE_COUNT)
            pf_fatal("invalid plane in -set-sub-plane '%s'; plane must be "
                     "0..%d", s, MAX_PLANE_COUNT - 1);

        out[i].track = (unsigned)track;
        out[i].plane = (int)plane;
    }
    return req->nsub_plane;
}

static void add_sub_change(SubChange **changes, size_t *n, size_t *cap,
                           BdmvPlaylist *playlist, size_t index,
                           int old_plane, int new_plane)
{
    for (size_t i = 0; i < *n; i++) {
        if ((*changes)[i].playlist == playlist && (*changes)[i].index == index) {
            (*changes)[i].new_plane = new_plane;
            return;
        }
    }
    if (*n == *cap) {
        *cap = *cap ? *cap * 2 : 16;
        *changes = (SubChange *)xrealloc(*changes, *cap * sizeof(**changes));
    }
    (*changes)[*n].playlist = playlist;
    (*changes)[*n].index = index;
    (*changes)[*n].old_plane = old_plane;
    (*changes)[*n].new_plane = new_plane;
    (*n)++;
}

static void patch_sub_byte(PfFile *f, size_t off, int old_plane, int new_plane,
                           const char *what)
{
    uint8_t got = 0;
    if (pf_file_read(f, off, &got, 1) != 0)
        pf_fatal("cannot read %s", what);
    if (got != (uint8_t)old_plane) {
        char expect[16];
        plane_text(expect, sizeof(expect), old_plane);
        pf_fatal("%s does not hold the expected plane %s", what, expect);
    }
    uint8_t v = (uint8_t)new_plane;
    if (pf_file_write(f, off, &v, 1) != 0)
        pf_fatal("cannot write %s", what);
}

static void patch_playlist_file(PfImage *img, UdfNode *node, const char *id,
                                const SubChange *changes, size_t n,
                                const BdmvPlaylist *playlist, int backup)
{
    if (!node)
        return;

    size_t nextents = 0;
    const PfExtent *ext = udf_node_extents(node, &nextents);
    PfFile f;
    pf_file_set(&f, img, (PfExtent *)ext, (int)nextents, udf_node_size(node));

    for (size_t i = 0; i < n; i++) {
        if (changes[i].playlist != playlist)
            continue;
        const BdmvSubtitle *sub = &playlist->subs[changes[i].index];
        char what[128];
        snprintf(what, sizeof(what), "%s playlist %s plane byte for PID 0x%04x",
                 backup ? "backup" : "primary", id, (unsigned)sub->pid);
        patch_sub_byte(&f, sub->plane_offset, sub->offset_sequence,
                       changes[i].new_plane, what);
        if (sub->ss_plane_offset) {
            snprintf(what, sizeof(what),
                     "%s playlist %s SS plane byte for PID 0x%04x",
                     backup ? "backup" : "primary", id, (unsigned)sub->pid);
            patch_sub_byte(&f, sub->ss_plane_offset, sub->ss_offset_sequence,
                           changes[i].new_plane, what);
        }
    }
}

static int iso_set_sub_planes(Iso *iso, const IsoRequest *req,
                              const PlaylistSel *sel)
{
    SubAssign assign[64];
    int nassign = parse_sub_assignments(req, assign);
    int seen[64] = {0};

    if (req->set_default_sub) {
        BdmvPlaylist *p = selection_single(iso, req, sel, "-set-default-sub");
        iso_set_default_sub(iso, req, p);
    }

    SubChange *changes = NULL;
    size_t nchanges = 0, cap = 0;
    size_t count = bdmv_playlist_count(iso->bdmv);
    size_t playlists = 0;

    for (size_t i = 0; i < count; i++) {
        BdmvPlaylist *p = bdmv_playlist_at(iso->bdmv, i);
        if (!playlist_selected(p, sel))
            continue;

        int have_ofmd = 0, ofmd_planes = -1;
        for (int a = 0; a < nassign; a++) {
            size_t index = 0;
            uint16_t pid;

            if (!bdmv_subtitle_track_index(p, assign[a].track, &index))
                continue;
            if (!p->subs[index].is_pg)
                pf_fatal("track %u in playlist %s is not a PG subtitle track",
                         assign[a].track, p->id);
            pid = p->subs[index].pid;

            if (assign[a].plane >= p->plane_count)
                pf_fatal("playlist %s defines %d offset sequence(s); "
                         "plane %d is not available", p->id,
                         p->plane_count, assign[a].plane);

            if (!have_ofmd) {
                ofmd_planes = -1;
                for (size_t c = 0; c < p->nclips; c++)
                    if (p->clips[c].dependent_m2ts) {
                        ofmd_planes = first_ofmd_planes(iso, &p->clips[c]);
                        break;
                    }
                have_ofmd = 1;
            }
            if (ofmd_planes >= 0 && assign[a].plane >= ofmd_planes)
                pf_fatal("playlist %s has OFMD for %d plane(s); plane %d "
                         "is not available", p->id, ofmd_planes,
                         assign[a].plane);

            /* Every play item carries its own copy of the same PID. */
            for (size_t s = 0; s < p->nsubs; s++) {
                BdmvSubtitle *sub = &p->subs[s];
                if (!sub->is_pg || sub->pid != pid)
                    continue;
                add_sub_change(&changes, &nchanges, &cap, p, s,
                               sub->offset_sequence, assign[a].plane);
            }
            seen[a] = 1;
        }
    }

    for (int a = 0; a < nassign; a++)
        if (!seen[a])
            pf_fatal("subtitle track %u not found in the selected playlists",
                     assign[a].track);

    int updated_tracks = 0;
    typedef struct { const char *id; size_t track; int from, to; } SubDone;
    SubDone *list = NULL;
    for (size_t i = 0; i < count; i++) {
        BdmvPlaylist *p = bdmv_playlist_at(iso->bdmv, i);
        size_t ntracks;

        if (!playlist_selected(p, sel))
            continue;
        ntracks = bdmv_subtitle_track_count(p);
        for (size_t track = 0; track < ntracks; track++) {
            size_t index = 0;
            const BdmvSubtitle *sub;
            int new_plane = 0, changed = 0;

            if (!bdmv_subtitle_track_index(p, track, &index))
                continue;
            sub = &p->subs[index];
            for (size_t c = 0; c < nchanges; c++) {
                if (changes[c].playlist != p)
                    continue;
                if (p->subs[changes[c].index].pid != sub->pid)
                    continue;
                changed = 1;
                new_plane = changes[c].new_plane;
            }
            if (!changed)
                continue;

            list = (SubDone *)xrealloc(list, (size_t)(updated_tracks + 1) *
                                                 sizeof(*list));
            list[updated_tracks++] = (SubDone){ p->id, track,
                                                sub->offset_sequence,
                                                new_plane };
            char old[16], ss[16];
            plane_text(old, sizeof(old), sub->offset_sequence);
            plane_text(ss, sizeof(ss), sub->ss_offset_sequence);
            if (sub->ss_plane_offset)
                say("playlist %s: track %zu plane %s -> %d, "
                       "SS plane %s -> %d\n",
                       p->id, track, old, new_plane, ss, new_plane);
            else
                say("playlist %s: track %zu plane %s -> %d\n",
                       p->id, track, old, new_plane);
        }
    }

    for (size_t i = 0; i < count; i++) {
        BdmvPlaylist *p = bdmv_playlist_at(iso->bdmv, i);
        if (!playlist_selected(p, sel))
            continue;

        int used = 0;
        for (size_t c = 0; c < nchanges; c++)
            if (changes[c].playlist == p)
                used = 1;
        if (!used)
            continue;

        playlists++;
        if (req->dry_run)
            continue;

        patch_playlist_file(iso->img, p->mpls, p->id, changes, nchanges, p, 0);
        if (p->mpls_backup) {
            if (udf_node_size(p->mpls_backup) != udf_node_size(p->mpls))
                pf_fatal("backup playlist for %s has a different size", p->id);
            patch_playlist_file(iso->img, p->mpls_backup, p->id, changes,
                                nchanges, p, 1);
        } else {
            pf_warn("playlist %s has no backup copy", p->id);
        }
    }

    if (req->dry_run) {
        if (nassign)
            say("Dry run: %d subtitle track(s) would be updated in %d "
                   "playlist(s); nothing written\n", updated_tracks,
                   (int)playlists);
    } else {
        if (pf_image_commit(iso->img) != 0)
            pf_fatal("cannot commit changes to '%s'", req->input);
        if (nassign)
            say("Updated %d subtitle track(s) in %d playlist(s) in '%s'\n",
                   updated_tracks, (int)playlists, req->input);
    }

    if (json_only) {
        printf("{\n  \"input\": ");
        json_str(stdout, req->input);
        printf(",\n  \"operation\": \"subtitles\",\n  \"dry_run\": %s,\n"
               "  \"default_subtitle\": ", req->dry_run ? "true" : "false");
        if (req->set_default_sub)
            json_str(stdout, req->set_default_sub);
        else
            fputs("null", stdout);
        printf(",\n  \"tracks\": [");
        for (int i = 0; i < updated_tracks; i++) {
            printf("%s\n    {\"playlist\": ", i ? "," : "");
            json_str(stdout, list[i].id);
            printf(", \"track\": %zu, \"old_plane\": %d, \"new_plane\": %d}",
                   list[i].track, list[i].from, list[i].to);
        }
        printf("%s]\n}\n", updated_tracks ? "\n  " : "");
    }
    free(list);
    free(changes);
    return 0;
}

/* ── depth editing ─────────────────────────────────────────────────── */

static int nal_phys_offset(const M2tsNal *nal, size_t off, uint64_t *phys)
{
    for (size_t i = 0; i < nal->nspans; i++) {
        const M2tsSpan *s = &nal->spans[i];
        if (off >= s->off && off < s->off + s->len) {
            if (s->phys == UINT64_MAX)
                return 0;
            *phys = s->phys + (off - s->off);
            return 1;
        }
    }
    return 0;
}

static void print_plane_list(const int *planes, int n, char *out, size_t cap)
{
    size_t used = 0;
    out[0] = '\0';
    for (int i = 0; i < n && used < cap; i++)
        used += (size_t)snprintf(out + used, cap - used, "%s%d",
                                 i ? ", " : "", planes[i]);
}

/* ── plane growth ──────────────────────────────────────────────────── */

typedef struct {
    int       old_planes;
    int       new_planes;
    long long messages;
    long long frames;
} GrowCtx;

static void grow_put(uint8_t **d, size_t *len, size_t *cap,
                     const void *p, size_t n)
{
    if (*len + n > *cap) {
        size_t nc = *cap ? *cap * 2 : 65536;
        while (nc < *len + n)
            nc *= 2;
        *d = (uint8_t *)xrealloc(*d, nc);
        *cap = nc;
    }
    memcpy(*d + *len, p, n);
    *len += n;
}

/* Locate an Annex-B start code at or after from.  *sclen receives 3 or 4. */
static size_t scan_start_code(const uint8_t *p, size_t n, size_t from,
                              size_t *sclen)
{
    for (size_t i = from; i + 3 <= n; i++) {
        if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1) {
            if (i > from && p[i - 1] == 0) {
                *sclen = 4;
                return i - 1;
            }
            *sclen = 3;
            return i;
        }
    }
    return (size_t)-1;
}

/* Ask the writer for priority packets for the message unit at offset, as
 * tsMuxer does for one message in every access unit.  A player may ignore
 * messages without them. */
static void mark_priority(const PfTsPes *pes, size_t offset, size_t len)
{
    if (pes->priority && !pes->priority->len) {
        pes->priority->start = offset;
        pes->priority->len = len;
    }
}

static int has_ofmd_magic(const uint8_t *p, size_t n)
{
    for (size_t i = 0; i + OFMD_MAGIC_LEN <= n; i++)
        if (memcmp(p + i, OFMD_MAGIC, OFMD_MAGIC_LEN) == 0)
            return 1;
    return 0;
}

/* Rebuild every OFMD SEI in one PES with the new plane count.  The existing
 * plane bytes are preserved and the added planes are left undefined. */
static int grow_transform(const PfTsPes *pes, uint8_t **out, size_t *out_len,
                          void *ctx)
{
    GrowCtx *g = (GrowCtx *)ctx;
    const uint8_t *p = pes->elementary;
    size_t n = pes->elementary_len;
    uint8_t *dst = NULL;
    size_t dlen = 0, dcap = 0;
    size_t pos = 0;
    int changed = 0;

    if (!n || !has_ofmd_magic(p, n))
        return 0;

    while (pos + 3 <= n) {
        size_t sc = 0, nsc = 0;
        size_t scpos = scan_start_code(p, n, pos, &sc);
        if (scpos == (size_t)-1) {
            grow_put(&dst, &dlen, &dcap, p + pos, n - pos);
            break;
        }
        if (scpos > pos)
            grow_put(&dst, &dlen, &dcap, p + pos, scpos - pos);

        size_t ns = scpos + sc;
        size_t next = scan_start_code(p, n, ns, &nsc);
        size_t ne = next == (size_t)-1 ? n : next;
        int replaced = 0;

        if (ns < ne && (p[ns] & 0x1f) == NAL_SEI && ne > ns + 1) {
            size_t rlen = 0;
            uint8_t *rbsp = ebsp_to_rbsp(p + ns + 1, ne - ns - 1, &rlen);
            long idx = find_ofmd(rbsp, rlen);
            OfmdFields f;

            if (idx >= 0 && ofmd_fields(rbsp + (size_t)idx,
                                        rlen - (size_t)idx, &f) == 0 &&
                f.frames > 0 && f.planes > 0) {
                size_t oldbody = (size_t)f.planes * (size_t)f.frames;

                if (f.planes != g->old_planes)
                    pf_fatal("dependent clip changes its OFMD plane count "
                             "inside one stream");
                if ((size_t)idx + OFMD_HDR + oldbody > rlen) {
                    free(rbsp);
                    pf_fatal("OFMD message is shorter than its plane count");
                }

                size_t newbody = (size_t)g->new_planes * (size_t)f.frames;
                uint8_t *blk = (uint8_t *)xrealloc(NULL, OFMD_HDR + newbody);
                memcpy(blk, rbsp + (size_t)idx, OFMD_HDR);
                if (!pes->has_pts) {
                    free(blk);
                    free(rbsp);
                    pf_fatal("cannot rebuild OFMD without a video PES PTS");
                }
                ofmd_set_pts(blk, pes->pts);
                blk[10] = (uint8_t)((blk[10] & 0x80) |
                                    (g->new_planes & 0x7f));
                memcpy(blk + OFMD_HDR, rbsp + (size_t)idx + OFMD_HDR,
                       oldbody);
                memset(blk + OFMD_HDR + oldbody, 0x80, newbody - oldbody);

                size_t slen = 0;
                uint8_t *sei = build_ofmd_sei_nal(blk, OFMD_HDR + newbody,
                                                  p[ns], &slen);
                mark_priority(pes, dlen, sc + slen);
                grow_put(&dst, &dlen, &dcap, p + scpos, sc);
                grow_put(&dst, &dlen, &dcap, sei, slen);
                free(sei);
                free(blk);

                replaced = 1;
                changed = 1;
                g->messages++;
                g->frames += f.frames;
            }
            free(rbsp);
        }

        if (!replaced) {
            grow_put(&dst, &dlen, &dcap, p + scpos, sc);
            grow_put(&dst, &dlen, &dcap, p + ns, ne - ns);
        }
        pos = ne;
    }

    if (!changed) {
        free(dst);
        return 0;
    }
    *out = dst;
    *out_len = dlen;
    return 1;
}

/* Plane count and frame rate shared by every message of a clip.  Returns 0
 * when the clip has no planes. */
static int clip_ofmd_layout(const Iso *iso, const BdmvClipPair *pair,
                            int *planes, int *rate)
{
    const ClipMsgs *msgs = clip_msgs(iso, pair, NULL, 0);
    int found = 0;
    for (size_t i = 0; i < msgs->n; i++) {
        const OfmdFields *f = &msgs->v[i].f;
        if (!msgs->v[i].valid)
            continue;
        if (!found) {
            *planes = f->planes;
            *rate = f->frame_rate;
            found = 1;
        } else if (f->planes != *planes || f->frame_rate != *rate) {
            pf_fatal("clip %s changes its OFMD plane or frame-rate layout; "
                     "plane growth needs a stable layout", pair->dependent);
        }
    }
    return found;
}

static void node_write(Iso *iso, UdfNode *node, uint64_t off,
                       const void *buf, size_t len, const char *what)
{
    size_t nextents = 0;
    const PfExtent *ext = udf_node_extents(node, &nextents);
    PfFile f;

    pf_file_set(&f, iso->img, (PfExtent *)ext, (int)nextents,
                udf_node_size(node));
    if (pf_file_write(&f, off, buf, len) != 0)
        pf_fatal("cannot write %s", what);
}

static void grow_put_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static uint16_t grow_be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static uint32_t grow_be24(const uint8_t *p)
{
    return ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | p[2];
}

static uint32_t grow_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | p[3];
}

static void node_write_resized(Iso *iso, UdfNode *node, const uint8_t *data,
                               size_t size, uint64_t reserved_off,
                               uint64_t reserved_bytes, const char *what)
{
    size_t count = 0;
    const PfExtent *ext = udf_node_extents(node, &count);
    uint64_t capacity = 0;
    for (size_t i = 0; i < count; i++)
        capacity += ext[i].len;

    char err[256];
    if (size > capacity) {
        uint64_t blocks = ((uint64_t)size + PF_SECTOR_SIZE - 1) /
                          PF_SECTOR_SIZE;
        uint64_t bytes = blocks * PF_SECTOR_SIZE;
        if (!reserved_bytes || bytes > reserved_bytes)
            pf_fatal("reserved space is too small for %s", what);
        PfExtent added = { 0, reserved_off, bytes };
        if (pf_image_write(iso->img, reserved_off, data, size) != 0)
            pf_fatal("cannot write %s", what);
        if (udf_rewrite_file(iso->udf, node, &added, 1, size, err,
                             sizeof(err)) != 0)
            pf_fatal("cannot resize %s: %s", what,
                     err[0] ? err : "file entry update failed");
    } else {
        if (size != udf_node_size(node) &&
            udf_rewrite_file(iso->udf, node, ext, count, size, err,
                             sizeof(err)) != 0)
            pf_fatal("cannot resize %s: %s", what,
                     err[0] ? err : "file entry update failed");
        node_write(iso, node, 0, data, size, what);
    }
}

typedef struct {
    uint32_t source_packet;
    uint32_t output_packet;
    uint32_t pts_coarse;
} CpiSsEntry;

typedef struct {
    uint32_t fine_ref;
    uint32_t pts;
    uint32_t packet;
} CpiSsCoarse;

typedef struct {
    uint16_t    pid;
    CpiSsEntry *entries;
    size_t      count;
    size_t      next;
    uint32_t    old_coarse_count;
    uint32_t    old_fine_start;
} CpiSsMap;

/* Read or update the video EP_map for one dependent-view PID.  The source
 * packet positions identify PES starts; the repacketizer supplies their new
 * packet indexes without changing the table's PTS and frame-boundary data. */
static int cpi_ss_process(uint8_t **data_ptr, size_t *size_ptr,
                          uint16_t pid, CpiSsMap *map, int update,
                          const char *clip_id)
{
    uint8_t *data = *data_ptr;
    size_t size = *size_ptr;
    if (size < 28 || memcmp(data, "HDMV", 4) != 0)
        pf_fatal("clip %s has an invalid CLPI header", clip_id);

    uint32_t extension = grow_be32(data + 24);
    if (!extension)
        return 0;
    if (extension > size - 12)
        pf_fatal("clip %s has an invalid CLPI extension address", clip_id);

    uint64_t extension_end64 = (uint64_t)extension + 4 +
                               grow_be32(data + extension);
    if (extension_end64 > size || extension_end64 < extension + 12)
        pf_fatal("clip %s has a truncated CLPI extension table", clip_id);
    size_t extension_end = (size_t)extension_end64;
    unsigned count = data[extension + 11];
    if (count > (extension_end - extension - 12) / 12)
        pf_fatal("clip %s has a truncated CLPI extension entry", clip_id);

    int found = 0;
    for (unsigned i = 0; i < count; i++) {
        size_t entry = extension + 12 + 12u * i;
        if (grow_be16(data + entry) != 2 ||
            grow_be16(data + entry + 2) != 6)
            continue;

        uint32_t address = grow_be32(data + entry + 4);
        uint32_t length = grow_be32(data + entry + 8);
        if (address > extension_end - extension ||
            length > extension_end - extension - address)
            pf_fatal("clip %s has an invalid CPI_SS extent", clip_id);
        size_t cpi = extension + address;
        if (length < 6 || grow_be32(data + cpi) > length - 4)
            pf_fatal("clip %s has a truncated CPI_SS table", clip_id);
        size_t cpi_end = cpi + 4 + grow_be32(data + cpi);
        size_t ep_map = cpi + 6;
        if (ep_map + 2 > cpi_end)
            pf_fatal("clip %s has a truncated CPI_SS entry map", clip_id);

        unsigned streams = data[ep_map + 1];
        if (streams > (cpi_end - ep_map - 2) / 12)
            pf_fatal("clip %s has a truncated CPI_SS stream list", clip_id);
        for (unsigned k = 0; k < streams; k++) {
            size_t stream = ep_map + 2 + 12u * k;
            uint16_t stream_pid = grow_be16(data + stream);
            uint32_t type_and_count = grow_be32(data + stream + 2);
            unsigned stream_type = (type_and_count >> 18) & 0x0f;
            unsigned coarse_count = (type_and_count >> 2) & 0xffff;
            uint32_t fine_count = grow_be24(data + stream + 5) & 0x3ffff;
            uint32_t start = grow_be32(data + stream + 8);

            if (stream_pid != pid || stream_type != 1)
                continue;
            if (!coarse_count && !fine_count)
                continue;
            if (!coarse_count || !fine_count)
                pf_fatal("clip %s has an incomplete CPI_SS video map",
                         clip_id);
            if (found)
                pf_fatal("clip %s has duplicate CPI_SS maps for PID 0x%04x",
                         clip_id, pid);
            found = 1;
            if (start > cpi_end - ep_map || ep_map + start > cpi_end - 4)
                pf_fatal("clip %s has an invalid CPI_SS map address", clip_id);

            size_t one = ep_map + start;
            uint32_t fine_start = grow_be32(data + one);
            uint64_t coarse_end = (uint64_t)one + 4 +
                                  (uint64_t)coarse_count * 8;
            uint64_t fine_end = (uint64_t)one + fine_start +
                                (uint64_t)fine_count * 4;
            if (fine_start < 4 + (uint64_t)coarse_count * 8 ||
                coarse_end > cpi_end || fine_end > cpi_end)
                pf_fatal("clip %s has an invalid CPI_SS video map", clip_id);
            if (!update) {
                map->entries = (CpiSsEntry *)xrealloc(
                    NULL, (size_t)fine_count * sizeof(*map->entries));
                map->count = fine_count;
                map->pid = pid;
                map->old_coarse_count = coarse_count;
                map->old_fine_start = fine_start;
            } else if (fine_count != map->count ||
                       coarse_count != map->old_coarse_count ||
                       fine_start != map->old_fine_start) {
                pf_fatal("clip %s CPI_SS entry count changed in its backup",
                         clip_id);
            }

            CpiSsCoarse *new_coarse = NULL;
            size_t new_coarse_count = 0;
            uint32_t *new_fine = NULL;
            if (update)
                new_fine = (uint32_t *)xrealloc(
                    NULL, (size_t)fine_count * sizeof(*new_fine));

            unsigned coarse = 0;
            uint32_t previous_ref = 0;
            for (unsigned c = 0; c < coarse_count; c++) {
                size_t coarse_pos = one + 4 + 8u * c;
                uint32_t info = grow_be32(data + coarse_pos);
                uint32_t ref = info >> 14;
                if (ref >= fine_count ||
                    (c == 0 ? ref != 0 : ref <= previous_ref))
                    pf_fatal("clip %s has an invalid CPI_SS coarse reference",
                             clip_id);
                previous_ref = ref;
            }

            for (uint32_t f = 0; f < fine_count; f++) {
                while (coarse + 1 < coarse_count &&
                       (grow_be32(data + one + 4 + 8u * (coarse + 1)) >> 14)
                           <= f)
                    coarse++;
                size_t coarse_pos = one + 4 + 8u * coarse;
                uint32_t coarse_info = grow_be32(data + coarse_pos);
                uint32_t coarse_spn = grow_be32(data + coarse_pos + 4);
                uint32_t fine_pos = one + fine_start + 4u * f;
                uint32_t fine_value = grow_be32(data + fine_pos);
                uint32_t source_packet = (coarse_spn & ~0x1ffffu) +
                                         (fine_value & 0x1ffffu);
                uint32_t fine_pts = (fine_value >> 17) & 0x7ffu;
                uint32_t pts_coarse =
                    (coarse_info & 0x3ffeu) + (fine_pts >> 10);

                if (!update) {
                    if (f && source_packet < map->entries[f - 1].source_packet)
                        pf_fatal("clip %s has unordered CPI_SS packet indexes",
                                 clip_id);
                    map->entries[f].source_packet = source_packet;
                    map->entries[f].pts_coarse = pts_coarse;
                } else {
                    if (source_packet != map->entries[f].source_packet)
                        pf_fatal("clip %s CPI_SS packet indexes differ from "
                                 "their backup", clip_id);
                    uint32_t output_packet = map->entries[f].output_packet;
                    uint32_t spn_coarse = output_packet & 0xfffe0000u;
                    new_fine[f] = (fine_value & ~0x1ffffu) |
                                  (output_packet & 0x1ffffu);

                    if (!new_coarse_count ||
                        new_coarse[new_coarse_count - 1].pts != pts_coarse ||
                        (new_coarse[new_coarse_count - 1].packet &
                         0xfffe0000u) != spn_coarse) {
                        new_coarse = (CpiSsCoarse *)xrealloc(
                            new_coarse,
                            (new_coarse_count + 1) * sizeof(*new_coarse));
                        new_coarse[new_coarse_count++] = (CpiSsCoarse){
                            f, pts_coarse, output_packet
                        };
                    }
                }
            }

            if (update) {
                if (new_coarse_count > 0xffff)
                    pf_fatal("clip %s requires too many CPI_SS coarse entries",
                             clip_id);
                size_t old_body_len = fine_start + (size_t)fine_count * 4;
                size_t new_fine_start = 4 + new_coarse_count * 8;
                size_t new_body_len = new_fine_start +
                                      (size_t)fine_count * 4;
                size_t old_body_end = one + old_body_len;
                size_t delta = new_body_len > old_body_len
                                   ? new_body_len - old_body_len
                                   : 0;
                if (delta) {
                    if (delta > SIZE_MAX - size)
                        pf_fatal("clip %s CPI_SS table is too large", clip_id);
                    data = (uint8_t *)xrealloc(data, size + delta);
                    memmove(data + old_body_end + delta,
                            data + old_body_end, size - old_body_end);
                    *data_ptr = data;
                    *size_ptr = size + delta;
                    size += delta;
                    extension_end += delta;
                    cpi_end += delta;
                    grow_put_be32(data + extension,
                                  grow_be32(data + extension) +
                                  (uint32_t)delta);
                    grow_put_be32(data + cpi, grow_be32(data + cpi) +
                                  (uint32_t)delta);
                    grow_put_be32(data + entry + 8, length +
                                  (uint32_t)delta);

                    uint32_t shifted_from = (uint32_t)(old_body_end -
                                                       extension);
                    for (unsigned e = 0; e < count; e++) {
                        size_t other = extension + 12 + 12u * e;
                        uint32_t place = grow_be32(data + other + 4);
                        if (other != entry && place >= shifted_from)
                            grow_put_be32(data + other + 4,
                                          place + (uint32_t)delta);
                    }
                    for (unsigned s = 0; s < streams; s++) {
                        size_t other = ep_map + 2 + 12u * s;
                        if (other == stream)
                            continue;
                        uint32_t other_start = grow_be32(data + other + 8);
                        if (other_start >= start + old_body_len)
                            grow_put_be32(data + other + 8,
                                          other_start + (uint32_t)delta);
                    }
                }

                uint32_t new_type_and_count =
                    (type_and_count & ~0x0003fffcu) |
                    ((uint32_t)new_coarse_count << 2);
                grow_put_be32(data + stream + 2, new_type_and_count);
                grow_put_be32(data + one, (uint32_t)new_fine_start);
                for (size_t c = 0; c < new_coarse_count; c++) {
                    size_t coarse_pos = one + 4 + c * 8;
                    grow_put_be32(data + coarse_pos,
                                  (new_coarse[c].fine_ref << 14) |
                                  (new_coarse[c].pts & 0x3fffu));
                    grow_put_be32(data + coarse_pos + 4,
                                  new_coarse[c].packet);
                }
                for (uint32_t f = 0; f < fine_count; f++)
                    grow_put_be32(data + one + new_fine_start + 4u * f,
                                  new_fine[f]);
                free(new_fine);
                free(new_coarse);
            }
        }
    }

    *data_ptr = data;
    *size_ptr = size;
    if (update && map->count && !found)
        pf_fatal("clip %s has no CPI_SS video map for PID 0x%04x",
                 clip_id, pid);
    return found;
}

static void cpi_ss_map_load(Iso *iso, UdfNode *node, uint16_t pid,
                            CpiSsMap *map, const char *clip_id)
{
    uint64_t size = udf_node_size(node);
    if (size > SIZE_MAX)
        pf_fatal("CLPI for clip %s is too large to read", clip_id);
    uint8_t *data = (uint8_t *)xmalloc((size_t)size);
    if (udf_node_read(iso->udf, node, 0, data, (size_t)size) != 0)
        pf_fatal("cannot read CLPI for clip %s", clip_id);
    size_t data_size = (size_t)size;
    cpi_ss_process(&data, &data_size, pid, map, 0, clip_id);
    free(data);
}

static void cpi_ss_map_position(uint64_t input_packet, uint64_t output_packet,
                                void *ctx)
{
    CpiSsMap *map = (CpiSsMap *)ctx;
    if (output_packet > UINT32_MAX)
        pf_fatal("rebuilt dependent clip exceeds the CPI_SS packet range");

    while (map->next < map->count &&
           map->entries[map->next].source_packet < input_packet)
        pf_fatal("CPI_SS entry point at packet %u is not a dependent PES start",
                 map->entries[map->next].source_packet);
    while (map->next < map->count &&
           map->entries[map->next].source_packet == input_packet) {
        map->entries[map->next].output_packet = (uint32_t)output_packet;
        map->next++;
    }
}

static void cpi_ss_map_patch(Iso *iso, UdfNode *node, uint16_t pid,
                             CpiSsMap *map, const char *clip_id,
                             uint64_t reserved_off,
                             uint64_t reserved_bytes, const char *what)
{
    if (!map->count)
        return;
    uint64_t size = udf_node_size(node);
    if (size > SIZE_MAX)
        pf_fatal("CLPI for clip %s is too large to read", clip_id);
    uint8_t *data = (uint8_t *)xmalloc((size_t)size);
    if (udf_node_read(iso->udf, node, 0, data, (size_t)size) != 0)
        pf_fatal("cannot read %s", what);
    size_t data_size = (size_t)size;
    if (!cpi_ss_process(&data, &data_size, pid, map, 1, clip_id))
        pf_fatal("clip %s has no CPI_SS map for PID 0x%04x", clip_id, pid);
    node_write_resized(iso, node, data, data_size, reserved_off,
                       reserved_bytes, what);
    free(data);
}

static void cpi_ss_map_free(CpiSsMap *map)
{
    free(map->entries);
    memset(map, 0, sizeof(*map));
}

static uint64_t cpi_ss_map_growth(const CpiSsMap *map)
{
    uint32_t previous_pts = 0;
    uint32_t previous_spn = 0;
    size_t coarse_count = 0;

    for (size_t i = 0; i < map->count; i++) {
        uint32_t spn = map->entries[i].output_packet & 0xfffe0000u;
        if (!coarse_count || map->entries[i].pts_coarse != previous_pts ||
            spn != previous_spn)
            coarse_count++;
        previous_pts = map->entries[i].pts_coarse;
        previous_spn = spn;
    }

    size_t new_fine_start = 4 + coarse_count * 8;
    return new_fine_start > map->old_fine_start
               ? new_fine_start - map->old_fine_start
               : 0;
}

static uint64_t cpi_ss_file_reserve(UdfNode *node, uint64_t growth)
{
    if (!growth)
        return 0;
    uint64_t capacity = 0;
    size_t count = 0;
    const PfExtent *ext = udf_node_extents(node, &count);
    for (size_t i = 0; i < count; i++)
        capacity += ext[i].len;
    uint64_t new_size = udf_node_size(node) + growth;
    if (new_size <= capacity)
        return 0;
    return ((new_size + PF_SECTOR_SIZE - 1) / PF_SECTOR_SIZE) *
           PF_SECTOR_SIZE;
}

/* Read the existing chunk table.  It is usable for an in-place rebuild only
 * when it is complete and covers the whole stream. */
static uint32_t *clip_chunk_lengths(const BdmvClip *dep, uint64_t *total,
                                    size_t *out_count)
{
    size_t n = bdmv_clip_chunk_count(dep);
    uint64_t sum = 0;

    *total = 0;
    *out_count = 0;
    if (!dep || !n || !dep->source_packets)
        return NULL;

    uint32_t *len = (uint32_t *)xrealloc(NULL, n * sizeof(*len));
    for (size_t i = 0; i < n; i++) {
        uint32_t v = 0;
        if (!bdmv_clip_chunk_packets(dep, i, &v) || v == 0 || v % 32) {
            free(len);
            return NULL;
        }
        len[i] = v;
        sum += v;
    }
    if (sum != dep->source_packets) {
        free(len);
        return NULL;
    }
    *total = sum;
    *out_count = n;
    return len;
}

/* Copy the physical ranges backing [off, off+len) into an extent list whose
 * logical offsets start at 'logical'. */
static int extent_range(const PfExtent *ext, size_t n, uint64_t off,
                        uint64_t len, uint64_t logical, PfExtent **out,
                        size_t *count, size_t *cap)
{
    uint64_t end = off + len, done = 0;

    if (end < off)
        return -1;
    for (size_t i = 0; i < n && done < len; i++) {
        uint64_t begin = ext[i].logical;
        uint64_t stop = begin + ext[i].len;
        uint64_t first, last;

        if (stop <= off || begin >= end)
            continue;
        if (ext[i].phys == UINT64_MAX)
            return -1;
        first = off > begin ? off : begin;
        last = end < stop ? end : stop;
        if (*count == *cap) {
            *cap = *cap ? *cap * 2 : 16;
            *out = (PfExtent *)xrealloc(*out, *cap * sizeof(**out));
        }
        (*out)[*count].logical = logical + (first - off);
        (*out)[*count].phys = ext[i].phys + (first - begin);
        (*out)[*count].len = last - first;
        (*count)++;
        done += last - first;
    }
    return done == len ? 0 : -1;
}

/* Write rebuilt stream data through its destination extents.  Sectors inside
 * the original image are compared first, so the undo journal records only
 * sectors that really change.  Freshly appended sectors need no comparison. */
static int write_changed(PfFile *dst, uint64_t off, const uint8_t *buf,
                         size_t len, uint8_t *old, size_t oldcap)
{
    PfImage *img = dst->img;
    uint64_t original = pf_image_original_size(img);
    uint64_t pos = off;
    size_t left = len;

    while (left) {
        uint64_t phys = 0, avail = 0;

        if (!pf_file_map(dst, pos, left, &phys, &avail) && avail == 0)
            return -1;
        size_t n = left < avail ? left : avail;
        if (n > oldcap)
            n = oldcap;
        if (phys < original) {
            if (phys + n > original)
                n = (size_t)(original - phys);
            if (pf_image_read(img, phys, old, n) != 0)
                return -1;
            for (size_t s = 0; s < n; s += PF_SECTOR_SIZE) {
                size_t m = n - s < PF_SECTOR_SIZE ? n - s : PF_SECTOR_SIZE;
                if (memcmp(old + s, buf + s, m) == 0)
                    continue;
                int whole = m == PF_SECTOR_SIZE &&
                            (phys + s) % PF_SECTOR_SIZE == 0;
                if ((whole ? pf_image_replace_sector(img, phys + s, buf + s,
                                                     old + s)
                           : pf_image_write(img, phys + s, buf + s, m)) != 0)
                    return -1;
            }
        } else if (pf_image_write(img, phys, buf, n) != 0) {
            return -1;
        }
        buf += n;
        pos += n;
        left -= n;
    }
    return 0;
}

/* Write a clip's source-packet count and chunk starts to the primary CLPI and
 * its backup copy. */
static void patch_clip_tables(Iso *iso, UdfNode *node, BdmvClip *clip,
                              uint32_t total_packets,
                              const uint32_t *chunk_len, size_t nchunks,
                              uint16_t pid, CpiSsMap *cpi_map,
                              uint64_t cpi_reserved_off,
                              uint64_t cpi_reserved_bytes,
                              const char *what)
{
    uint8_t count[4];
    grow_put_be32(count, total_packets);
    node_write(iso, node, clip->source_packets_offset, count, 4, what);

    uint8_t *starts = (uint8_t *)xrealloc(NULL, nchunks * 4);
    uint32_t start = clip->nextent_start ? clip->extent_start[0] : 0;
    for (size_t i = 0; i < nchunks; i++) {
        grow_put_be32(starts + 4 * i, start);
        start += chunk_len[i];
    }
    node_write(iso, node, clip->extent_start_offset, starts, nchunks * 4,
               what);
    free(starts);

    cpi_ss_map_patch(iso, node, pid, cpi_map, clip->id, cpi_reserved_off,
                     cpi_reserved_bytes, what);
}

/* True when a play item uses one of the dependent clips of 'grown'. */
static int item_uses_clips(const BdmvPlayItem *item, const BdmvPlaylist *grown)
{
    for (size_t c = 0; c < grown->nclips; c++)
        if (grown->clips[c].dependent_m2ts &&
            strcmp(item->dependent_clip, grown->clips[c].dependent) == 0)
            return 1;
    return 0;
}

/* Raise the plane count of a playlist.  With 'grown' set, only play items that
 * share a dependent clip with that playlist are changed.  Returns the number
 * of changed fields. */
static size_t patch_plane_fields(Iso *iso, BdmvPlaylist *p, int planes,
                                 const BdmvPlaylist *grown)
{
    size_t changed = 0;
    size_t n = p->nplane_count_offsets;
    if (!n)
        return 0;
    if (p->mpls_backup &&
        udf_node_size(p->mpls_backup) != udf_node_size(p->mpls))
        pf_fatal("backup playlist for %s has a different size", p->id);

    for (size_t i = 0; i < n; i++) {
        size_t off = p->plane_count_offsets[i];
        if (grown &&
            !item_uses_clips(&p->items[p->plane_count_items[i]], grown))
            continue;
        changed++;
        uint8_t old[2] = { 0, 0 };

        size_t nextents = 0;
        const PfExtent *ext = udf_node_extents(p->mpls, &nextents);
        PfFile f;
        pf_file_set(&f, iso->img, (PfExtent *)ext, (int)nextents,
                    udf_node_size(p->mpls));
        if (pf_file_read(&f, off, old, 2) != 0)
            pf_fatal("cannot read playlist %s plane count", p->id);

        uint16_t v = (uint16_t)((((uint16_t)old[0] << 8) | old[1]) &
                                ~(uint16_t)0x3f);
        v = (uint16_t)(v | (uint16_t)(planes & 0x3f));
        uint8_t nv[2] = { (uint8_t)(v >> 8), (uint8_t)v };
        node_write(iso, p->mpls, off, nv, 2, "playlist plane count");
        if (p->mpls_backup)
            node_write(iso, p->mpls_backup, off, nv, 2,
                       "backup playlist plane count");
    }
    return changed;
}

/* A clip can belong to several playlists.  After its planes changed, every
 * other playlist that plays it must describe the same plane count. */
static void patch_sharing_playlists(Iso *iso, const BdmvPlaylist *grown,
                                    int planes)
{
    for (size_t i = 0; i < bdmv_playlist_count(iso->bdmv); i++) {
        BdmvPlaylist *p = bdmv_playlist_at(iso->bdmv, i);
        if (p == grown || !patch_plane_fields(iso, p, planes, grown))
            continue;
        if (p->plane_count < planes)
            p->plane_count = planes;
        say("Playlist %s shares a clip; its plane count is now %d\n",
               p->id, planes);
    }
}

/* ── OFMD insertion ────────────────────────────────────────────────── */

/* One OFMD frame-count sequence derived from the base view.  gops holds the
 * frame count of every message after splitting at the 127-frame limit, and
 * starts holds the dependent-view frame index where each message begins. */
typedef struct {
    long long *gops;
    long long *starts;
    int        n;
    long long  total;
} GopPlan;

typedef struct { const uint8_t *p; size_t bits; } GopBits;

static int gop_bit(GopBits *b)
{
    int v = (b->p[b->bits >> 3] >> (7 - (b->bits & 7))) & 1;
    b->bits++;
    return v;
}

static uint32_t gop_ue(GopBits *b, size_t maxbits)
{
    int z = 0;
    while (z < 32 && b->bits < maxbits && !gop_bit(b))
        z++;
    uint32_t v = (z >= 32) ? 0u : ((1u << z) - 1u);
    for (int i = 0; i < z && b->bits < maxbits; i++)
        v += (uint32_t)gop_bit(b) << (z - 1 - i);
    return v;
}

/* Return first_mb_in_slice of a VCL NAL, or -1 if the header cannot be read. */
static int gop_first_mb(const uint8_t *nal, size_t len, uint32_t *out)
{
    if (len < 2)
        return -1;
    size_t rlen = 0;
    uint8_t *rbsp = ebsp_to_rbsp(nal + 1, len - 1, &rlen);
    if (rlen == 0) {
        free(rbsp);
        return -1;
    }
    GopBits b = { rbsp, 0 };
    *out = gop_ue(&b, rlen * 8);
    free(rbsp);
    return 0;
}

static void gop_plan_free(GopPlan *p)
{
    free(p->gops);
    free(p->starts);
    memset(p, 0, sizeof(*p));
}

/* Count base-view pictures in decode order and split the IDR-delimited groups
 * into OFMD messages of at most MAX_OFFSET frames. */
static void base_view_gops(const Iso *iso, const BdmvClipPair *pair,
                           GopPlan *plan)
{
    memset(plan, 0, sizeof(*plan));

    BdmvClip *clip = bdmv_find_clip(iso->bdmv, pair->base);
    if (!clip || !pair->base_m2ts)
        pf_fatal("playlist has no base clip for OFMD insertion");

    uint16_t pid = pick_video_pid(clip->mvc_streams, clip->nmvc_streams);
    if (!pid)
        pid = pick_video_pid(clip->streams, clip->nstreams);
    if (!pid)
        pf_fatal("base clip %s has no video stream for OFMD insertion",
                 pair->base);

    size_t nextents = 0;
    const PfExtent *ext = udf_node_extents(pair->base_m2ts, &nextents);
    uint64_t size = udf_node_size(pair->base_m2ts);
    M2ts *m = m2ts_open(iso->img, ext, nextents, size);
    if (!m || m2ts_set_pid(m, pid) != 0) {
        m2ts_close(m);
        pf_fatal("cannot start scanning base clip %s", pair->base);
    }

    long long frame_idx = 0;
    long long *idr = NULL;
    int nidr = 0, cap = 0;

    PfProgress pr;
    pf_progress_start(&pr, "Scanning base view", (long long)size);

    M2tsNal nal;
    int r;
    while ((r = m2ts_next_nal(m, &nal)) == 1) {
        if (nal.stream_offset != UINT64_MAX)
            pf_progress_tick(&pr, (long long)(nal.stream_offset + nal.len));
        if (nal.nal_type != NAL_SLICE && nal.nal_type != NAL_IDR)
            continue;

        uint32_t first_mb = 0;
        if (gop_first_mb(nal.data, nal.len, &first_mb) != 0 || first_mb != 0)
            continue;
        if (nal.nal_type == NAL_IDR) {
            if (nidr == cap) {
                cap = cap ? cap * 2 : 256;
                idr = (long long *)xrealloc(idr,
                                            sizeof(*idr) * (size_t)cap);
            }
            idr[nidr++] = frame_idx;
        }
        frame_idx++;
    }
    pf_progress_end(&pr);

    if (r < 0) {
        const char *why = m2ts_error(m);
        m2ts_close(m);
        free(idr);
        pf_fatal("cannot scan base clip %s: %s", pair->base,
                 why ? why : "stream read failed");
    }
    m2ts_close(m);

    if (nidr == 0 || idr[0] != 0) {
        free(idr);
        pf_fatal("base clip %s has no IDR at its first frame", pair->base);
    }

    size_t total_msgs = 0;
    for (int i = 0; i < nidr; i++) {
        long long end = (i + 1 < nidr) ? idr[i + 1] : frame_idx;
        long long gl = end - idr[i];
        if (gl <= 0)
            continue;
        if (gl > MAX_OFFSET)
            pf_fatal("base clip %s has %lld frames between two entry points; "
                     "a plane message holds at most %d", pair->base, gl,
                     MAX_OFFSET);
        total_msgs += (size_t)((gl + MAX_OFFSET - 1) / MAX_OFFSET);
    }
    if (total_msgs == 0) {
        free(idr);
        pf_fatal("base clip %s has no pictures for OFMD insertion",
                 pair->base);
    }

    plan->gops = (long long *)xrealloc(NULL,
                                       total_msgs * sizeof(*plan->gops));
    plan->starts = (long long *)xrealloc(NULL,
                                         total_msgs * sizeof(*plan->starts));

    int n = 0;
    long long cum = 0;
    for (int i = 0; i < nidr; i++) {
        long long end = (i + 1 < nidr) ? idr[i + 1] : frame_idx;
        long long gl = end - idr[i];

        while (gl > MAX_OFFSET) {
            plan->gops[n] = MAX_OFFSET;
            plan->starts[n] = cum;
            cum += MAX_OFFSET;
            n++;
            gl -= MAX_OFFSET;
        }
        if (gl > 0) {
            plan->gops[n] = gl;
            plan->starts[n] = cum;
            cum += gl;
            n++;
        }
    }
    free(idr);

    plan->n = n;
    plan->total = cum;
}

typedef struct {
    int              new_planes;
    int              rate;          /* frame rate code of the video */
    const GopPlan   *plan;
    const uint8_t   *sc;
    PlaneSource    **sources;
    int              gop_idx;
    long long        marker_idx;
    int              pending;
    long long        pending_frames;
    int              pending_has_pts;
    uint64_t         pending_pts;
    int              sei_hdr;
    long long        inserted;
    long long        markers;
    size_t           depth_bytes;
} InsertCtx;

static uint8_t *insert_ofmd_nal(InsertCtx *c, long long frames,
                                uint64_t pts, size_t *out_len)
{
    size_t body = (size_t)c->new_planes * (size_t)frames;
    uint8_t *pd = (uint8_t *)xrealloc(NULL, body);
    for (int plane = 0; plane < c->new_planes; plane++) {
        PlaneSource *source = c->sources ? c->sources[plane] : NULL;
        size_t start = (size_t)plane * (size_t)frames;
        for (long long frame = 0; frame < frames; frame++) {
            uint8_t value = source ? src_next(source) : 0x80;
            pd[start + (size_t)frame] = value;
            if (value != 0x80)
                c->depth_bytes++;
        }
    }

    size_t blen = 0;
    uint8_t *blk = build_ofmd_block(c->new_planes, (int)frames, c->rate,
                                    pts, pd,
                                    body, &blen);
    free(pd);

    size_t slen = 0;
    uint8_t hdr = c->sei_hdr ? (uint8_t)c->sei_hdr : (uint8_t)NAL_SEI;
    uint8_t *sei = build_ofmd_sei_nal(blk, blen, hdr, &slen);
    free(blk);
    *out_len = slen;
    return sei;
}

static void insert_emit(InsertCtx *c, uint8_t **dst, size_t *dlen,
                        size_t *dcap, int has_fallback_pts,
                        uint64_t fallback_pts)
{
    uint64_t pts;
    if (c->pending_has_pts)
        pts = c->pending_pts;
    else if (has_fallback_pts)
        pts = fallback_pts;
    else
        pf_fatal("cannot insert OFMD without a video PES PTS");

    size_t slen = 0;
    uint8_t *sei = insert_ofmd_nal(c, c->pending_frames, pts, &slen);

    grow_put(dst, dlen, dcap, c->sc, 4);
    grow_put(dst, dlen, dcap, sei, slen);
    free(sei);

    c->pending = 0;
    c->pending_has_pts = 0;
    c->inserted++;
    c->gop_idx++;
}

/* True when a SEI unit starts with a buffering-period message, on its own or
 * inside MVC scalable nesting.  That message must stay first in its access
 * unit, so nothing may be inserted before it. */
static int starts_buffering_period(const uint8_t *nal, size_t n)
{
    size_t len = 0;
    uint8_t *r = ebsp_to_rbsp(nal + 1, n > 65 ? 64 : n - 1, &len);
    int type = len ? r[0] : -1;

    if (type == 0x25) {
        size_t bit, i = 1;
        while (i < len && r[i] == 0xff)
            i++;
        bit = (i + 1) * 8;                  /* after the payload size */
#define BIT(b) ((b) / 8 < len ? (r[(b) / 8] >> (7 - (b) % 8)) & 1 : 0)
        int operation_point = BIT(bit), all_views = 0;
        bit++;
        if (!operation_point)
            all_views = BIT(bit), bit++;
        if (!all_views) {
            /* Exp-Golomb view count, then 10 bits for each view */
            unsigned zeros = 0;
            size_t views = 1;
            while (zeros < 10 && !BIT(bit))
                zeros++, bit++;
            bit++;
            for (unsigned k = 0; k < zeros; k++, bit++)
                views = views * 2 + (size_t)BIT(bit);
            bit += views * 10 + (operation_point ? 3 : 0);
        }
#undef BIT
        i = (bit + 7) / 8;
        type = i < len ? r[i] : -1;
    }
    free(r);
    return type == 0;
}

/* Insert the OFMD SEI into every GOP-start access unit, placed as
 * tsMuxer does: after the buffering-period SEI, before any other SEI and the
 * first VCL NAL.
 * The helper state persists across PES units so an access unit split over two
 * PES units still receives its message. */
static int insert_transform(const PfTsPes *pes, uint8_t **out,
                            size_t *out_len, void *vctx)
{
    InsertCtx *c = (InsertCtx *)vctx;
    const uint8_t *p = pes->elementary;
    size_t n = pes->elementary_len;
    uint8_t *dst = NULL;
    size_t dlen = 0, dcap = 0;
    size_t pos = 0;
    int changed = 0;

    if (n == 0)
        return 0;

    while (pos + 3 <= n) {
        size_t sc = 0, nsc = 0;
        size_t scpos = scan_start_code(p, n, pos, &sc);
        if (scpos == (size_t)-1) {
            grow_put(&dst, &dlen, &dcap, p + pos, n - pos);
            break;
        }
        if (scpos > pos)
            grow_put(&dst, &dlen, &dcap, p + pos, scpos - pos);

        size_t ns = scpos + sc;
        size_t next = scan_start_code(p, n, ns, &nsc);
        size_t ne = next == (size_t)-1 ? n : next;
        int type = ns < ne ? (p[ns] & 0x1f) : -1;

        if (type == NAL_SEI && !c->sei_hdr && ne > ns)
            c->sei_hdr = p[ns];

        if (type == NAL_TYPE24) {
            if (c->pending)
                pf_fatal("GOP-start access unit has no video slice for OFMD insertion");
            long long idx = c->marker_idx++;
            c->markers++;
            if (c->gop_idx < c->plan->n &&
                idx == c->plan->starts[c->gop_idx]) {
                c->pending = 1;
                c->pending_frames = c->plan->gops[c->gop_idx];
                c->pending_has_pts = pes->has_pts;
                c->pending_pts = pes->pts;
            }
        } else if (c->pending &&
                   (pf_is_video_slice(type) ||
                    (type == NAL_SEI &&
                     !starts_buffering_period(p + ns, ne - ns)))) {
            size_t at = dlen;
            insert_emit(c, &dst, &dlen, &dcap, pes->has_pts, pes->pts);
            mark_priority(pes, at, dlen - at);
            changed = 1;
        }

        grow_put(&dst, &dlen, &dcap, p + scpos, sc);
        grow_put(&dst, &dlen, &dcap, p + ns, ne - ns);
        pos = ne;
    }

    if (!changed) {
        free(dst);
        return 0;
    }
    *out = dst;
    *out_len = dlen;
    return 1;
}

static void insert_validate(const InsertCtx *c, const char *clip)
{
    if (c->pending)
        pf_fatal("GOP-start access unit has no video slice for OFMD insertion");
    if (c->markers != c->plan->total)
        pf_fatal("dependent clip %s has %lld frame marker(s) but the "
                 "base view has %lld", clip, c->markers, c->plan->total);
    if (c->inserted != c->plan->n)
        pf_fatal("inserted %lld of %d OFMD message(s) in clip %s",
                 c->inserted, c->plan->n, clip);
}

static int video_rate(const BdmvStream *v, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (v[i].category == BDMV_STREAM_VIDEO && rate_ticks(v[i].frame_rate))
            return v[i].frame_rate;
    return 0;
}

/* Frame rate code of a 3D clip from its clip information, or 0. */
static int clip_frame_rate(const Iso *iso, const BdmvClipPair *pair)
{
    const char *ids[2] = {pair->dependent, pair->base};
    for (int i = 0; i < 2; i++) {
        BdmvClip *c = ids[i][0] ? bdmv_find_clip(iso->bdmv, ids[i]) : NULL;
        int rate = c ? video_rate(c->mvc_streams, c->nmvc_streams) : 0;
        if (c && !rate)
            rate = video_rate(c->streams, c->nstreams);
        if (rate)
            return rate;
    }
    return 0;
}

static void repacketize_clip(Iso *iso, const BdmvClipPair *pair,
                             int old_planes, int new_planes,
                             const GopPlan *insert, PlaneSource **sources,
                             size_t *depth_bytes, FILE *tmp,
                             CpiSsMap *cpi_map, const PfTsChunks *chunks,
                             PfTsStats *stats)
{
    size_t nextents = 0;
    const PfExtent *ext = udf_node_extents(pair->dependent_m2ts, &nextents);
    uint64_t size = udf_node_size(pair->dependent_m2ts);
    uint16_t pid = dependent_pid(iso->bdmv, pair);
    GrowCtx grow;
    InsertCtx ins;
    void *ctx;
    PfTsTransform transform;

    if (insert) {
        memset(&ins, 0, sizeof(ins));
        ins.new_planes = new_planes;
        ins.rate = clip_frame_rate(iso, pair);
        if (!ins.rate)
            pf_fatal("clip %s does not tell its frame rate", pair->dependent);
        ins.plan = insert;
        ins.sources = sources;
        ins.sc = (const uint8_t *)"\x00\x00\x00\x01";
        ctx = &ins;
        transform = insert_transform;
    } else {
        memset(&grow, 0, sizeof(grow));
        grow.old_planes = old_planes;
        grow.new_planes = new_planes;
        ctx = &grow;
        transform = grow_transform;
    }

    memset(stats, 0, sizeof(*stats));
    char err[256];

    PfProgress pr;
    pf_progress_start(&pr, "Rebuilding", (long long)size);
    int rc = pf_ts_repacketize(iso->img, ext, nextents, size, pid, tmp,
                               transform, ctx,
                               cpi_map->count ? cpi_ss_map_position : NULL,
                               cpi_map, chunks, stats, err,
                               sizeof(err));
    pf_progress_end(&pr);
    if (rc != 0) {
        pf_fatal("cannot rebuild dependent clip %s: %s", pair->dependent,
                 err[0] ? err : "stream write failed");
    }
    if (cpi_map->next != cpi_map->count)
        pf_fatal("mapped %zu of %zu CPI_SS entry points for clip %s",
                 cpi_map->next, cpi_map->count, pair->dependent);
    if (insert)
        insert_validate(&ins, pair->dependent);
    if (insert && depth_bytes)
        *depth_bytes += ins.depth_bytes;
}

#define LAG_UNKNOWN INT64_MIN

/* Time of the first video frame that starts inside [start, end) of a clip. */
static int first_frame_time(M2ts *m, uint64_t start, uint64_t end,
                            uint64_t *time)
{
    M2tsNal nal;
    int r;
    if (m2ts_seek(m, start * PF_TS_SRC_PACKET) != 0)
        return 0;
    while ((r = m2ts_next_nal(m, &nal)) == 1) {
        if (nal.stream_offset >= end * PF_TS_SRC_PACKET)
            return 0;
        if (nal.has_pts) {
            *time = nal.pts;
            return 1;
        }
    }
    if (r < 0)
        pf_fatal("cannot read the start of a video chunk");
    return 0;
}

/* For every pair of interleaved chunks, how much later (90 kHz) the base
 * chunk starts than the dependent chunk: 0 when both start at the same frame,
 * positive when the 3D data comes too late.  NULL without chunk tables. */
static int64_t *chunk_lags(const Iso *iso, const BdmvClipPair *pair,
                           size_t *count)
{
    *count = 0;
    BdmvClip *dep = bdmv_find_clip(iso->bdmv, pair->dependent);
    BdmvClip *base = bdmv_find_clip(iso->bdmv, pair->base);
    if (!dep || !base || !pair->base_m2ts || !pair->dependent_m2ts)
        return NULL;
    size_t nd = bdmv_clip_chunk_count(dep), nb = bdmv_clip_chunk_count(base);
    size_t n = nd < nb ? nd : nb;
    uint16_t pid = pick_video_pid(base->mvc_streams, base->nmvc_streams);
    if (!pid)
        pid = pick_video_pid(base->streams, base->nstreams);
    if (!n || !pid)
        return NULL;

    size_t nextents = 0;
    const PfExtent *ext = udf_node_extents(pair->base_m2ts, &nextents);
    M2ts *b = m2ts_open(iso->img, ext, nextents,
                        udf_node_size(pair->base_m2ts));
    if (!b || m2ts_set_pid(b, pid) != 0)
        pf_fatal("cannot read base clip %s", pair->base);
    M2ts *d = open_dependent(iso, pair, dependent_pid(iso->bdmv, pair));
    m2ts_set_window(b, ENTRY_WINDOW / 4);
    m2ts_set_window(d, ENTRY_WINDOW / 4);

    int64_t *lag = (int64_t *)xmalloc(n * sizeof(*lag));
    uint64_t at_b = 0, at_d = 0;
    for (size_t i = 0; i < n; i++) {
        uint32_t len_b = 0, len_d = 0;
        uint64_t tb = 0, td = 0;
        lag[i] = LAG_UNKNOWN;
        if (!bdmv_clip_chunk_packets(base, i, &len_b) ||
            !bdmv_clip_chunk_packets(dep, i, &len_d))
            break;
        if (first_frame_time(b, at_b, at_b + len_b, &tb) &&
            first_frame_time(d, at_d, at_d + len_d, &td)) {
            lag[i] = (int64_t)((tb - td) & ((UINT64_C(1) << 33) - 1));
            if (lag[i] >= INT64_C(1) << 32)
                lag[i] -= INT64_C(1) << 33;
        }
        at_b += len_b;
        at_d += len_d;
    }
    m2ts_close(b);
    m2ts_close(d);
    *count = n;
    return lag;
}

static void add_extent(PfExtent **v, size_t *n, size_t *cap, uint64_t phys,
                       uint64_t len)
{
    PfExtent *last = *n ? &(*v)[*n - 1] : NULL;
    if (last && last->phys + last->len == phys) {
        last->len += len;
        return;
    }
    if (*n == *cap) {
        *cap = *cap ? *cap * 2 : 64;
        *v = (PfExtent *)xrealloc(*v, *cap * sizeof(**v));
    }
    (*v)[*n].logical = last ? last->logical + last->len : 0;
    (*v)[*n].phys = phys;
    (*v)[(*n)++].len = len;
}

/* Interleave order and base chunk table for the new dependent chunks. */
static void interleave_plan(Iso *iso, const BdmvClipPair *pair,
                            const uint32_t *chunk_len, size_t nchunks,
                            PfSsifPlan *plan)
{
    char err[256] = "";
    size_t nb_ext = 0, nd_ext = 0, ns_ext = 0;
    const PfExtent *base = udf_node_extents(pair->base_m2ts, &nb_ext);
    const PfExtent *dep = udf_node_extents(pair->dependent_m2ts, &nd_ext);
    const PfExtent *ssif = udf_node_extents(pair->ssif, &ns_ext);
    BdmvClip *clip = bdmv_find_clip(iso->bdmv, pair->base);
    size_t nb = clip ? bdmv_clip_chunk_count(clip) : 0;
    uint32_t *base_len = (uint32_t *)xmalloc((nb + 1) * sizeof(*base_len));

    for (size_t i = 0; i < nb; i++)
        if (!bdmv_clip_chunk_packets(clip, i, &base_len[i]))
            nb = 0;
    if (!nb)
        pf_fatal("base clip %s has no usable chunk table", pair->base);
    if (pf_ssif_validate_views(ssif, ns_ext, base, nb_ext, dep, nd_ext, err,
                               sizeof(err)) != 0)
        pf_fatal("the interleaved file of clip %s does not match its two "
                 "streams: %s", pair->dependent, err);
    char order = pf_ssif_detect_order(iso->img, ssif, ns_ext, base, nb_ext,
                                      dep, nd_ext, err, sizeof(err));
    if (order != 'B' && order != 'D')
        pf_fatal("cannot detect the SSIF interleave order for clip %s: %s",
                 pair->dependent, err[0] ? err : "no matching packets");
    if (pf_ssif_plan_build(base_len, nb, chunk_len, nchunks, order, plan, err,
                           sizeof(err)) != 0)
        pf_fatal("cannot build the SSIF plan for clip %s: %s",
                 pair->dependent, err[0] ? err : "invalid tables");
    if (plan->base_bytes != udf_node_size(pair->base_m2ts))
        pf_fatal("the chunk table of base clip %s does not cover its stream",
                 pair->base);
    free(base_len);
}

/* Extents for an interleaved file whose data lies in 'phys'.  An extent holds
 * less than 1 GiB, so a long video needs several.  Players freeze at a cut
 * inside a chunk, so cuts are made between two chunk pairs, as on commercial
 * discs, and otherwise at least between chunks.  Returns 0 when a chunk itself
 * is stored in two places. */
static int chunk_extents(const PfExtent *phys, size_t nphys,
                         const PfSsifPlan *plan, PfExtent **out, size_t *nout)
{
    PfExtent *part = NULL;
    size_t cap = 0, cpart = 0;
    uint64_t at = 0;
    int ok = 1;
    *out = NULL;
    *nout = 0;
    for (size_t i = 0; ok && i < plan->count;) {
        size_t step = i + 1 < plan->count ? 2 : 1, n = 0;
        uint64_t len = plan->chunks[i].bytes;
        if (step == 2)
            len += plan->chunks[i + 1].bytes;
        for (;;) {
            n = 0;
            if (extent_range(phys, nphys, at, len, 0, &part, &n, &cpart) != 0) {
                ok = 0;
                break;
            }
            size_t k = 1;
            while (k < n && part[k - 1].phys + part[k - 1].len == part[k].phys)
                k++;
            if (n && k == n && len <= UDF_LONGEST_EXTENT)
                break;
            if (step == 1) {
                ok = 0;
                break;
            }
            step = 1;
            len = plan->chunks[i].bytes;
        }
        if (!ok)
            break;
        PfExtent *last = *nout ? &(*out)[*nout - 1] : NULL;
        if (last && last->phys + last->len == part[0].phys &&
            last->len + len <= UDF_LONGEST_EXTENT) {
            last->len += len;
        } else {
            if (*nout == cap) {
                cap = cap ? cap * 2 : 64;
                *out = (PfExtent *)xrealloc(*out, cap * sizeof(**out));
            }
            (*out)[(*nout)++] = (PfExtent){at, part[0].phys, len};
        }
        at += len;
        i += step;
    }
    free(part);
    if (!ok) {
        free(*out);
        *out = NULL;
        *nout = 0;
    }
    return ok;
}

/* Cuts of the interleaved file that lie inside a chunk. */
static size_t cuts_inside_chunks(const PfExtent *ssif, size_t n,
                                 const PfSsifPlan *plan)
{
    size_t bad = 0, c = 0;
    uint64_t cut = 0, chunk = 0;
    for (size_t i = 0; i + 1 < n; i++) {
        cut += ssif[i].len;
        while (c < plan->count && chunk < cut)
            chunk += plan->chunks[c++].bytes;
        bad += chunk != cut;
    }
    return bad;
}

/* Chunk sequence of a clip as it is on the disc; 0 when it cannot be told. */
static int current_plan(const Iso *iso, const BdmvClipPair *pair,
                        PfSsifPlan *plan)
{
    char err[256];
    size_t n[3] = {0, 0, 0}, count[2];
    uint32_t *len[2] = {NULL, NULL};
    const char *id[2] = {pair->base, pair->dependent};
    memset(plan, 0, sizeof(*plan));
    if (!pair->ssif || !pair->base_m2ts || !pair->dependent_m2ts)
        return 0;
    int ok = 1;
    for (int v = 0; v < 2; v++) {
        BdmvClip *clip = bdmv_find_clip(iso->bdmv, id[v]);
        count[v] = clip ? bdmv_clip_chunk_count(clip) : 0;
        len[v] = (uint32_t *)xmalloc((count[v] + 1) * sizeof(**len));
        for (size_t i = 0; i < count[v]; i++)
            ok &= bdmv_clip_chunk_packets(clip, i, &len[v][i]) != 0;
        ok &= count[v] > 0;
    }
    const PfExtent *s = udf_node_extents(pair->ssif, &n[0]);
    const PfExtent *b = udf_node_extents(pair->base_m2ts, &n[1]);
    const PfExtent *d = udf_node_extents(pair->dependent_m2ts, &n[2]);
    char order = ok ? pf_ssif_detect_order(iso->img, s, n[0], b, n[1], d, n[2],
                                           err, sizeof(err)) : 0;
    ok = ok && (order == 'B' || order == 'D') &&
         pf_ssif_plan_build(len[0], count[0], len[1], count[1], order, plan,
                            err, sizeof(err)) == 0;
    if (ok && (plan->base_bytes != udf_node_size(pair->base_m2ts) ||
               plan->dependent_bytes != udf_node_size(pair->dependent_m2ts))) {
        pf_ssif_plan_free(plan);
        ok = 0;
    }
    free(len[0]);
    free(len[1]);
    return ok;
}

/* Give a rebuilt dependent clip its place.  The interleaved video becomes one
 * unbroken run from where it starts today: players read it in one pass and
 * freeze when parts of it lie elsewhere.  Whatever follows it on the disc is
 * moved out of the way.  Returns the offset of 'extra' reserved bytes. */
static uint64_t place_clip(Iso *iso, BdmvClipPair *pair, FILE *stream,
                           const uint32_t *chunk_len, size_t nchunks,
                           uint64_t dep_bytes, uint64_t extra)
{
    char err[256] = "";
    int interleaved = pair->ssif && pair->base_m2ts;
    size_t nold = 0, nbase = 0;
    const PfExtent *old = udf_node_extents(interleaved ? pair->ssif
                                                       : pair->dependent_m2ts,
                                           &nold);
    if (!nold || old[0].phys == UINT64_MAX)
        pf_fatal("clip %s has no data in the image", pair->dependent);
    uint64_t start = old[0].phys;

    PfSsifPlan plan;
    PfSsifChunk whole = {'D', 0, 0, dep_bytes};
    memset(&plan, 0, sizeof(plan));
    if (interleaved)
        interleave_plan(iso, pair, chunk_len, nchunks, &plan);
    const PfSsifChunk *chunk = interleaved ? plan.chunks : &whole;
    size_t count = interleaved ? plan.count : 1;
    uint64_t size = interleaved ? plan.base_bytes + plan.dependent_bytes
                                : dep_bytes;

    UdfNode *own[3] = {pair->dependent_m2ts, pair->base_m2ts, pair->ssif};
    uint64_t before = pf_image_size(iso->img);
    UdfRoom room;
    if (udf_make_room(iso->udf, own, interleaved ? 3 : 1, start, size, extra,
                      &room, err, sizeof(err)) != 0)
        pf_fatal("cannot make room for clip %s: %s; the image was not "
                 "changed", pair->dependent, err);
    if (scan_debug)
        say("Clip %s: %.1f MB in one run, %.1f MB behind it shifted, %zu "
            "small file run(s) moved, image %.1f MB larger\n",
            pair->dependent, (double)size / 1e6, (double)room.shifted / 1e6,
            room.relocated,
            (double)(pf_image_size(iso->img) - before) / 1e6);

    const PfExtent *base = interleaved
                               ? udf_node_extents(pair->base_m2ts, &nbase)
                               : NULL;
    size_t cap = room.nmoves, nmoves = room.nmoves;
    PfMove *moves = room.moves;
    PfExtent *new_base = NULL, *new_dep = NULL, *part = NULL;
    size_t nb = 0, cb = 0, nd = 0, cd = 0, cp = 0;
    uint64_t at = start;
    for (size_t i = 0; i < count; i++) {
        size_t np = 0;
        if (chunk[i].view == 'D') {
            if (!cp)
                part = (PfExtent *)xmalloc((cp = 16) * sizeof(*part));
            part[np++] = (PfExtent){0, chunk[i].offset, chunk[i].bytes};
            add_extent(&new_dep, &nd, &cd, at, chunk[i].bytes);
        } else {
            if (extent_range(base, nbase, chunk[i].offset, chunk[i].bytes, 0,
                             &part, &np, &cp) != 0)
                pf_fatal("cannot read base clip %s", pair->base);
            add_extent(&new_base, &nb, &cb, at, chunk[i].bytes);
        }
        for (size_t k = 0; k < np; k++) {
            FILE *from = chunk[i].view == 'D' ? stream : NULL;
            if (from || part[k].phys != at) {
                if (nmoves == cap) {
                    cap = cap ? cap * 2 : 64;
                    moves = (PfMove *)xrealloc(moves, cap * sizeof(*moves));
                }
                moves[nmoves++] = (PfMove){at, part[k].len, from,
                                           part[k].phys};
            }
            at += part[k].len;
        }
    }
    if (at != start + size)
        pf_fatal("the chunks of clip %s do not add up", pair->dependent);
    if (pf_image_move(iso->img, moves, nmoves) != 0)
        pf_fatal("cannot stage the rebuilt clip %s", pair->dependent);

    say("Clip %s is written as one run; %.1f GB to write\n",
        pair->dependent, (double)(size + room.shifted) / 1e9);

    PfExtent run = {0, start, size};
    PfExtent *new_ssif = NULL;
    size_t ns = 0;
    if (interleaved && !chunk_extents(&run, 1, &plan, &new_ssif, &ns))
        pf_fatal("cannot divide the interleaved file of clip %s",
                 pair->dependent);
    if (udf_rewrite_file(iso->udf, pair->dependent_m2ts, new_dep, nd,
                         dep_bytes, err, sizeof(err)) != 0 ||
        (interleaved &&
         (udf_rewrite_file(iso->udf, pair->base_m2ts, new_base, nb,
                           plan.base_bytes, err, sizeof(err)) != 0 ||
          udf_rewrite_file(iso->udf, pair->ssif, new_ssif, ns, size, err,
                           sizeof(err)) != 0)))
        pf_fatal("cannot update the file entries of clip %s: %s",
                 pair->dependent, err);
    bdmv_reload_nodes(iso->bdmv);
    iso_forget_msgs(iso);

    free(moves);
    free(part);
    free(new_base);
    free(new_dep);
    free(new_ssif);
    if (interleaved)
        pf_ssif_plan_free(&plan);
    return room.extra;
}

#define LARGE_UNDO (UINT64_C(1) << 30)

/* Before the first rebuild: a large undo file costs time and space, so let the
 * user choose.  Without a console the undo file is always written. */
static void ask_about_undo(Iso *iso, uint64_t size)
{
    if (undo_decided || size < LARGE_UNDO)
        return;
    undo_decided = 1;
    if (json_only || !pf_can_ask() || pf_image_has_journal(iso->img))
        return;

    uint64_t left = pf_image_free_space(iso->img);
    fprintf(stderr, "\nThis rewrites the whole 3D video.\n"
            "The undo file needs at least %.1f GB", (double)size / 1e9);
    if (left != UINT64_MAX)
        fprintf(stderr, " (%.1f GB free)", (double)left / 1e9);
    fprintf(stderr, " and makes writing take longer.\n\n"
            "  1  Write the undo file\n"
            "  2  No undo file: only for a copy. The change cannot be undone,\n"
            "     and the image is lost if writing is interrupted\n"
            "  3  Cancel\n\n");
    for (;;) {
        char line[32];
        fprintf(stderr, "Choice [1]: ");
        fflush(stderr);
        if (!fgets(line, sizeof(line), stdin))
            pf_fatal("cancelled; the image was not changed");
        size_t n = strcspn(line, "\r\n");
        if (!line[n])                   /* too long: drop the rest */
            for (int c; (c = getchar()) != '\n' && c != EOF;)
                ;
        line[n] = 0;
        if (!line[0] || !strcmp(line, "1"))
            return;
        if (!strcmp(line, "2")) {
            pf_image_skip_undo(iso->img);
            return;
        }
        if (!strcmp(line, "3"))
            pf_fatal("cancelled; the image was not changed");
    }
}

static uint64_t rebuild_size(const BdmvClipPair *pair)
{
    const UdfNode *n = pair->ssif ? pair->ssif : pair->dependent_m2ts;
    return n ? udf_node_size(n) : 0;
}

static void ask_for_playlist(Iso *iso, const BdmvPlaylist *p)
{
    uint64_t size = 0;
    for (size_t c = 0; c < p->nclips; c++)
        if (p->clips[c].dependent_m2ts)
            size += rebuild_size(&p->clips[c]);
    ask_about_undo(iso, size);
}

static void rebuild_clip(Iso *iso, BdmvClipPair *pair, int old_planes,
                         int new_planes, const GopPlan *insert,
                         PlaneSource **sources, size_t *depth_bytes)
{
    BdmvClip *dep = bdmv_find_clip(iso->bdmv, pair->dependent);
    if (!dep)
        pf_fatal("dependent clip %s is missing", pair->dependent);
    uint64_t original_clpi_size = udf_node_size(dep->clpi);
    char backup_path[160];
    snprintf(backup_path, sizeof(backup_path),
             "BDMV/BACKUP/CLIPINF/%s.clpi", pair->dependent);
    UdfNode *backup = udf_lookup(iso->udf, backup_path);
    if (backup && udf_node_size(backup) != original_clpi_size)
        pf_fatal("backup CLPI for %s has a different size",
                 pair->dependent);

    uint16_t pid = dependent_pid(iso->bdmv, pair);
    CpiSsMap cpi_map;
    memset(&cpi_map, 0, sizeof(cpi_map));
    cpi_ss_map_load(iso, dep->clpi, pid, &cpi_map, pair->dependent);

    uint64_t old_total = 0;
    size_t nchunks = 0;
    uint32_t *old_len = clip_chunk_lengths(dep, &old_total, &nchunks);
    uint64_t old_size = udf_node_size(pair->dependent_m2ts);
    if (!old_len || old_total % 32 ||
        old_size != old_total * PF_TS_SRC_PACKET)
        pf_fatal("clip %s has no usable chunk table for plane growth",
                 pair->dependent);
    uint32_t *chunk_len = (uint32_t *)xmalloc(nchunks * sizeof(*chunk_len));
    const PfTsChunks chunks = { old_len, chunk_len, nchunks };
    size_t nlag = 0;
    int64_t *lag = chunk_lags(iso, pair, &nlag);

    FILE *tmp = tmpfile();
    if (!tmp)
        pf_fatal("cannot create a temporary stream for clip %s",
                 pair->dependent);
    PfTsStats stats;
    repacketize_clip(iso, pair, old_planes, new_planes, insert, sources,
                     depth_bytes, tmp, &cpi_map, &chunks, &stats);

    uint64_t cpi_growth = cpi_ss_map_growth(&cpi_map);
    uint64_t cpi_primary_reserve =
        cpi_ss_file_reserve(dep->clpi, cpi_growth);
    uint64_t cpi_backup_reserve = backup
        ? cpi_ss_file_reserve(backup, cpi_growth)
        : 0;
    uint64_t cpi_reserve = cpi_primary_reserve + cpi_backup_reserve;

    uint64_t packets = stats.packets_out;
    uint64_t pad = (32 - packets % 32) % 32;
    uint8_t padpkt[PF_TS_SRC_PACKET];
    uint8_t lastpkt[PF_TS_SRC_PACKET];
    uint8_t prevpkt[PF_TS_SRC_PACKET];
    uint32_t pad_atc = 0;
    uint32_t pad_flags = 0;
    uint32_t pad_step = UINT32_C(0x1e0f);

    memset(padpkt, 0xff, sizeof(padpkt));
    memset(padpkt, 0, 4);
    padpkt[4] = 0x47;
    padpkt[5] = 0x1f;
    padpkt[6] = 0xff;
    padpkt[7] = 0x10;
    if (packets > 0) {
        if (pf_seek_from_end(tmp, PF_TS_SRC_PACKET) != 0 ||
            fread(lastpkt, 1, sizeof(lastpkt), tmp) != sizeof(lastpkt))
            pf_fatal("cannot read the final packet of clip %s",
                     pair->dependent);
        memcpy(padpkt, lastpkt, 4);
        pad_flags = grow_be32(lastpkt) & ~UINT32_C(0x3fffffff);
        pad_atc = grow_be32(lastpkt) & UINT32_C(0x3fffffff);
        if (packets > 1) {
            if (pf_seek_from_end(tmp, 2 * PF_TS_SRC_PACKET) != 0 ||
                fread(prevpkt, 1, sizeof(prevpkt), tmp) != sizeof(prevpkt))
                pf_fatal("cannot read the final packet timing of clip %s",
                         pair->dependent);
            uint32_t previous = grow_be32(prevpkt) & UINT32_C(0x3fffffff);
            uint32_t delta = (pad_atc - previous) & UINT32_C(0x3fffffff);
            if (delta > 0 && delta < UINT32_C(0x20000000))
                pad_step = delta;
        }
    }

    if (pf_seek_from_end(tmp, 0) != 0)
        pf_fatal("cannot seek to the end of rebuilt clip %s",
                 pair->dependent);
    for (uint64_t i = 0; i < pad; i++) {
        if (packets > 0) {
            pad_atc = (pad_atc + pad_step) & UINT32_C(0x3fffffff);
            grow_put_be32(padpkt, pad_flags | pad_atc);
        }
        if (fwrite(padpkt, 1, sizeof(padpkt), tmp) != sizeof(padpkt))
            pf_fatal("cannot pad the rebuilt clip %s", pair->dependent);
    }
    packets += pad;

    uint64_t total_bytes = packets * PF_TS_SRC_PACKET;
    if (total_bytes % PF_SECTOR_SIZE != 0)
        pf_fatal("rebuilt clip %s is not block aligned", pair->dependent);

    uint64_t before_last = 0;
    for (size_t i = 0; i + 1 < nchunks; i++)
        before_last += chunk_len[i];
    if (packets - before_last > UINT32_MAX)
        pf_fatal("the last chunk of clip %s is too large", pair->dependent);
    chunk_len[nchunks - 1] = (uint32_t)(packets - before_last);

    if (fflush(tmp) != 0)
        pf_fatal("cannot write the rebuilt clip %s", pair->dependent);
    pf_image_own_file(iso->img, tmp);
    uint64_t cpi_primary_off = place_clip(iso, pair, tmp, chunk_len, nchunks,
                                          total_bytes, cpi_reserve);
    uint64_t cpi_backup_off = cpi_primary_off + cpi_primary_reserve;
    if (backup)
        udf_node_reload(iso->udf, backup);

    patch_clip_tables(iso, dep->clpi, dep, (uint32_t)packets, chunk_len,
                      nchunks, pid, &cpi_map, cpi_primary_off,
                      cpi_primary_reserve, "dependent CLPI");

    if (backup) {
        patch_clip_tables(iso, backup, dep, (uint32_t)packets, chunk_len,
                          nchunks, pid, &cpi_map,
                          cpi_backup_off, cpi_backup_reserve,
                          "backup dependent CLPI");
        udf_node_free(backup);
    } else {
        pf_warn("clip %s has no backup CLPI", pair->dependent);
    }

    /* Every chunk must still start at the same video time as before. */
    dep->source_packets = (uint32_t)packets;
    for (size_t i = 0, start = dep->nextent_start ? dep->extent_start[0] : 0;
         i < nchunks; i++) {
        dep->extent_start[i] = (uint32_t)start;
        start += chunk_len[i];
    }
    pair->dependent_packets = (uint32_t)packets;
    size_t nlag_new = 0;
    int64_t *lag_new = chunk_lags(iso, pair, &nlag_new);
    if (nlag_new != nlag || (nlag && memcmp(lag, lag_new,
                                            nlag * sizeof(*lag)) != 0))
        pf_fatal("rebuilding clip %s would shift 3D data against its base "
                 "video; the image was not changed", pair->dependent);
    free(lag);
    free(lag_new);
    cpi_ss_map_free(&cpi_map);
    free(chunk_len);
    free(old_len);
}


/* Build a GOP plan for every dependent clip in the playlist, report the total,
 * and insert OFMD when dry_run is clear. */
static void insert_playlist(Iso *iso, BdmvPlaylist *p, int planes, int dry_run,
                            int debug,
                            PlaneSource **sources, size_t *depth_bytes)
{
    if (!dry_run)
        ask_for_playlist(iso, p);
    GopPlan *plans = (GopPlan *)xrealloc(NULL,
                                         p->nclips * sizeof(*plans));
    memset(plans, 0, p->nclips * sizeof(*plans));

    long long messages = 0, frames = 0;
    for (size_t c = 0; c < p->nclips; c++) {
        if (!p->clips[c].dependent_m2ts)
            continue;
        base_view_gops(iso, &p->clips[c], &plans[c]);
        messages += plans[c].n;
        frames += plans[c].total;
    }

    if (messages == 0) {
        free(plans);
        pf_fatal("playlist %s has no dependent clip for OFMD insertion",
                 p->id);
    }

    if (!dry_run) {
        say("Adding 3D planes to playlist %s\n", p->id);
        for (size_t c = 0; c < p->nclips; c++)
            if (p->clips[c].dependent_m2ts)
                rebuild_clip(iso, &p->clips[c], 0, planes, &plans[c], sources,
                             depth_bytes);
    } else if (debug)
        say("Dry run: playlist %s has no OFMD; would insert %lld "
               "message(s) for %lld frame(s) and %d plane(s); nothing written\n",
               p->id, messages, frames, planes);
    else
        say("Dry run: would add 3D planes to playlist %s; nothing written\n",
               p->id);

    for (size_t c = 0; c < p->nclips; c++)
        gop_plan_free(&plans[c]);
    free(plans);
}

/* Insert OFMD when the playlist has none.  Returns 1 so a dry-run caller can
 * stop before looking for depth bytes that are not there yet. */
static int insert_missing_ofmd(Iso *iso, BdmvPlaylist *p, int need,
                               int dry_run, int debug, PlaneSource **sources,
                               size_t *depth_bytes)
{
    int target = need > DEFAULT_PLANES ? need : DEFAULT_PLANES;
    if (target > MAX_PLANE_COUNT)
        pf_fatal("plane %d needs %d planes but an MPLS holds at most %d",
                 need - 1, need, MAX_PLANE_COUNT);
    insert_playlist(iso, p, target, dry_run, debug, sources, depth_bytes);
    if (!dry_run) {
        patch_plane_fields(iso, p, target, NULL);
        patch_sharing_playlists(iso, p, target);
        p->plane_count = target;
    }
    return 1;
}

/* What one playlist went through, for the final report. */
typedef struct {
    BdmvPlaylist *p;
    int       planes_before;
    int       planes_after;
    size_t    messages;
    long long frames;
    size_t    changed;
    int       inserted;         /* dry run on a playlist without planes */
} EditResult;

/* Make sure every clip with planes has at least 'need' of them.  A clip that
 * must be rebuilt gets all 32 at once, so later additions are quick in-place
 * edits. */
static void iso_grow_playlist(Iso *iso, BdmvPlaylist *p, int need,
                              int dry_run, int debug, PlaneSource **sources,
                              size_t *depth_bytes, EditResult *res)
{
    int lowest = -1;
    for (size_t c = 0; c < p->nclips; c++) {
        int first = first_ofmd_planes(iso, &p->clips[c]);
        if (first >= 0 && (lowest < 0 || first < lowest))
            lowest = first;
    }
    if (lowest < 0) {
        insert_missing_ofmd(iso, p, need, dry_run, debug, sources,
                            depth_bytes);
        res->inserted = dry_run;
        res->planes_after = need > DEFAULT_PLANES ? need : DEFAULT_PLANES;
        if (!dry_run)
            iso_forget_msgs(iso);
        return;
    }
    res->planes_before = res->planes_after = lowest;
    if (need <= lowest)
        return;
    if (need > MAX_PLANE_COUNT)
        pf_fatal("plane %d needs %d planes but an MPLS holds at most %d",
                 need - 1, need, MAX_PLANE_COUNT);

    int *planes = (int *)xmalloc(p->nclips * sizeof(*planes));
    int rate = -1;
    for (size_t c = 0; c < p->nclips; c++) {
        int clip_rate = -1;
        planes[c] = MAX_PLANE_COUNT;
        if (!p->clips[c].dependent_m2ts ||
            !clip_ofmd_layout(iso, &p->clips[c], &planes[c], &clip_rate))
            continue;
        if (rate >= 0 && clip_rate != rate)
            pf_fatal("playlist %s changes its OFMD frame rate; plane growth "
                     "needs a stable layout", p->id);
        rate = clip_rate;
    }

    res->planes_after = MAX_PLANE_COUNT;
    if (dry_run) {
        say("Dry run: playlist %s would grow from %d to %d plane(s)\n",
            p->id, lowest, MAX_PLANE_COUNT);
        free(planes);
        return;
    }
    say("Growing playlist %s from %d to %d plane(s)\n", p->id, lowest,
        MAX_PLANE_COUNT);
    uint64_t size = 0;
    for (size_t c = 0; c < p->nclips; c++)
        if (planes[c] < MAX_PLANE_COUNT)
            size += rebuild_size(&p->clips[c]);
    ask_about_undo(iso, size);
    for (size_t c = 0; c < p->nclips; c++)
        if (planes[c] < MAX_PLANE_COUNT)
            rebuild_clip(iso, &p->clips[c], planes[c], MAX_PLANE_COUNT, NULL,
                         NULL, NULL);
    free(planes);
    iso_forget_msgs(iso);

    patch_plane_fields(iso, p, MAX_PLANE_COUNT, NULL);
    patch_sharing_playlists(iso, p, MAX_PLANE_COUNT);
    p->plane_count = MAX_PLANE_COUNT;
}

/* ── plane edits ───────────────────────────────────────────────────── */

typedef enum { EDIT_WRITE, EDIT_ADJUST, EDIT_CLEAR, EDIT_COPY } EditKind;

typedef struct {
    EditKind    kind;
    const char *name;                   /* operation name in the JSON report */
    int         planes[MAX_PLANES];     /* ascending */
    int         nplanes;
    PlaneSource source[MAX_PLANES];     /* EDIT_WRITE, by plane index */
    int         adjust;
    int         copy_from;
    long long   first, last;            /* frame range, inclusive */
    size_t      limited;                /* depths held at the +-127 limit */
} PlaneEdit;

static void edit_add_plane(PlaneEdit *e, int plane, const PlaneSource *source)
{
    int at = e->nplanes++;
    while (at > 0 && e->planes[at - 1] > plane) {
        e->planes[at] = e->planes[at - 1];
        at--;
    }
    e->planes[at] = plane;
    if (source)
        e->source[plane] = *source;
}

/* Move a depth.  Empty frames stay empty, and a depth never becomes the empty
 * value 0: it stops one step before it on its own side. */
static uint8_t adjust_depth(uint8_t byte, int by, size_t *limited)
{
    int old = pf_byte_to_depth(byte);
    if (old == 0)
        return byte;
    int d = old + by;
    if (d == 0)
        d = old > 0 ? 1 : -1;
    if (d > MAX_OFFSET || d < -MAX_OFFSET) {
        d = d > 0 ? MAX_OFFSET : -MAX_OFFSET;
        (*limited)++;
    }
    return pf_depth_to_byte(d);
}

/* Store a changed message in its original place.  The coded size must not
 * grow; a shorter one is followed by zero bytes, which are allowed between
 * NAL units.  Returns 0 when the message does not fit. */
static int store_message(Iso *iso, const OfmdMsg *msg, const uint8_t *rbsp,
                         int dry_run, const char *clip)
{
    size_t len = 0, old_len = msg->len - 1;
    uint8_t *ebsp = rbsp_to_ebsp(rbsp, msg->rlen, &len);
    if (len > old_len) {
        free(ebsp);
        return 0;
    }
    M2tsNal nal;
    memset(&nal, 0, sizeof(nal));
    nal.data = msg->nal;
    nal.len = msg->len;
    nal.spans = msg->spans;
    nal.nspans = msg->nspans;
    for (size_t i = 0; i < old_len && !dry_run; i++) {
        uint8_t value = i < len ? ebsp[i] : 0;
        uint64_t phys = 0;
        if (msg->nal[1 + i] == value)
            continue;
        if (!nal_phys_offset(&nal, 1 + i, &phys))
            pf_fatal("cannot map an OFMD byte to the image in %s", clip);
        if (pf_image_write(iso->img, phys, &value, 1) != 0)
            pf_fatal("cannot write an OFMD byte in %s", clip);
    }
    free(ebsp);
    return 1;
}

static int clip_done(char (*done)[BDMV_ID_LEN], size_t n, const char *id)
{
    for (size_t i = 0; i < n; i++)
        if (strcmp(done[i], id) == 0)
            return 1;
    return 0;
}

/* Rewrite the selected planes in every message of a playlist.  Clips listed
 * in 'done' were already changed for an earlier playlist; their frames only
 * count. */
static void iso_apply_edit(Iso *iso, PlaneEdit *e, int dry_run,
                           EditResult *res, char (*done)[BDMV_ID_LEN],
                           size_t *ndone)
{
    BdmvPlaylist *p = res->p;
    PlaneSource now[MAX_PLANES], replay[MAX_PLANES];
    long long pos = 0, replay_pos = 0;
    int rate = -1;
    memcpy(now, e->source, sizeof(now));
    memcpy(replay, now, sizeof(replay));

    for (size_t c = 0; c < p->nclips; c++) {
        const BdmvClipPair *pair = &p->clips[c];
        if (!pair->dependent_m2ts)
            continue;
        int skip = clip_done(done, *ndone, pair->dependent);
        const ClipMsgs *msgs = clip_msgs(iso, pair, NULL, 0);
        size_t used = 0;

        for (size_t at = 0; at < msgs->n; at++) {
            const OfmdMsg *msg = &msgs->v[at];
            const OfmdFields *f = &msg->f;
            if (!msg->valid)
                continue;
            if (rate < 0)
                rate = f->frame_rate;
            else if (rate != f->frame_rate)
                pf_fatal("playlist %s changes its OFMD frame rate; editing "
                         "needs a stable layout", p->id);
            used++;

            /* A second copy of a message repeats the same frames. */
            if (msg->duplicate) {
                memcpy(now, replay, sizeof(now));
                pos = replay_pos;
            } else {
                memcpy(replay, now, sizeof(replay));
                replay_pos = pos;
                res->frames += f->frames;
            }

            uint8_t *rbsp = (uint8_t *)xmalloc(msg->rlen);
            memcpy(rbsp, msg->rbsp, msg->rlen);
            size_t base = msg->idx + OFMD_HDR, changed = 0;
            for (int k = 0; k < e->nplanes; k++) {
                int plane = e->planes[k];
                int missing = plane >= f->planes;
                if (missing && !dry_run)
                    pf_fatal("playlist %s has OFMD for %d plane(s); plane %d "
                             "was not created by the plane-growth step",
                             p->id, f->planes, plane);
                if (e->kind == EDIT_COPY && e->copy_from >= f->planes)
                    pf_fatal("playlist %s has %d plane(s); there is no plane "
                             "%d to copy", p->id, f->planes, e->copy_from);
                for (int i = 0; i < f->frames; i++) {
                    if (pos + i < e->first || pos + i > e->last)
                        continue;
                    size_t ri = base + (size_t)plane * (size_t)f->frames +
                                (size_t)i;
                    uint8_t old = missing ? 0x80 : msg->rbsp[ri];
                    uint8_t value = old;
                    switch (e->kind) {
                    case EDIT_WRITE:
                        value = src_next(&now[plane]);
                        break;
                    case EDIT_ADJUST:
                        value = adjust_depth(old, e->adjust,
                                             skip || msg->duplicate
                                                 ? &(size_t){0} : &e->limited);
                        break;
                    case EDIT_CLEAR:
                        value = 0;
                        break;
                    case EDIT_COPY:
                        value = msg->rbsp[base + (size_t)e->copy_from *
                                          (size_t)f->frames + (size_t)i];
                        break;
                    }
                    if (value == 0)     /* both 0x00 and 0x80 mean empty */
                        value = pf_byte_to_depth(old) ? 0x80 : old;
                    if (value == old)
                        continue;
                    changed++;
                    if (!missing)
                        rbsp[ri] = value;
                }
            }
            pos += f->frames;

            if (!skip && changed) {
                if (!store_message(iso, msg, rbsp, dry_run, pair->dependent)) {
                    /* Zero bytes need protection bytes; the other empty value
                     * does not. */
                    size_t body = (size_t)f->planes * (size_t)f->frames;
                    for (size_t i = 0; i < body; i++)
                        if (rbsp[base + i] == 0)
                            rbsp[base + i] = 0x80;
                    if (!store_message(iso, msg, rbsp, dry_run,
                                       pair->dependent))
                        pf_fatal("a plane message in clip %s has no room for "
                                 "these depths; nothing was written",
                                 pair->dependent);
                }
                res->changed += changed;
            }
            free(rbsp);
        }
        size_t units = 0, missing = without_priority(msgs, &units);
        if (!skip && missing)
            pf_warn("clip %s: %zu of %zu plane messages are not in priority "
                    "packets, so a player may show no depth", pair->dependent, missing, units);
        if (!used)
            pf_warn("clip %s in playlist %s has no 3D planes and was left "
                    "unchanged", pair->dependent, p->id);
        res->messages += used;
        if (!skip)
            snprintf(done[(*ndone)++], BDMV_ID_LEN, "%s", pair->dependent);
    }

    if (res->messages == 0)
        pf_fatal("no 3D planes found in playlist %s", p->id);
}

/* A playlist outside the selection that plays one of the edited clips. */
static int also_affected(const BdmvPlaylist *p, const EditResult *res,
                         size_t n)
{
    for (size_t r = 0; r < n; r++)
        if (res[r].p == p)
            return 0;
    for (size_t r = 0; r < n; r++)
        for (size_t i = 0; i < p->nitems; i++)
            if (item_uses_clips(&p->items[i], res[r].p))
                return 1;
    return 0;
}

static void print_edit_json(const Iso *iso, const IsoRequest *req,
                            const PlaneEdit *e, const EditResult *res,
                            size_t n)
{
    printf("{\n  \"input\": ");
    json_str(stdout, req->input);
    printf(",\n  \"operation\": \"%s\",\n  \"dry_run\": %s,\n  \"planes\": [",
           e->name, req->dry_run ? "true" : "false");
    for (int i = 0; i < e->nplanes; i++)
        printf("%s%d", i ? ", " : "", e->planes[i]);
    printf("],\n  \"limited_depths\": %zu,\n  \"playlists\": [", e->limited);
    for (size_t r = 0; r < n; r++) {
        printf("%s\n    {\n      \"id\": ", r ? "," : "");
        json_str(stdout, res[r].p->id);
        printf(",\n      \"frames\": %lld,\n      \"ofmd_messages\": %zu,\n"
               "      \"bytes_changed\": %zu,\n      \"planes_before\": %d,\n"
               "      \"planes_after\": %d\n    }",
               res[r].frames, res[r].messages, res[r].changed,
               res[r].planes_before, res[r].planes_after);
    }
    printf("\n  ],\n  \"also_affects\": [");
    int first = 1;
    for (size_t i = 0; i < bdmv_playlist_count(iso->bdmv); i++) {
        BdmvPlaylist *p = bdmv_playlist_at(iso->bdmv, i);
        if (!also_affected(p, res, n))
            continue;
        if (!first)
            fputs(", ", stdout);
        first = 0;
        json_str(stdout, p->id);
    }
    printf("]\n}\n");
}

static void print_edit_text(const Iso *iso, const IsoRequest *req,
                            const PlaneEdit *e, const EditResult *res,
                            size_t n)
{
    char list[256];
    const char *plural = e->nplanes == 1 ? "" : "s";
    print_plane_list(e->planes, e->nplanes, list, sizeof(list));
    for (size_t r = 0; r < n; r++) {
        char where[32] = "";
        if (n > 1)
            snprintf(where, sizeof(where), " in playlist %s", res[r].p->id);
        if (req->dry_run && !req->debug)
            printf("Dry run: would update plane%s %s%s; nothing written\n",
                   plural, list, where);
        else if (req->dry_run)
            printf("Dry run: plane%s %s%s in %zu OFMD message(s), %lld "
                   "frame(s)%s, %zu byte(s) would change; nothing written\n",
                   plural, list, where, res[r].messages, res[r].frames,
                   e->nplanes == 1 ? "" : " each", res[r].changed);
        else if (!req->debug)
            printf("Updated plane%s %s%s in '%s'\n", plural, list, where,
                   req->input);
        else
            printf("Updated plane%s %s%s in %zu OFMD message(s), %lld "
                   "frame(s)%s, %zu byte(s) changed in '%s'\n", plural, list,
                   where, res[r].messages, res[r].frames,
                   e->nplanes == 1 ? "" : " each", res[r].changed, req->input);
    }
    for (size_t i = 0; i < bdmv_playlist_count(iso->bdmv); i++) {
        BdmvPlaylist *p = bdmv_playlist_at(iso->bdmv, i);
        if (also_affected(p, res, n))
            printf("Note: playlist %s plays the same clip and changes too\n",
                   p->id);
    }
}

/* One end of a -range: a frame number, or a time such as 1:02:03.5. */
static const char *range_point(const char *s, int rate, const char *spec,
                               int is_end, long long *out)
{
    static const struct { long long num, den; } fps[8] = {
        {0, 1}, {24000, 1001}, {24, 1}, {25, 1}, {30000, 1001}, {0, 1},
        {50, 1}, {60000, 1001}
    };
    long long part[3] = {0, 0, 0}, ms = 0;
    int n = 0;
    for (;;) {
        if (*s < '0' || *s > '9' || n == 3)
            pf_fatal("invalid -range '%s'; use frames (100-250) or times "
                     "(0:01:00-0:02:30.5)", spec);
        long long v = 0;
        for (; *s >= '0' && *s <= '9'; s++)
            if (v < 1000000000)
                v = v * 10 + (*s - '0');
        part[n++] = v;
        if (*s != ':')
            break;
        s++;
    }
    if (n == 1 && *s != '.') {
        *out = part[0];
        return s;
    }
    if (*s == '.') {
        s++;
        for (int scale = 100; *s >= '0' && *s <= '9'; s++, scale /= 10)
            ms += (*s - '0') * scale;
    }
    long long seconds = 0;
    for (int i = 0; i < n; i++)
        seconds = seconds * 60 + part[i];
    ms += seconds * 1000;
    if (rate < 1 || rate > 7 || !fps[rate].num)
        pf_fatal("this frame rate does not support times in -range; use "
                 "frame numbers");
    /* The first frame at or after the time; an end time is not included. */
    long long den = fps[rate].den * 1000;
    *out = (ms * fps[rate].num + den - 1) / den - (is_end ? 1 : 0);
    return s;
}

static long long count_playlist_frames(Iso *iso, const BdmvPlaylist *playlist,
                                       int *rate);

static void resolve_range(Iso *iso, const char *spec, const BdmvPlaylist *p,
                          PlaneEdit *e)
{
    int rate = -1;
    long long total = count_playlist_frames(iso, p, &rate);
    if (!total)
        pf_fatal("playlist %s has no 3D planes; -range changes existing ones",
                 p->id);
    const char *s = range_point(spec, rate, spec, 0, &e->first);
    if (*s != '-')
        pf_fatal("invalid -range '%s'; expected START-END", spec);
    e->last = total - 1;
    if (s[1] && *range_point(s + 1, rate, spec, 1, &e->last))
        pf_fatal("invalid -range '%s'", spec);
    if (e->first >= total)
        pf_fatal("-range starts after the last frame (%lld)", total - 1);
    if (e->last < e->first)
        pf_fatal("-range '%s' is empty", spec);
    if (e->last >= total) {
        pf_warn("-range ends after the last frame; using %lld", total - 1);
        e->last = total - 1;
    }
}

/* Run an edit over the selected playlists and commit once. */
static void iso_run_edit(Iso *iso, const IsoRequest *req,
                         const PlaylistSel *sel, PlaneEdit *e)
{
    size_t count = bdmv_playlist_count(iso->bdmv), n = 0, clips = 0;
    EditResult *res = (EditResult *)xmalloc((count + 1) * sizeof(*res));
    memset(res, 0, (count + 1) * sizeof(*res));

    for (size_t i = 0; i < count; i++) {
        BdmvPlaylist *p = bdmv_playlist_at(iso->bdmv, i);
        int has_planes = 0;
        if (!playlist_selected(p, sel))
            continue;
        for (size_t c = 0; sel->all && c < p->nclips; c++)
            if (first_ofmd_planes(iso, &p->clips[c]) >= 0)
                has_planes = 1;
        if (sel->all && !has_planes)
            continue;           /* 'all' means every playlist with planes */
        res[n++].p = p;
        clips += p->nclips;
    }
    if (n == 0)
        pf_fatal("no playlist in the image has 3D planes");

    e->first = 0;
    e->last = INT64_MAX;
    if (req->range) {
        if (n != 1)
            pf_fatal("-range needs exactly one playlist");
        resolve_range(iso, req->range, res[0].p, e);
    }

    int need = e->planes[e->nplanes - 1] + 1;
    for (size_t r = 0; r < n; r++) {
        PlaneSource *sources[MAX_PLANES] = {0};
        PlaneSource copy[MAX_PLANES];
        size_t depth_bytes = 0;
        int have = 0;
        for (size_t c = 0; c < res[r].p->nclips; c++) {
            int first = first_ofmd_planes(iso, &res[r].p->clips[c]);
            if (first > have)
                have = first;
        }
        if (e->kind != EDIT_WRITE && !have)
            pf_fatal("playlist %s has no 3D planes to change; add them with "
                     "-depth, a batch job or an import", res[r].p->id);
        if (e->kind == EDIT_COPY && e->copy_from >= have)
            pf_fatal("playlist %s has %d plane(s); there is no plane %d to "
                     "copy", res[r].p->id, have, e->copy_from);
        if ((e->kind == EDIT_ADJUST || e->kind == EDIT_CLEAR) &&
            need > have)
            pf_fatal("playlist %s has %d plane(s); plane %d does not exist",
                     res[r].p->id, have, need - 1);
        memcpy(copy, e->source, sizeof(copy));
        for (int k = 0; e->kind == EDIT_WRITE && k < e->nplanes; k++)
            sources[e->planes[k]] = &copy[e->planes[k]];
        iso_grow_playlist(iso, res[r].p, need, req->dry_run, req->debug,
                          sources, &depth_bytes, &res[r]);
        res[r].changed = depth_bytes;
    }

    char (*done)[BDMV_ID_LEN] =
        (char (*)[BDMV_ID_LEN])xmalloc((clips + 1) * sizeof(*done));
    size_t ndone = 0;
    for (size_t r = 0; r < n; r++)
        if (!res[r].inserted)       /* only a dry run has none to edit */
            iso_apply_edit(iso, e, req->dry_run, &res[r], done, &ndone);
    free(done);

    if (e->limited)
        pf_warn("%zu depth(s) were held at the limit of +-%d", e->limited,
                MAX_OFFSET);
    if (!req->dry_run && pf_image_commit(iso->img) != 0)
        pf_fatal("cannot commit changes to '%s'", req->input);

    if (json_only)
        print_edit_json(iso, req, e, res, n);
    else
        print_edit_text(iso, req, e, res, n);
    free(res);
}

static void edit_set_source(PlaneEdit *e, int plane, int is_sweep, int depth,
                            int lo, int hi, int interval)
{
    PlaneSource *source = is_sweep ? src_sweep(lo, hi, interval)
                                   : src_static(depth);
    edit_add_plane(e, plane, source);
    src_free(source);
}

/* Depth, sweep, batch, relative, clear and copy edits. */
static int iso_edit_planes(Iso *iso, const IsoRequest *req,
                           const PlaylistSel *sel)
{
    PlaneEdit e;
    memset(&e, 0, sizeof(e));

    if (req->nbatch) {
        e.name = "batch";
        for (int i = 0; i < req->nbatch; i++) {
            const IsoPlaneSpec *b = &req->batch[i];
            edit_set_source(&e, b->plane, b->mode != 0, b->depth,
                            b->min_depth, b->max_depth, b->interval);
        }
    } else if (req->have_adjust || req->clear_plane || req->have_copy) {
        e.kind = req->have_adjust ? EDIT_ADJUST
               : req->clear_plane ? EDIT_CLEAR : EDIT_COPY;
        e.name = req->have_adjust ? "adjust"
               : req->clear_plane ? "clear" : "copy";
        e.adjust = req->adjust;
        e.copy_from = req->copy_from;
        for (int i = 0; i < req->ntargets; i++)
            edit_add_plane(&e, req->targets[i], NULL);
    } else {
        e.name = req->have_depth ? "depth" : "sweep";
        for (int i = 0; i < req->ntargets; i++)
            edit_set_source(&e, req->targets[i], !req->have_depth, req->depth,
                            req->min_depth, req->max_depth, req->interval);
    }
    iso_run_edit(iso, req, sel, &e);
    return 0;
}

/* Sum the frames of every valid OFMD message in the playlist's dependent
 * clips and report the first message's frame rate. */
static long long count_playlist_frames(Iso *iso, const BdmvPlaylist *playlist,
                                       int *rate)
{
    long long total = 0;
    *rate = -1;

    for (size_t c = 0; c < playlist->nclips; c++) {
        const BdmvClipPair *pair = &playlist->clips[c];
        if (!pair->dependent_m2ts)
            continue;

        const ClipMsgs *msgs = clip_msgs(iso, pair, NULL, 0);
        for (size_t i = 0; i < msgs->n; i++) {
            if (!msgs->v[i].valid || msgs->v[i].duplicate)
                continue;
            if (*rate < 0)
                *rate = msgs->v[i].f.frame_rate;
            total += msgs->v[i].f.frames;
        }
    }
    return total;
}

static int iso_import(Iso *iso, const IsoRequest *req,
                      const PlaylistSel *sel, BdmvPlaylist *playlist)
{
    const char *what = req->from_json ? "JSON" : "OFS";
    PlaneSet set;

    if (req->from_json) {
        if (pjson_read(req->from_json, &set) != 0)
            pf_fatal("cannot read plane JSON from '%s'", req->from_json);
    } else {
        pf_load_ofs_set(req->from_ofs, &set);
    }
    if (set.n <= 0)
        pf_fatal("no %s planes loaded", what);

    int file_plane[MAX_PLANES];
    int nloaded = pf_map_import_targets(&set, req->targets, req->ntargets,
                                        file_plane, what);

    for (int i = 0; i < set.n; i++)
        pf_depth_check(set.planes[i].offsets, set.planes[i].num_frames,
                       file_plane[i], req->force, what);

    int need = 0;
    for (int i = 0; i < set.n; i++)
        if (file_plane[i] + 1 > need)
            need = file_plane[i] + 1;

    int rate = -1;
    int has_ofmd = 0;
    for (size_t c = 0; c < playlist->nclips; c++)
        if (first_ofmd_planes(iso, &playlist->clips[c]) >= 0)
            has_ofmd = 1;
    long long N = 0;
    if (has_ofmd) {
        N = count_playlist_frames(iso, playlist, &rate);
    } else {
        if (!req->dry_run)
            ask_for_playlist(iso, playlist);
        for (size_t c = 0; c < playlist->nclips; c++) {
            if (!playlist->clips[c].dependent_m2ts)
                continue;
            GopPlan plan;
            memset(&plan, 0, sizeof(plan));
            base_view_gops(iso, &playlist->clips[c], &plan);
            N += plan.total;
            gop_plan_free(&plan);
            rate = clip_frame_rate(iso, &playlist->clips[c]);
        }
    }
    if (N <= 0) {
        planeset_free(&set);
        pf_fatal("no video frames found in playlist %s", playlist->id);
    }

    for (int i = 0; i < set.n; i++)
        if (set.planes[i].frame_rate && rate >= 0 &&
            set.planes[i].frame_rate != rate)
            pf_warn("%s for plane %d has frame_rate %d but MVC has %d "
                    "(OFMD frame rate left unchanged)",
                    what, file_plane[i], set.planes[i].frame_rate, rate);

    PlaneEdit edit;
    memset(&edit, 0, sizeof(edit));
    edit.name = "import";

    int mismatch = 0;
    for (int i = 0; i < set.n; i++) {
        int id = file_plane[i];
        OfsPlane *o = &set.planes[i];
        long long M = o->num_frames;
        PlaneSource *source;

        if (M == N) {
            source = src_ofs(o->offsets, o->num_frames, 0);
        } else {
            mismatch++;
            if (!req->have_override) {
                planeset_free(&set);
                pf_fatal("plane %d: %s has %lld frame(s) but MVC has %lld; "
                         "specify -override-depth to resolve the mismatch",
                         id, what, M, N);
            }
            if (M < N) {
                pf_warn("plane %d: %s has %lld frame(s), MVC has %lld; "
                        "padding %lld extra frame(s) with depth %d",
                        id, what, M, N, N - M, req->override_depth);
                source = src_ofs(o->offsets, o->num_frames,
                                 req->override_depth);
            } else {
                pf_warn("plane %d: %s has %lld frame(s), MVC has %lld; "
                        "MVC is shorter, using depth %d for all its frame(s)",
                        id, what, M, N, req->override_depth);
                source = src_static(req->override_depth);
            }
        }
        edit_add_plane(&edit, id, source);
        src_free(source);
    }

    iso_run_edit(iso, req, sel, &edit);
    planeset_free(&set);
    say("%s %d %s plane(s) into '%s'%s\n",
        req->dry_run ? "Dry run: would import" : "Imported", nloaded, what,
        req->input,
        mismatch ? " (frame-count mismatch overridden)" : "");
    return 0;
}

/* ── verify ────────────────────────────────────────────────────────── */

typedef struct {
    int    errors;
    int    warnings;
    size_t shown;               /* findings of the current playlist */
} VerifyCount;

static void finding(VerifyCount *v, int is_error, const char *fmt, ...)
{
    char text[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    if (is_error)
        v->errors++;
    else
        v->warnings++;
    if (json_only) {
        printf("%s\n        {\"level\": \"%s\", \"text\": ",
               v->shown ? "," : "", is_error ? "error" : "warning");
        json_str(stdout, text);
        putchar('}');
    } else {
        printf("  %s: %s\n", is_error ? "error" : "warning", text);
    }
    v->shown++;
}

/* Real discs store 3D data up to 1.5 s before its base video and up to a third
 * of a second after it, so only a longer delay is worth a warning. */
#define LATE_LIMIT (500 * 90)

/* Report 3D data that is stored too late for its base video. */
static void verify_interleave(const Iso *iso, const BdmvClipPair *pair,
                              VerifyCount *v)
{
    size_t n = 0, shifted = 0;
    int64_t worst = 0;
    int64_t *lag = chunk_lags(iso, pair, &n);
    for (size_t i = 0; i < n; i++) {
        if (lag[i] == LAG_UNKNOWN || lag[i] <= LATE_LIMIT)
            continue;
        shifted++;
        if (lag[i] > worst)
            worst = lag[i];
    }
    free(lag);
    if (shifted)
        finding(v, 0, "clip %s: 3D data is stored up to %lld ms after "
                "its base video, over 500 ms in %zu of %zu chunks",
                pair->dependent, (long long)worst / 90, shifted, n);
}

/* Pieces of the interleaved video on the disc.  *back is set when one lies
 * before its predecessor. */
static size_t video_pieces(const BdmvClipPair *pair, int *back)
{
    size_t n = 0, pieces = 1;
    const PfExtent *e = pair->ssif ? udf_node_extents(pair->ssif, &n) : NULL;
    *back = 0;
    for (size_t i = 1; i < n; i++) {
        uint64_t end = e[i - 1].phys + e[i - 1].len;
        if (e[i].phys != end)
            pieces++;
        if (e[i].phys < end)
            *back = 1;
    }
    return pieces;
}

/* Commercial discs store the video in up to six pieces, always forwards: at
 * the layer break and around small files.  None jumps back. */
#define MAX_PIECES 16

static int scattered(const BdmvClipPair *pair)
{
    int back = 0;
    size_t pieces = video_pieces(pair, &back);
    return back || pieces > MAX_PIECES;
}

/* Access units whose plane messages are all outside priority packets. */
static size_t without_priority(const ClipMsgs *msgs, size_t *units)
{
    size_t missing = 0;
    *units = 0;
    for (size_t i = 0; i < msgs->n;) {
        int found = msgs->v[i].priority;
        size_t k = i + 1;
        for (; k < msgs->n && msgs->v[k].duplicate; k++)
            found |= msgs->v[k].priority;
        missing += !found;
        (*units)++;
        i = k;
    }
    return missing;
}

/* Report a layout that players cannot read smoothly. */
static void verify_layout(const Iso *iso, const BdmvClipPair *pair,
                          VerifyCount *v)
{
    char err[256] = "";
    size_t ns = 0, nb = 0, nd = 0;
    int back = 0;
    if (!pair->ssif || !pair->base_m2ts) {
        finding(v, 0, "clip %s has no interleaved file (SSIF)",
                pair->dependent);
        return;
    }
    const PfExtent *s = udf_node_extents(pair->ssif, &ns);
    const PfExtent *b = udf_node_extents(pair->base_m2ts, &nb);
    const PfExtent *d = udf_node_extents(pair->dependent_m2ts, &nd);
    if (pf_ssif_validate_views(s, ns, b, nb, d, nd, err, sizeof(err)) != 0)
        finding(v, 1, "clip %s: the interleaved file does not match its two "
                "streams: %s", pair->dependent, err);
    else if (scattered(pair))
        finding(v, 0, "clip %s: its video is stored in %zu separate pieces; "
                "players may freeze or skip there",
                pair->dependent, video_pieces(pair, &back));

    PfSsifPlan plan;
    if (!current_plan(iso, pair, &plan)) {
        finding(v, 0, "clip %s: its chunk table does not fit its video, so "
                "the layout cannot be checked", pair->dependent);
        return;
    }
    size_t cuts = cuts_inside_chunks(s, ns, &plan);
    if (cuts)
        finding(v, 1, "clip %s: the interleaved file is cut inside a chunk at "
                "%zu places; players freeze there",
                pair->dependent, cuts);
    pf_ssif_plan_free(&plan);
}

/* Compare the clip's index with its plane messages. */
static void verify_index(const Iso *iso, const BdmvClipPair *pair,
                         const ClipMsgs *msgs, VerifyCount *v)
{
    uint16_t pid = dependent_pid(iso->bdmv, pair);
    size_t n = 0;
    uint32_t *spn = entry_points(iso, pair, pid, &n);
    if (!n) {
        finding(v, 0, "clip %s has no usable 3D entry-point table; reading is "
                "slower and planes cannot be added", pair->dependent);
        return;
    }
    if (full_scan) {
        /* The entry points must lead to exactly what a full read finds. */
        ClipMsgs sparse;
        memset(&sparse, 0, sizeof(sparse));
        M2ts *m = open_dependent(iso, pair, pid);
        int rc = index_entries(m, spn, n, &sparse, NULL, 0);
        m2ts_close(m);
        int same = rc == 1 && sparse.n == msgs->n;
        for (size_t i = 0; same && i < msgs->n; i++)
            same = sparse.v[i].len == msgs->v[i].len &&
                   memcmp(sparse.v[i].nal, msgs->v[i].nal,
                          msgs->v[i].len) == 0;
        if (rc == 1 && !same)
            finding(v, 1, "clip %s: its entry points do not lead to every "
                    "plane message", pair->dependent);
        else if (!same)
            finding(v, 0, "clip %s: its entry points do not match the plane "
                    "messages; planes cannot be added", pair->dependent);
        clip_msgs_clear(&sparse);
    } else if (!msgs->indexed) {
        finding(v, 0, "clip %s: its entry points do not match the plane "
                "messages; reading is slower and planes cannot be added",
                pair->dependent);
    }
    free(spn);
}

static void verify_playlist(const Iso *iso, const BdmvPlaylist *p,
                            VerifyCount *v)
{
    int lowest = -1, rate = -1, mixed_rate = 0;
    size_t dependents = 0;

    for (size_t c = 0; c < p->nclips; c++) {
        const BdmvClipPair *pair = &p->clips[c];
        if (!pair->dependent_m2ts)
            continue;
        dependents++;
        verify_interleave(iso, pair, v);
        verify_layout(iso, pair, v);
        const ClipMsgs *msgs = clip_msgs(iso, pair, NULL, 0);
        size_t invalid = 0;
        int lo = -1, hi = -1;
        for (size_t i = 0; i < msgs->n; i++) {
            const OfmdFields *f = &msgs->v[i].f;
            if (!msgs->v[i].valid) {
                invalid++;
                continue;
            }
            if (lo < 0 || f->planes < lo)
                lo = f->planes;
            if (f->planes > hi)
                hi = f->planes;
            if (rate >= 0 && f->frame_rate != rate)
                mixed_rate = 1;
            rate = f->frame_rate;
        }
        if (!msgs->n) {
            finding(v, 0, "clip %s has no 3D planes", pair->dependent);
            continue;
        }
        if (invalid)
            finding(v, 1, "clip %s: %zu of %zu plane messages are damaged",
                    pair->dependent, invalid, msgs->n);
        if (lo != hi)
            finding(v, 1, "clip %s: the plane count changes between %d and %d",
                    pair->dependent, lo, hi);
        if (lo >= 0 && (lowest < 0 || lo < lowest))
            lowest = lo;
        size_t units = 0, missing = without_priority(msgs, &units);
        if (missing)
            finding(v, 0, "clip %s: %zu of %zu plane messages are not in "
                    "priority packets; a player may show subtitles without "
                    "depth", pair->dependent, missing,
                    units);
        int video = clip_frame_rate(iso, pair);
        if (video && rate >= 0 && rate != video)
            finding(v, 0, "clip %s: the planes are marked with frame rate "
                    "code %d, the video has %d",
                    pair->dependent, rate, video);
        verify_index(iso, pair, msgs, v);
    }
    if (mixed_rate)
        finding(v, 1, "the plane frame rate changes within the playlist");
    if (!dependents)
        finding(v, 0, "no 3D video in this playlist");

    if (lowest >= 0) {
        if (p->plane_count != lowest)
            finding(v, 0, "the playlist declares %d plane(s), the video has %d",
                    p->plane_count, lowest);
        size_t ntracks = bdmv_subtitle_track_count(p);
        for (size_t t = 0; t < ntracks; t++) {
            size_t at = 0;
            if (!bdmv_subtitle_track_index(p, t, &at))
                continue;
            int plane = p->subs[at].offset_sequence;
            /* 0xff in the playlist means the track uses no plane. */
            if (plane >= lowest && plane != 0xff)
                finding(v, 1, "subtitle track %zu uses plane %d, which does "
                        "not exist", t, plane);
        }
    }

    if (!p->mpls_backup) {
        finding(v, 0, "the playlist has no backup copy");
    } else {
        size_t n = (size_t)udf_node_size(p->mpls);
        int same = udf_node_size(p->mpls_backup) == n;
        uint8_t *a = (uint8_t *)xmalloc(n + 1), *b = (uint8_t *)xmalloc(n + 1);
        if (same)
            same = udf_node_read(iso->udf, p->mpls, 0, a, n) == 0 &&
                   udf_node_read(iso->udf, p->mpls_backup, 0, b, n) == 0 &&
                   memcmp(a, b, n) == 0;
        if (!same)
            finding(v, 0, "the backup copy of the playlist differs");
        free(a);
        free(b);
    }
}

/* Check the plane data of the selected playlists without changing anything. */
static int iso_verify(const Iso *iso, const IsoRequest *req,
                      const PlaylistSel *sel)
{
    VerifyCount v;
    int first = 1;
    memset(&v, 0, sizeof(v));
    if (json_only) {
        printf("{\n  \"input\": ");
        json_str(stdout, req->input);
        printf(",\n  \"full_scan\": %s,\n  \"playlists\": [",
               full_scan ? "true" : "false");
    }
    for (size_t i = 0; i < bdmv_playlist_count(iso->bdmv); i++) {
        BdmvPlaylist *p = bdmv_playlist_at(iso->bdmv, i);
        if (!playlist_selected(p, sel) || (sel->all && !p->is_3d))
            continue;
        v.shown = 0;
        if (json_only) {
            printf("%s\n    {\n      \"id\": ", first ? "" : ",");
            json_str(stdout, p->id);
            printf(",\n      \"findings\": [");
        } else {
            printf("Playlist %s\n", p->id);
            fflush(stdout);
        }
        first = 0;
        verify_playlist(iso, p, &v);
        if (json_only)
            printf("%s]\n    }", v.shown ? "\n      " : "");
        else if (!v.shown)
            printf("  no problems found\n");
    }
    if (json_only)
        printf("\n  ],\n  \"errors\": %d,\n  \"warnings\": %d\n}\n", v.errors,
               v.warnings);
    else
        printf("%d error(s), %d warning(s)\n", v.errors, v.warnings);
    return v.errors ? 1 : 0;
}

/* ── entry point ───────────────────────────────────────────────────── */

int iso_run(const IsoRequest *req)
{
    Iso iso;
    int is_depth_edit = req->have_depth || req->have_min || req->have_max ||
                        req->have_interval || req->have_adjust ||
                        req->clear_plane || req->have_copy;
    int is_batch = req->nbatch > 0;
    int is_import = req->from_ofs != NULL || req->from_json != NULL;
    int writable = (req->nsub_plane > 0 || req->set_default_sub != NULL ||
                    is_depth_edit || is_batch || is_import) &&
                   !req->dry_run;
    full_scan = req->full_scan;
    scan_debug = req->debug;
    json_only = req->json_output;
    iso_open(&iso, req->input, writable);
    if (req->no_undo && writable) {
        if (pf_image_has_journal(iso.img))
            pf_fatal("'%s' has an undo file that would no longer fit after "
                     "this change; run -undo, or delete the .pf-undo file to "
                     "keep the earlier changes for good", req->input);
        pf_image_skip_undo(iso.img);
        undo_decided = 1;
    }

    int rc;

    PlaylistSel sel;
    resolve_selection(&iso, req, &sel);

    if (req->verify) {
        rc = iso_verify(&iso, req, &sel);
    } else if (req->list_playlists) {
        rc = iso_list_playlists(&iso, req);
    } else if (req->export_ofs || req->export_json) {
        if (req->export_ofs && req->export_json)
            pf_fatal("-export-ofs and -export-json cannot be combined");

        BdmvPlaylist *p = selection_single(&iso, req, &sel, "export");
        rc = req->export_ofs ? iso_export_ofs(&iso, req, p)
                             : iso_export_json(&iso, req, p);
    } else if (is_import) {
        rc = iso_import(&iso, req, &sel,
                        selection_single(&iso, req, &sel, "an import"));
    } else if (is_depth_edit || is_batch) {
        rc = iso_edit_planes(&iso, req, &sel);
    } else {
        if (req->nsub_plane || req->set_default_sub)
            rc = iso_set_sub_planes(&iso, req, &sel);
        else if (req->dump_sei)
            rc = iso_dump_sei(&iso, &sel);
        else if (req->list_subs)
            rc = iso_list_subs(&iso, req, &sel);
        else if (req->analyze)
            rc = iso_analyze(&iso, req, &sel);
        else
            pf_fatal("ISO input requires -analyze, -dump-sei, -list-subs, "
                     "-list-playlists, -set-sub-plane, -set-default-sub, "
                     "-depth, sweep options, -export-ofs or -export-json");
    }
    selection_free(&sel);

    if (req->io_stats) {
        fflush(stdout);
        pf_image_print_stats(iso.img);
    }

    iso_close(&iso);
    return rc;
}
