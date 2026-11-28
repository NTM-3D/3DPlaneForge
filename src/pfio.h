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

/* Extend the image to new_size bytes.  new_size must be a multiple of the
 * sector size and larger than the current size.  The file itself is extended
 * when the buffered changes are committed. */
int pf_image_extend(PfImage *img, uint64_t new_size);

void pf_image_stats(const PfImage *img, PfIoStats *out);
void pf_image_print_stats(const PfImage *img);

int pf_image_has_changes(const PfImage *img);
size_t pf_image_pending_sectors(const PfImage *img);

/* Write the undo journal, then apply every buffered sector. */
int pf_image_commit(PfImage *img);

/* Build the journal path for an image. */
void pf_image_journal_path(const char *path, char *out, size_t cap);
int  pf_image_undo(const char *path);

/* ── extent-backed files ────────────────────────────────────────────── */
void pf_file_set(PfFile *f, PfImage *img, PfExtent *ext, int n, uint64_t size);
int  pf_file_read(PfFile *f, uint64_t off, void *buf, size_t len);
int  pf_file_write(PfFile *f, uint64_t off, const void *buf, size_t len);

/* Physical image range that backs a logical file range.  Returns 1 when the
 * range is contained in a single extent, 0 otherwise. */
int pf_file_map(const PfFile *f, uint64_t off, uint64_t len,
                uint64_t *phys, uint64_t *avail);

#endif /* PF_IO_H */
