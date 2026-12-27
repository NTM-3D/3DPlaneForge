/*
 * Dependent-view TS repacketizer.
 *
 * The writer walks the 192-byte source packets of one clip, groups the
 * transport packets of one PID into PES units, and lets a callback replace a
 * PES payload. An unchanged PES keeps its TS payload; a changed PES is
 * repacketized with the original PES header, timestamps and adaptation
 * fields. Packets of every other PID keep their place. M2TS arrival
 * timestamps are shifted when expansion would make the output clock run
 * backward.
 */
#ifndef PF_TSWRITE_H
#define PF_TSWRITE_H

#include "pfio.h"

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define PF_TS_SRC_PACKET 192
#define PF_TS_PACKET     188

/* Part of a PES payload that is sent in transport packets of its own, with
 * the transport_priority bit set.  Players find the 3D plane messages that
 * way.  len is 0 when there is none. */
typedef struct {
    size_t start;
    size_t len;
} PfTsRange;

/* One PES unit of the selected PID.  elementary starts after the PES header
 * and contains Annex-B bytes. */
typedef struct {
    uint16_t       pid;
    const uint8_t *elementary;
    size_t         elementary_len;
    uint64_t       packet_index;   /* first source packet in the clip */
    int            has_pts;
    int            has_dts;
    uint64_t       pts;            /* 90 kHz */
    uint64_t       dts;            /* 90 kHz */
    PfTsRange     *priority;       /* a transform may store here the part of
                                      its new payload that needs priority
                                      packets.  May be NULL. */
} PfTsPes;

/* Replace one PES payload.  Return 0 to keep the original packets, 1 after
 * storing a new buffer in *out and its size in *out_len, or -1 on error.
 * The writer frees *out after a successful call. */
typedef int (*PfTsTransform)(const PfTsPes *pes, uint8_t **out,
                             size_t *out_len, void *ctx);

/* Report the output packet index corresponding to a selected-PID PES start. */
typedef void (*PfTsPositionMap)(uint64_t input_packet, uint64_t output_packet,
                               void *ctx);

typedef struct {
    uint64_t packets_in;
    uint64_t packets_out;
    uint64_t pes_seen;
    uint64_t pes_changed;
} PfTsStats;

/* One chunk of the SSIF interleave sequence.  view is 'B' for the base view or
 * 'D' for the dependent view; offset and bytes locate the chunk in that view's
 * source stream. */
typedef struct {
    char     view;
    uint32_t index;
    uint64_t offset;
    uint64_t bytes;
} PfSsifChunk;

/* Chunk sequence shared by an SSIF, its base view and its dependent view.
 * base_bytes and dependent_bytes are the total view lengths in bytes. */
typedef struct {
    PfSsifChunk *chunks;
    size_t       count;
    uint64_t     base_bytes;
    uint64_t     dependent_bytes;
    char         first;
} PfSsifPlan;

/* Build the interleave sequence from the CLPI chunk tables.  Chunk lengths are
 * in source packets.  Equal table lengths alternate; a table with a single
 * chunk may be followed by the remaining chunks of the other view. */
int pf_ssif_plan_build(const uint32_t *base_packets, size_t nbase,
                       const uint32_t *dependent_packets, size_t ndependent,
                       char first, PfSsifPlan *out, char *err, size_t errcap);
void pf_ssif_plan_free(PfSsifPlan *plan);

/* Detect whether the SSIF starts with the base or the dependent view by
 * comparing the PIDs of its first source packets with each view.  Both views
 * share the PAT and PMT packets, so a single packet is not enough.  Returns
 * 'B', 'D', or 0 when neither view matches. */
char pf_ssif_detect_order(PfImage *img, const PfExtent *ssif_ext, size_t nssif,
                          const PfExtent *base_ext, size_t nbase,
                          const PfExtent *dependent_ext, size_t ndependent,
                          char *err, size_t errcap);

/* Build the SSIF extent list for a plan.  base_ext and dependent_ext describe
 * the physical layout of the two view streams in logical order.  The result is
 * in SSIF logical order, references the view data and merges physically
 * contiguous runs.  Free *out with free(). */
int pf_ssif_extents(const PfSsifPlan *plan, const PfExtent *base_ext,
                    size_t nbase, const PfExtent *dependent_ext,
                    size_t ndependent, PfExtent **out, size_t *nout,
                    char *err, size_t errcap);

/* Map a view of one SSIF to an identical logical SSIF stored elsewhere.
 * The reference and destination extent lists must cover the same length and
 * contain no holes or overlapping physical ranges.  Free *out with free(). */
int pf_ssif_remap_view(const PfExtent *reference, size_t nreference,
                       const PfExtent *destination, size_t ndestination,
                       const PfExtent *view, size_t nview,
                       PfExtent **out, size_t *nout, char *err, size_t errcap);

/* Require both views to partition the SSIF physical ranges exactly once. */
int pf_ssif_validate_views(const PfExtent *ssif, size_t nssif,
                           const PfExtent *base, size_t nbase,
                           const PfExtent *dependent, size_t ndependent,
                           char *err, size_t errcap);

/* Require the selected PID's PES timestamp sequence to match exactly. */
int pf_ts_compare_pes_times(PfImage *left, const PfExtent *left_ext,
                            size_t nleft, uint64_t left_size,
                            PfImage *right, const PfExtent *right_ext,
                            size_t nright, uint64_t right_size, uint16_t pid,
                            char *err, size_t errcap);

/* Compare elementary PES bytes independently of transport packet boundaries. */
int pf_ts_compare_pes_payload(PfImage *left, const PfExtent *left_ext,
                              size_t nleft, uint64_t left_size,
                              PfImage *right, const PfExtent *right_ext,
                              size_t nright, uint64_t right_size, uint16_t pid,
                              char *err, size_t errcap);

/* Interleaving chunks of the clip being rebuilt, in source packets.  Every
 * input packet stays in its own chunk: a chunk that grew is filled up to a
 * multiple of 32 packets with null packets, as a disc muxer does, so no later
 * chunk moves against its base video.  new_len receives the new lengths; the
 * last one is left without filling. */
typedef struct {
    const uint32_t *old_len;
    uint32_t       *new_len;
    size_t          n;
} PfTsChunks;

/* Repacketize a clip described by an extent list.  pid selects the elementary
 * stream to rebuild; every other packet is copied.  chunks and err may be
 * NULL. */
int pf_ts_repacketize(PfImage *img, const PfExtent *extents, size_t count,
                      uint64_t size, uint16_t pid, FILE *out,
                      PfTsTransform transform, void *ctx,
                      PfTsPositionMap position_map, void *position_ctx,
                      const PfTsChunks *chunks,
                      PfTsStats *stats, char *err, size_t errcap);

#endif /* PF_TSWRITE_H */
