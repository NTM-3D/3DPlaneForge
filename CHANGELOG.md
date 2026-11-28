# Changelog

## v0.3 - 2026-11-28

### Added

- Blu-ray ISO support: analyze discs, select and list playlists, and inspect
  subtitle tracks and their plane assignments.
- Subtitle editing to assign tracks to planes and select the default subtitle
  track.
- Plane export and import in OFS and JSON formats, plus fixed-depth, sweep, and
  batch edits of plane metadata in ISO images.
- Journaled ISO writes with undo, including supported image growth when adding
  planes to an image that already contains plane metadata.
- JSON analysis reports and playlist diagnostics.

### Limitations

- ISO editing requires existing plane metadata; adding metadata to an ISO with
  no planes is unsupported.
- Plane indexes are limited to 0 through 31.
