# Standalone ISO plane insertion

## Status

Adding planes to an ISO that has none works, and plays with depth to the end on
a real player (2026-12-27). Growth and insertion share one rebuild.
The findings are in [TECHNICAL.md](TECHNICAL.md).

## Requirements

- One standalone executable: no external muxer or runtime dependency.
- Do not create a temporary ISO or remux the disc. Do not copy entire images or
  repeatedly move tens of gigabytes of unchanged data.
- Preserve menus, other playlists, clips, audio, subtitles and file identities.
  Support multiple clips and playlists without assuming fixed clip names.
- Write transactionally, provide exact undo, and reject unsafe layouts before
  changing the image. Do not enable a writer known to break playback.

## Findings

- New OFMD needs to be inserted at the correct video access units. The existing
  stream repacketizer, CPI_SS handling, UDF extent mapping and journal are
  relevant building blocks, but successful metadata insertion alone does not
  establish playable seeking.
- Playback and seeking also depend on transport arrival timestamps, PCR,
  continuity, entry-point indexes and interleaving. The supplied working ISO
  and the source of the specified teaching-droid/tsMuxer fork are references
  for determining the required behavior, not runtime dependencies.
- Existing plane edits and duplicate OFMD handling need to remain correct while
  new metadata is added. Real discs can contain multiple clips, playlists and
  shared file extents.

## Done

- Exclude local test scripts from version control and remove test-specific and
  unsupported ISO-insertion guidance from the README.
- Removed the external executable invocation and temporary mux-image workflow.
- Preserve the human-readable output and clean JSON modes.

- ISO commands read plane messages through the CPI_SS entry points. Analysis of
  the 2.3 GB sample reads 23 MiB instead of 961 MiB, and growing a plane reads
  1968 MiB instead of 4801 MiB.
- Requirement: 3D data must never shift against its base video.
- Growth used to put all extra data into the last SSIF chunk, which stored the
  3D data up to 709 ms late on a 10-minute clip. Now every chunk keeps its own
  packets and is filled with null packets to 32-packet blocks, like the original
  mux. Measured: 0 ms at all 146 chunk starts for growth and for insertion.
- Added packets no longer delay the arrival times of the rest of the clip.
  Packets right behind them arrive up to 1.7 ms later, then the original times
  return. PCR values match their arrival times throughout.
- Rebuilding compares every chunk start before and after, and refuses to write
  if one moved. `-verify` reports images that already have shifted data.
- Parts of the video stored at the end of the image made the player freeze every
  few seconds. Rebuilt video is now one unbroken run, and whatever lies behind
  it is moved to make room.
- `-verify` checks priority packets, layout, extent cuts and frame rate. Repairing
  discs is out of scope; 3D Blu-ray ISO Repair does that.
- The interleaved file is cut only between chunks. Cuts inside a chunk froze a
  full-size disc.
- The rules were compared with a survey of 304 real 3D images.
- Every plane message needs transport packets of its own with the
  transport_priority bit set, as tsMuxer writes them. Without them the player
  showed subtitles without depth. In-place edits keep the packets a disc has,
  so a disc muxed without the bit may still show no depth.

## Next steps

1. Add planes to clips whose 3D index does not match the video, or keep refusing.
2. Fewer and more sequential reads over a network. Never read in parallel: the
   images lie on spinning disks, where that only adds head movement. A film
   takes about 70 s to analyze and longer to verify, one small read at a time.
3. Reduce the journal: a rebuild that only shifts data could be undone by moving
   it back.
4. Confirm playback on more player models, and frame rates other than 23.976.
5. Validate the POSIX build and behavior on Linux or macOS.
