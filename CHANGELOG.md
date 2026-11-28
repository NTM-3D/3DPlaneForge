# Changelog

## v0.3 - 2026-11-28

### Added

- Blu-ray ISO analysis, playlist selection and listing, subtitle-track listing,
  OFS/JSON plane export and import, and subtitle plane/default-track editing.
- Fixed-depth, sweep, batch, and import edits for existing ISO plane metadata.
- Transactional ISO writes with an undo journal, including supported image
  growth when adding planes to an image that already contains plane metadata.
- JSON analysis reports and clearer playlist, subtitle, and progress output.

### Changed

- Requests to add plane metadata to an ISO that has none are safely rejected.
- Plane operations are limited to indexes 0 through 31.
- Existing plane edits and subtitle operations remain available.
