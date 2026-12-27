/*
 * M2TS source-packet demuxer with physical span mapping.
 *
 * The demuxer walks 192-byte source packets over the extent list of one
 * stream file, filters a single PID, strips the transport and PES headers and
 * assembles Annex-B NAL units.  Every NAL carries a map from NAL offsets to
 * physical image offsets, so bytes can later be read or rewritten in place.
 */
#ifndef PF_M2TS_H
#define PF_M2TS_H

#include "pfio.h"

#include <stddef.h>
#include <stdint.h>

#define M2TS_PACKET_SIZE 192
#define M2TS_TS_SIZE     188

/* One physical run behind a byte range of a NAL.  phys is UINT64_MAX when the
 * stream has a hole at this position. */
typedef struct {
    size_t   off;       /* offset from the first NAL byte */
    uint64_t phys;      /* physical image offset */
    size_t   len;
} M2tsSpan;

typedef struct {
    const uint8_t *data;       /* NAL body, starting with the NAL header byte */
    size_t         len;
    int            nal_type;
    int            has_pts;
    int            has_dts;
    uint64_t       pts;        /* 90 kHz */
    uint64_t       dts;        /* 90 kHz */
    uint64_t       stream_offset;  /* logical offset of the first NAL byte */
    int            priority;       /* every packet of it has the
                                      transport_priority bit */
    M2tsSpan      *spans;
    size_t         nspans;
} M2tsNal;

typedef struct M2ts M2ts;

/* Open a stream view over an extent list.  The extent list is copied.  Size
 * is the logical stream length; pass 0 to use the end of the last extent. */
M2ts *m2ts_open(PfImage *img, const PfExtent *extents, size_t count,
                uint64_t size);
void m2ts_close(M2ts *m);

/* Select the PID whose NAL units are returned.  Resets the stream cursor. */
int m2ts_set_pid(M2ts *m, uint16_t pid);

/* Seek to a logical stream offset.  The offset is rounded down to a 192-byte
 * source-packet boundary and PES/NAL assembly restarts. */
int m2ts_seek(M2ts *m, uint64_t offset);

/* Limit each read to about 'bytes' and return a video slice as soon as its
 * header is buffered, without the rest of its data.  Meant for looking at the
 * start of an access unit after a seek; 0 restores whole NALs. */
void m2ts_set_window(M2ts *m, size_t bytes);

/* Fetch the next NAL of the selected PID.
 *   1  a NAL was returned
 *   0  end of stream
 *  -1  an image read failed
 * The returned data, spans and PTS/DTS stay valid until the next call. */
int m2ts_next_nal(M2ts *m, M2tsNal *out);

/* Reconstruct bytes [off, off+len) of a NAL from its physical spans. */
int m2ts_nal_read(PfImage *img, const M2tsNal *nal, size_t off, void *buf,
                  size_t len);

/* Last demux error, or NULL.  Valid until the next call. */
const char *m2ts_error(const M2ts *m);

#endif /* PF_M2TS_H */
