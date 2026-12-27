# Technical notes: 3D planes on Blu-ray

What a player needs before it shows subtitles in depth, and how 3DPlaneForge
writes it. Every statement carries its evidence:

- **player**: confirmed by playing an image on a real Blu-ray player
- **discs**: measured on a survey of real 3D disc images (see the end)
- **source**: read in the source code of the tsMuxer fork
  [teaching-droid/tsMuxer](https://github.com/teaching-droid/tsMuxer)
- **assumed**: plausible, but not proven

## The chain from depth to screen

Subtitles appear in depth only when every link is present. If one is missing,
the player shows them flat and reports nothing.

1. The dependent (MVC) video carries **plane messages** with a depth per frame.
2. Each message is sent in **priority packets** of its own.
3. The playlist says **how many planes** (offset sequences) there are.
4. The subtitle track is **bound to a plane** in the playlist's
   `STN_table_SS`. 0xff means no plane.
5. The disc's 3D index (`CPI_SS`) points at the right packets.
6. The 3D data arrives exactly beside its base video.

## Plane messages (OFMD)

A message is an SEI NAL of type 5 (user data) in the dependent view, inside an
MVC scalable nesting SEI. The block starts with the letters `OFMD`:

| Byte | Content |
| --- | --- |
| 0-3 | `OFMD` |
| 4 | 0x80 plus the frame rate code in the low 4 bits |
| 5-9 | time stamp (33 bits, 90 kHz, with marker bits) |
| 10 | number of planes (low 7 bits, 1-32) |
| 11 | number of frames (low 7 bits, 1-127) |
| 12-13 | 0x80, 0x00 |
| 14... | one byte per frame, plane after plane |

- Depth byte: bit 7 is the sign, bits 0-6 the size. 0x80 means empty.
- There is one message per GOP, in its first access unit. It covers all frames
  up to the next message. (discs)
- The time stamp equals the PTS of the video frame that carries it. (compared
  byte by byte with a tsMuxer remux)
- Order in the access unit: delimiter, subset SPS, PPS, the buffering period
  SEI (plain or nested), **the plane message**, other SEI, slices. (discs)
- Frame rate codes are those of the clip information: 1 = 23.976, 2 = 24,
  3 = 25, 4 = 29.97, 6 = 50, 7 = 59.94. Only 1 is confirmed. All surveyed discs
  use 1, including one 24 fps disc. tsMuxer never changes the code. New planes
  get the code of the video (assumed); an existing code is left alone.
- Some muxes hold a second, unused copy of the message. Edits change both so
  that they never disagree. New planes are written once.
- A depth byte can form a start code together with its neighbours, so the
  message must be escaped again after every edit.

## Cuts between extents

**A cut inside a chunk freezes playback at that spot.** (player)

An unbroken video of 37.6 GB still needs 36 extents. Cut at the largest possible
size, 1073739776 bytes, they ended inside chunks and even inside a 6144-byte
unit. The bytes, times and index were all correct, and the video was one
unbroken run, yet the player froze at every cut:

| Cut in the image | Freeze seen |
| --- | --- |
| 52:44 | 52:46 |
| 55:08 | 55:10 |
| 57:32 | about 57:30 |

Moving the cuts to chunk ends, without touching any video data, removed the
freezes at these places. It was found and first fixed with 3D Blu-ray ISO
Repair ("SSIF extent alignment").

- The original disc makes each cut before a chunk of 3D data, between two chunk
  pairs. The tool does the same.
- The `m2ts` views have one extent per chunk.
- Any other long file is cut at a multiple of 6144 bytes.
- A file that is moved keeps the cuts it had.
- A short sample does not show this: 2.3 GB have only two cuts.

## Priority packets

**This is what decides between depth and no depth.** (player)

- The message has transport packets of its own. No other NAL shares them, so
  the packets before and after are padded in the adaptation field.
- These packets have the `transport_priority` bit set: 0x20 in the second byte
  of the transport header.
- tsMuxer calls this priority data: `H264StreamReader::writeAdditionData`
  collects it, `TSMuxer::writeTSFrames` writes it. (source)
- 294 of the 297 surveyed discs with planes do this for every sampled message.
  (discs)

Two test images with the same depths, the same subtitle binding and the same
message contents showed it: without the bit the subtitles stayed flat, with it
they had depth. An unflagged second copy of the message did no harm.

## Layout on the disc

- `STREAM/NNNNN.m2ts` (base view), `STREAM/MMMMM.m2ts` (dependent view) and
  `STREAM/SSIF/NNNNN.ssif` are three views of the same sectors. The SSIF
  alternates one chunk of the dependent view with one of the base view.
- A chunk is a whole number of sectors and of aligned units (32 packets of 192
  bytes, 6144 bytes). Free space is filled with null packets (PID 0x1fff).
- **The interleaved video must be one run on the disc.** When every chunk had
  its last part at the end of the image, playback froze every few seconds. When
  only the end of the film was stored elsewhere, the last seconds were missing.
  As one unbroken run it played, skipped and ended correctly. (player)
- Commercial discs store the video in one to six pieces, always forwards: at
  the layer break or around small files. None of them jumps backwards. (discs)

## Timing and index

- 3D data must never move against its base video, not even by a few frames.
  Every chunk must still begin with the same video frame after an edit.
- Discs do not line the two views up exactly themselves. In 120 discs, 40 chunks
  each, 3D data lay up to 667 ms before and up to 333 ms after its base video;
  Titanic (disc 2) has it up to 1.5 s before. So an edit is compared with the
  disc as it was, never with an ideal of zero. (discs)
- Putting all added data into the last chunk moved the 3D data by up to 709 ms
  on a 10-minute clip. Each chunk must therefore take up its own growth.
- Each 192-byte packet starts with an arrival time (27 MHz, 30 bits). PCR values
  must match it. Added packets need at least 846 ticks each (48 Mbit/s).
- Continuity counters run per PID and must stay unbroken.
- `CPI_SS` in the clip information lists the first packets of the GOPs, but not
  always all of them: Titanic (disc 2) leaves out 44 of about 6000. The time
  stamps show where, and the tool reads those stretches completely. The
  chunk table and the packet count in the same file change too, in the main copy
  and in `BDMV/BACKUP`.

## File system (UDF 2.50)

- One file extent holds less than 1 GiB, so a long run needs several
  extents that follow each other directly. **An SSIF extent may end only where a
  chunk ends**, even when the next extent follows without a gap. (player) See
  [Cuts between extents](#cuts-between-extents).
- The metadata file and its mirror must describe the same tree. They are kept in
  one extent each, because some readers map only the first.
- The volume size is recorded in the partition, in the integrity descriptor and
  in both volume descriptor sequences. Anchors lie at sector 256 and at the end.

## How the tool uses this

**Depth edits** change only depth bytes in place. Nothing moves, and the packets
keep their flags. If a disc has no priority packets, the tool warns that the
player may show no depth.

**Adding planes** (first planes, or more than the disc has) rebuilds the
dependent clip:

1. The base video gives the GOP lengths, the clip information the frame rate.
   A GOP of more than 127 frames is refused.
2. The dependent stream is repacketized. Messages go into priority packets,
   times and counters are renewed, and each chunk is filled up on its own.
3. Every chunk start is compared with the original. A shift stops the edit.
4. The new SSIF is laid out as one run from where the old one started, and its
   extents are cut between chunk pairs.
5. Room is made behind it. Large files shift towards the end, small files and
   the UDF metadata go to the end, and the image is extended. Files that share
   sectors move together. If a fixed volume structure is in the way, the edit
   is refused.
6. Clip information, playlists, backups and file entries are updated.

All of it is one transaction. The original sectors go to the `.pf-undo` journal
before the image is written. A rebuild rewrites the whole interleaved video, so
the journal needs about as much space as that video. The user can leave the
journal out (`-no-undo`, or when asked). An interrupted write then cannot be
repaired.

**`-verify`** checks all of the above without writing:

| Finding | Kind |
| --- | --- |
| damaged messages, changing plane count | error |
| index does not match the stream | error or warning |
| subtitle bound to a plane that does not exist | error |
| SSIF does not match its two streams | error |
| SSIF is cut inside a chunk | error |
| chunk table does not fit the video | warning |
| 3D data more than 500 ms after its base video | warning |
| messages without priority packets | warning |
| video jumps backwards or lies in more than 16 pieces | warning |
| frame rate code differs from the video | warning |

The tool reports layout problems but does not repair discs; that is the job of 3D
Blu-ray ISO Repair.

## The survey

304 decrypted 3D images were read, without writing, on 2026-12-27. For each,
up to 25 GOP starts spread over the first 3D clip of the longest 3D playlist
were checked.

| Property | Result |
| --- | --- |
| Images with planes at the sampled places | 297 |
| Every sampled message in priority packets of its own | 294 |
| Some or none of them | 3 |
| Pieces of the interleaved video | 1: 232, 2: 66, 3: 5, 6: 1 |
| Backward jumps | 0 |
| Plane count | 32: 268, 1: 17, others 2-18 |
| Frame rate code | 1 on all of them |

The images include remuxes and some that were edited earlier, so this is not a
list of untouched commercial discs.

## Test on a full-size disc

Titanic (disc 2), 50 GB, 1955 files, 1761 chunks, video in three pieces, was grown
from 5 to 32 planes on a local copy:

- 4 min 41 s without an undo journal, 9 min 4 s with one (38 GB), on a disk that
  copies 230 MB/s; 36 GB rewritten, image 0.07 GB larger
- closing a gap moves the video behind it towards the start. Such parts are copied
  front first, the others end first, so nothing has to be saved on the side
- video in one run, all sampled messages in priority packets, no overlaps
- chunk timing at all 1761 chunks the same as before
- only the dependent stream, its clip information, the playlist and the two
  backups changed; `-undo` restored the image bit for bit, also
  when it was interrupted and run again

The first image froze at its extent cuts (see above). After the cuts were moved,
the freezes at the checked places were gone.

## Not proven

- Frame rate codes other than 1 in a plane message.
- How large a forward gap a player tolerates.
- Playback on more than one player model.
- Playback of a full-size disc from start to end after a rebuild.
