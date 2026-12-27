/*
 * 64-bit random-access image I/O with staged writes and an undo journal.
 *
 * An ISO is treated as a flat byte image.  Callers above this layer work with
 * logical file offsets and physical image offsets; this module only moves
 * bytes and records originals before they are overwritten.
 */
#ifndef PF_IO_H
#define PF_IO_H

#include <stdio.h>
#include <stdint.h>
#include <stddef.h>

#define PF_SECTOR_SIZE 2048
#define PF_IO_CHUNK    1048576

typedef struct PfImage PfImage;

/* A contiguous logical range of a file backed by one physical range. */
typedef struct {
    uint64_t logical;
    uint64_t phys;
    uint64_t len;
} PfExtent;

/* Random-access view of a file described by an extent list. */
typedef struct {
    PfImage  *img;
    PfExtent *ext;
    int       n;
    uint64_t  size;
} PfFile;

/* New contents of an image range: bytes of a file, or of the image itself when
 * file is NULL.  All values are multiples of the sector size. */
typedef struct {
    uint64_t dst;
    uint64_t len;
    FILE    *file;
    uint64_t src;
} PfMove;

typedef struct {
    uint64_t bytes_read;
    uint64_t bytes_written;
    uint64_t sectors_written;
} PfIoStats;

PfImage *pf_image_open(const char *path, int writable);
void     pf_image_close(PfImage *img);

const char *pf_image_path(const PfImage *img);
uint64_t    pf_image_size(const PfImage *img);
uint64_t    pf_image_original_size(const PfImage *img);
int         pf_image_writable(const PfImage *img);

int pf_image_read(PfImage *img, uint64_t off, void *buf, size_t len);
int pf_image_write(PfImage *img, uint64_t off, const void *buf, size_t len);
/* Replace one whole sector whose current contents the caller has just read,
 * so the original is not fetched again. */
int pf_image_replace_sector(PfImage *img, uint64_t off, const void *buf,
                            const void *current);

/* Extend the image to new_size bytes.  new_size must be a multiple of the
 * sector size and larger than the current size.  The file itself is extended
 * when the buffered changes are committed. */
int pf_image_extend(PfImage *img, uint64_t new_size);

/* Stage a set of moves that happen at the same time: every image source is
 * read as the image looks before the call, staged edits included.  Targets
 * must not overlap each other and must lie inside the (extended) image.  The
 * data is copied at commit; until then reads already show the result.  Files
 * must stay open until the image is closed. */
int pf_image_move(PfImage *img, const PfMove *moves, size_t count);
/* Called while a commit copies moves; done reaches total at the end. */
typedef void (*PfWriteProgress)(uint64_t done, uint64_t total, void *ctx);
void pf_image_on_progress(PfImage *img, PfWriteProgress fn, void *ctx);
/* Close a file together with the image. */
void pf_image_own_file(PfImage *img, FILE *fp);

void pf_image_stats(const PfImage *img, PfIoStats *out);
void pf_image_print_stats(const PfImage *img);

int pf_image_has_changes(const PfImage *img);
size_t pf_image_pending_sectors(const PfImage *img);

/* Commit without an undo journal.  An interrupted commit then leaves a broken
 * image.  Refused at commit when the image already has a journal, because that
 * one could no longer restore it. */
void pf_image_skip_undo(PfImage *img);
/* 1 when the image has an undo journal. */
int pf_image_has_journal(const PfImage *img);
/* Free bytes where the image and its journal lie, UINT64_MAX if unknown. */
uint64_t pf_image_free_space(const PfImage *img);
/* Write the undo journal, then apply every buffered sector. */
int pf_image_commit(PfImage *img);

/* Build the journal path for an image. */
void pf_image_journal_path(const char *path, char *out, size_t cap);
/* Restore the image from its journal. */
int  pf_image_undo(const char *path);
/* Check the journal and the image and describe the undo; writes nothing. */
int  pf_image_undo_preview(const char *path);
/* The same without text on stdout; the journal's size details go to *sectors
 * and *orig_size. */
int pf_image_undo_quiet(const char *path, int dry_run, uint32_t *sectors,
                        uint64_t *orig_size);

/* ── extent-backed files ────────────────────────────────────────────── */
void pf_file_set(PfFile *f, PfImage *img, PfExtent *ext, int n, uint64_t size);
/* Position a stream 'back' bytes before its end; works past 2 GB. */
int  pf_seek_from_end(FILE *f, uint32_t back);
int  pf_file_read(PfFile *f, uint64_t off, void *buf, size_t len);
int  pf_file_write(PfFile *f, uint64_t off, const void *buf, size_t len);

/* Physical image range that backs a logical file range.  Returns 1 when the
 * range is contained in a single extent, 0 otherwise. */
int pf_file_map(const PfFile *f, uint64_t off, uint64_t len,
                uint64_t *phys, uint64_t *avail);

#endif /* PF_IO_H */
