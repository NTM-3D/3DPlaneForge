/*
 * Read-only UDF 2.50/2.60 reader for Blu-ray images.
 *
 * The reader resolves paths through the volume descriptor sequence, the
 * metadata partition and the file set, then exposes each file as a list of
 * physical image extents.  All reads are bounded: a path lookup touches only
 * the directories and file entries on that path.
 */
#ifndef PF_UDF_H
#define PF_UDF_H

#include "pfio.h"

#include <stddef.h>
#include <stdint.h>

typedef struct Udf Udf;
typedef struct UdfNode UdfNode;

typedef struct {
    char     name[256];
    int      is_dir;
    uint16_t ref;
    uint32_t lbn;
} UdfDirEntry;

/* Open an image and read its volume structures.  Structural errors are fatal. */
Udf *udf_open(PfImage *img);
void udf_close(Udf *u);

const char *udf_volume_id(const Udf *u);
const char *udf_version(const Udf *u);
int         udf_is_encrypted(const Udf *u);
const char *udf_encryption_reason(const Udf *u);

/* Root directory.  The returned node belongs to the reader and must not be
 * freed.  Empty paths are not accepted by udf_lookup. */
UdfNode *udf_root(Udf *u);

/* Resolve a slash-separated path such as "BDMV/PLAYLIST/00000.mpls".
 * Returns NULL when the path does not exist. */
UdfNode *udf_lookup(Udf *u, const char *path);

void     udf_node_free(UdfNode *n);
int      udf_node_is_dir(const UdfNode *n);
uint64_t udf_node_size(const UdfNode *n);
const char *udf_node_name(const UdfNode *n);

/* Read a logical range of a file.  Returns 0 on success, -1 on bad bounds. */
int udf_node_read(Udf *u, const UdfNode *n, uint64_t off, void *buf, size_t len);

/* Physical extents backing the file, in logical order. */
const PfExtent *udf_node_extents(const UdfNode *n, size_t *count);

/* Directory contents.  The strict form rejects incomplete or ambiguous names
 * and unsupported compressed-Unicode encodings.  Free with udf_dir_free. */
int  udf_list(Udf *u, const UdfNode *dir, UdfDirEntry **out, size_t *count);
int  udf_list_strict(Udf *u, const UdfNode *dir, UdfDirEntry **out, size_t *count);
void udf_dir_free(UdfDirEntry *entries);

/* Refuse file entries referenced by more than one live directory entry.
 * The supplied nodes must each occur exactly once in the directory tree. */
int udf_check_unshared(Udf *u, UdfNode *const *nodes, size_t count,
                       char *err, size_t errcap);

/* Refuse physical overlaps between ranges and files other than allowed.
 * The caller must separately ensure allowed entries have no other links. */
int udf_check_data_unshared(Udf *u, const PfExtent *ranges, size_t nranges,
                            UdfNode *const *allowed, size_t nallowed,
                            char *err, size_t errcap);

/* Rewrite the allocation descriptors of a file entry so they describe the
 * physical byte ranges in ext.  Each range must be block aligned.  Descriptor
 * blocks needed for a long chain are allocated from the metadata partition,
 * which is extended when it has no free blocks.  The image must be writable. */
int udf_rewrite_file(Udf *u, UdfNode *n, const PfExtent *ext, size_t count,
                     uint64_t size, char *err, size_t errcap);

/* Append blocks to the image and the physical partition.  A 256-block anchor
 * area is reserved after the appended range; *offset receives the physical
 * byte offset of the new space.  The space itself is not written. */
int udf_append_data(Udf *u, uint64_t blocks, uint64_t *offset, char *err,
                    size_t errcap);

/* Result of udf_make_room.  Free moves with free(). */
typedef struct {
    PfMove  *moves;             /* for pf_image_move, together with the
                                   caller's own moves */
    size_t   nmoves;
    uint64_t extra;             /* image offset of the extra space */
    uint64_t shifted;           /* bytes of large files that move along */
    size_t   relocated;         /* runs of small files moved out of the way */
} UdfRoom;

/* Clear the image range start..start+size for the files in own, whatever lies
 * there now: other films are shifted towards the end, small files and the UDF
 * metadata go to the end, and the image is extended as needed.  'extra' bytes
 * are reserved as well.  Descriptors are updated here; the caller passes the
 * moves to pf_image_move with its own ones and rewrites its own files.
 * Other open nodes must be refreshed with udf_node_reload.  Refuses when the
 * own files share data with others or fixed volume structures are hit. */
int udf_make_room(Udf *u, UdfNode *const *own, size_t nown, uint64_t start,
                  uint64_t size, uint64_t extra, UdfRoom *out, char *err,
                  size_t errcap);

/* Longest extent the tool writes: whole aligned units of 6144 bytes, so a long
 * stream is never cut inside one. */
#define UDF_LONGEST_EXTENT (UINT64_C(524286) * 2048)

/* Read a file entry again after its data may have moved. */
void udf_node_reload(Udf *u, UdfNode *n);

/* Allocate metadata blocks.  *ref receives the partition reference and *lbn a
 * block list that the caller frees with free().  The image is extended when the
 * metadata partition has no free blocks. */
int udf_alloc_meta_blocks(Udf *u, size_t count, int *ref, uint32_t **lbn,
                          char *err, size_t errcap);

#endif /* PF_UDF_H */
