/*
 * ISO command entry point.
 *
 * The request carries the subset of command-line options that apply to an
 * image.
 */
#ifndef PF_ISOF_H
#define PF_ISOF_H

#include "bdmv.h"

typedef struct {
    UdfNode *ssif;
    UdfNode *base;
    UdfNode *dependent;
    UdfNode *clpi[4];
} IsoMuxFiles;

/* Check whether a single-clip fork output can replace the selected clip. */
int iso_validate_mux(PfImage *image, Bdmv *target, BdmvPlaylist *playlist,
                     PfImage *mux_image, Bdmv *mux_bdmv,
                     BdmvPlaylist *mux_playlist, char *err, size_t errcap);

/* Stage a muxed clip and its indexes, reusing unshared SSIF ranges.  The
 * source must be a separate image.  The caller must verify playlist sharing
 * and that the muxed streams preserve the target playlist's timing and
 * stream identities.  On failure discard the staged image; this does not
 * commit the image. */
int iso_stage_mux(PfImage *image, Udf *target, const IsoMuxFiles *dest,
                  Udf *source, const IsoMuxFiles *src,
                  char *err, size_t errcap);

/* One plane edit from a batch job. */
typedef struct {
    int plane;
    int mode;       /* 0 static, 1 sweep */
    int depth;
    int min_depth;
    int max_depth;
    int interval;
} IsoPlaneSpec;

typedef struct {
    const char *input;
    const char *report;
    const char *playlist;   /* NULL selects every 3D playlist */
    const char *export_ofs;
    const char *export_json;
    const char *const *sub_plane;
    int nsub_plane;
    const char *set_default_sub; /* NULL, or TRACK[=all|=forced] */
    int analyze;
    int verify;
    int no_undo;            /* write without an undo file */
    int json_output;
    int dump_sei;
    int list_subs;
    int list_playlists;
    int debug;
    int show_empty;
    int io_stats;
    int full_scan;
    int dry_run;
    int have_fps;
    int fps;
    int drop_frame;
    int have_adjust;
    int adjust;             /* added to every depth of the target planes */
    int clear_plane;
    int have_copy;
    int copy_from;
    const char *range;      /* START-END in frames or times, or NULL */
    int have_plane;
    int plane;
    int have_depth;
    int depth;
    int have_min;
    int min_depth;
    int have_max;
    int max_depth;
    int have_interval;
    int interval;
    const IsoPlaneSpec *batch;
    int nbatch;
    const char *from_ofs;
    const char *from_json;
    int have_override;
    int override_depth;
    const int *targets;
    int ntargets;
    int force;
} IsoRequest;

/* Run one ISO operation.  Returns the process exit code. */
int iso_run(const IsoRequest *req);

#endif /* PF_ISOF_H */
