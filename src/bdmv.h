/*
 * BDMV playlist, clip and subtitle model for Blu-ray images.
 *
 * The model exposes the information the ISO commands need: the playlists and
 * their PlayItems, the base/dependent clip pair of each PlayItem, the stream
 * tables of both views, and every subtitle track together with its assigned
 * 3D plane.  Byte offsets for editable playlist fields are absolute file
 * offsets so callers can patch an MPLS without re-serialising it.
 */
#ifndef PF_BDMV_H
#define PF_BDMV_H

#include "udf.h"

#include <stddef.h>
#include <stdint.h>

#define BDMV_ID_LEN 6

typedef enum {
    BDMV_STREAM_VIDEO = 0,
    BDMV_STREAM_AUDIO,
    BDMV_STREAM_PG,
    BDMV_STREAM_IG,
    BDMV_STREAM_TEXTST,
    BDMV_STREAM_OTHER
} BdmvStreamCategory;

typedef struct {
    uint16_t pid;
    uint8_t  entry_type;
    uint8_t  coding_type;
    uint8_t  is_secondary;
    uint8_t  frame_rate;    /* video: 1 23.976, 2 24, 3 25, 4 29.97, 6 50,
                               7 59.94; 0 when not known */
    BdmvStreamCategory category;
    char     language[4];
} BdmvStream;

typedef struct {
    char     id[BDMV_ID_LEN];
    UdfNode *clpi;
    uint8_t  application_type;
    uint8_t  clip_stream_type;
    uint32_t ts_recording_rate;
    uint32_t source_packets;
    size_t   source_packets_offset; /* absolute CLPI offset of the field */
    uint64_t presentation_start;
    uint64_t presentation_end;
    BdmvStream *streams;
    size_t   nstreams;
    BdmvStream *mvc_streams;
    size_t   nmvc_streams;
    uint32_t *extent_start;
    size_t   nextent_start;
    size_t   extent_start_offset;   /* absolute CLPI offset of entry 0 */
} BdmvClip;

typedef struct {
    char     clip_id[BDMV_ID_LEN];
    char     codec[5];
    uint8_t  connection_condition;
    uint32_t in_time;
    uint32_t out_time;
    BdmvStream *streams;
    size_t   nstreams;
    size_t   offset;
    size_t   clip_index;
    char     dependent_clip[BDMV_ID_LEN];
} BdmvPlayItem;

typedef struct {
    uint16_t pid;
    uint8_t  coding_type;
    uint8_t  is_pg;                 /* 0 = TextST */
    char     language[4];
    size_t   play_item;
    int      offset_sequence;       /* -1 for a 2D stream or no plane entry */
    int      stereo;
    int      top_as;
    int      bottom_as;
    int      ss_offset_sequence;    /* -1 when not a stereo PG stream */
    int      top_offset_sequence;
    int      bottom_offset_sequence;
    int      dialog_region_valid;
    size_t   plane_offset;          /* absolute MPLS offset of the plane byte */
    size_t   ss_plane_offset;       /* absolute MPLS offset of the SS plane byte */
} BdmvSubtitle;

typedef struct {
    char     base[BDMV_ID_LEN];
    char     dependent[BDMV_ID_LEN];
    int      has_ssif;
    int      dependent_separate;
    uint32_t base_packets;
    uint32_t dependent_packets;
    UdfNode *base_m2ts;
    UdfNode *dependent_m2ts;
    UdfNode *ssif;
} BdmvClipPair;

typedef struct {
    char     id[BDMV_ID_LEN];
    int      plane_count;
    int      is_3d;
    uint64_t duration_ticks;
    size_t   nmarks;
    char    *marks_key;             /* play item and time of every mark */
    UdfNode *mpls;
    UdfNode *mpls_backup;
    BdmvPlayItem *items;
    size_t   nitems;
    BdmvSubtitle *subs;
    size_t   nsubs;
    BdmvClipPair *clips;
    size_t   nclips;
    size_t  *plane_count_offsets;   /* absolute MPLS offsets of the fields */
    size_t  *plane_count_items;     /* play item of each of those fields */
    size_t   nplane_count_offsets;
    size_t   stn_ss_offset;
    size_t   subpath_ext_offset;
} BdmvPlaylist;

typedef struct Bdmv Bdmv;

/* Open the BDMV tree below an already opened UDF volume.  Missing or
 * unreadable playlists are skipped; a volume without any usable playlist is
 * a fatal error. */
Bdmv *bdmv_open(Udf *udf);
void bdmv_close(Bdmv *b);
/* Read every cached file entry again after udf_make_room. */
void bdmv_reload_nodes(Bdmv *b);

size_t bdmv_playlist_count(const Bdmv *b);
/* True only when all playlist references are represented by this model. */
int bdmv_playlist_inventory_complete(const Bdmv *b);
BdmvPlaylist *bdmv_playlist_at(Bdmv *b, size_t index);
BdmvPlaylist *bdmv_find_playlist(Bdmv *b, const char *id);
BdmvPlaylist *bdmv_main_playlist(Bdmv *b);

/* Clips are parsed on first use and cached for the lifetime of the model. */
BdmvClip *bdmv_find_clip(Bdmv *b, const char *id);

/* Interleaving table of a clip (CLPI extension 2.4).  The table gives the
 * source-packet start of every SSIF chunk.  bdmv_clip_chunk_count returns 0
 * when the clip has no table.  bdmv_clip_chunk_packets returns the length of
 * one chunk in source packets; the last chunk extends to source_packets. */
size_t bdmv_clip_chunk_count(const BdmvClip *clip);
int    bdmv_clip_chunk_packets(const BdmvClip *clip, size_t index,
                               uint32_t *packets);

const char *bdmv_stream_category_name(BdmvStreamCategory category);

/* Subtitle tracks.  Every PG/TextST occurrence keeps its own offset fields for
 * writing, but occurrences with the same PID are one track: the first one
 * owns the 0-based number.  The helpers below expose that numbering. */
size_t bdmv_subtitle_track_count(const BdmvPlaylist *p);
int    bdmv_subtitle_track_number(const BdmvPlaylist *p, size_t index);
int    bdmv_subtitle_track_index(const BdmvPlaylist *p, size_t track,
                                 size_t *index);

/* Title listing, ported from teaching-droid/tsMuxer's listDiscTitles() with
 * the playlist set restricted to dependent-view (3D) playlists.  Each entry
 * describes one playlist.  With all != 0 the left-out and too-short playlists
 * are appended after the titles, as that fork does for --all-playlists. */
typedef struct {
    char     id[BDMV_ID_LEN];
    size_t   playlist_index;
    int      number;        /* 1-based listing number, 0 before numbering */
    int      is_main;
    double   seconds;
    double   footage;
    size_t   chapters;
    size_t   clips;
    int      has_audio;
    int      is_3d;
    int      planes;
    size_t   subtitle_tracks;  /* distinct PIDs */
    char    *audio;         /* space-separated language codes */
    char    *note;          /* the fork's note, possibly empty */
    int      version_of;    /* 1-based main title, 0 when not a version */
    double  *version_parts; /* start, end pairs in seconds */
    char   **version_clips;
    size_t   nversion_parts;
} BdmvTitle;

typedef struct {
    BdmvTitle *titles;
    size_t     ntitles;
    int        main_titles;
    double     min_seconds;
    int        min_applied;
} BdmvTitles;

/* min_seconds is the fork's title minimum (120 seconds in tsMuxer). */
BdmvTitles *bdmv_titles(Bdmv *b, double min_seconds, int all);
void bdmv_titles_free(BdmvTitles *t);
BdmvPlaylist *bdmv_probable_playlist(Bdmv *b);

#endif /* PF_BDMV_H */
