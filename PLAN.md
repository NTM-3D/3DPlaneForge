# Standalone ISO plane insertion

## Status

Adding plane metadata to an ISO that has none is unavailable and is rejected
without changing the image. Existing plane edits and subtitle operations remain
available. Playback of a future standalone insertion is not yet verified.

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

- Build the v0.3 Windows executable and prepare its release changelog.
- Exclude local test scripts from version control and remove test-specific and
  unsupported ISO-insertion guidance from the README.
- Removed the external executable invocation and temporary mux-image workflow.
- Fail safely when adding metadata to an ISO without existing planes; retain
  dry-run inspection and existing-plane editing.
- Preserve the human-readable output and clean JSON modes.
- Windows build and focused tests pass. Rejected insertion preserved the
  original image hash and created no undo journal; existing-plane and subtitle
  regression checks passed (166 checks).

## Next steps

1. Trace the current insertion and repacketization paths against the fork source
   and the supplied original and working images. Document precise packet,
   timestamp, continuity, index, subtitle and interleave invariants, including
   the differences that caused playback and seeking failures.
2. Design a bounded-change algorithm: reuse valid packets and UDF extents,
   use existing stuffing or available space where safe, and rebuild only the
   affected regions when required. Define behavior when insufficient space or
   unsafe shared extents prevent an in-place update. Measure bytes read,
   rewritten and journaled; never substitute a full-disc copy or remux.
3. Implement OFMD generation and insertion directly, and update the affected
   packet timing, continuity, CPI/CLPI and UDF metadata according to the
   verified invariants. Preserve unrelated streams, playlists and menus.
   Handle multi-clip and shared-clip cases explicitly; reject cases that cannot
   be updated safely.
4. Add focused tests for fixed, sweep and imported depth values, clip
   boundaries, index entries, packet clocks and continuity, duplicate metadata,
   shared extents, failures, untouched data and exact undo. Compare all
   playback-relevant structures with the supplied working reference; retain
   measurements for large discs.
5. Run the existing analysis, subtitle, plane-edit and undo regressions. Build
   a sample ISO only after structural verification; the user performs playback
   and seeking tests. Do not claim playback success without that result.
6. Validate the POSIX build and behavior on Linux or macOS.
