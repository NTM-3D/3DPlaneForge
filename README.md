# 3DPlaneForge

3DPlaneForge reads, analyses and writes 3D-plane offset-metadata (`OFMD`) in decrypted 3D Blu-ray ISO images and in raw MVC streams extracted from them, and interchanges that metadata with OFS 3D-Plane files and with plane JSON files.

## Building

With a C11 compiler on `PATH`:

```
build.bat                 # Windows convenience wrapper
```

or with `make`:

```
make
```

or manually:

```
windres src/version.rc -O coff -o src/version_rc.o
gcc -O2 -std=c11 -Wall -Wextra -o 3DPlaneForge_v0.4.1.exe \
    src/annexb.c src/ofmd.c src/ofs.c src/mvc.c src/progress.c src/jval.c \
    src/pjson.c src/pfio.c src/udf.c src/bdmv.c src/m2ts.c src/tswrite.c \
    src/isofs.c src/main.c src/version_rc.o
```

On Windows the result is `3DPlaneForge_v0.4.1.exe`, carrying a `VERSIONINFO` resource from `src/version.rc`; on POSIX it is `3dplaneforge`. `build.bat` needs `gcc` and `windres` on `PATH` (for example from w64devkit or MinGW-w64), or the `CC` and `RC` environment variables pointing to them.

The version is set only in `src/version.h`; the program, the Windows resource, the exe name and both build scripts read it from there.

## Usage

```
3dplaneforge [options] <input> [output]
```

Run with no arguments to print the built-in help.

### Analysis

| Option | Description |
| --- | --- |
| `-analyze` | show the 3D planes and their depth settings |
| `-json` | print machine-readable JSON for analysis, lists, undo or depth edits |
| `-dump-sei` | dump the first OFMD SEI NAL |
| `-report FILE` | write the analysis report as JSON to `FILE` |
| `-show-empty` | include all-zero planes in the report |

Human-readable output starts with the tool name, version and author. Analysis
shows each plane's type, frame count, minimum and maximum depth, and number of
depth changes in a table. ISO analysis also shows subtitle assignments in a
table. If the input has no 3D planes, the analysis says so. For scripts, `-json`
suppresses progress output and writes JSON to standard output; errors and
warnings still go to standard error. Use `-report FILE` instead of `-json`
to save an analysis report. For a stream without planes, the JSON report
includes `nal_counts`. `-debug` and `-dump-sei` retain detailed diagnostics.

### Writing

These patch an existing stream in place when it already contains OFMD, or insert new OFMD SEI NALs before the first video slice at every GOP boundary when it does not. In the latter case `-base-view <base.avc>` is required. The frame boundaries of the input are taken from its type-24 NALs, or from its AUD NALs when it holds none.

| Option | Description |
| --- | --- |
| `-base-view FILE` | base-view AVC elementary stream (GOP boundaries) |
| `-plane N` | plane index `0..31` |
| `-depth N` | fixed depth `-127..127`; depth `0` is not valid |
| `-min-depth N` `-max-depth N` `-interval N` | sweeping depth; `-interval 1` updates every frame |
| `-batch-job FILE` | JSON batch job (array of entries) |
| `-force` | overwrite the output file if it exists; also allow depth `0` |

Depth `0` marks an empty plane and is not a valid 3D-plane depth. Using it is reported as an error; with `-force` the affected frames are written as depth `+1` instead. The same rule applies to `-min-depth`/`-max-depth` and to the depths of a batch job.

```
3dplaneforge in.mvc out.mvc -plane 0 -depth 5 -base-view base.avc
3dplaneforge in.mvc out.mvc -plane 2 -min-depth -30 -max-depth 30 -interval 24
3dplaneforge in.mvc out.mvc -batch-job job.json
```

Batch job format:

```json
[
  { "type": "static", "plane": 0, "depth": 5 },
  { "type": "sweep",  "plane": 1, "min-depth": -30, "max-depth": 30, "interval": 24 }
]
```

### Export

Both formats are written with the same options; only the destination differs.

| Option | OFS | JSON |
| --- | --- | --- |
| `-export-ofs DIR` | `DIR/3D-Plane-NN.ofs` | |
| `-export-json PATH` | | a `.json` file holds every plane, a directory holds one `3D-Plane-NN.json` per plane |
| `-plane N` | export only plane `N` | export only plane `N` |
| `-fps N` | frame rate `1,2,3,4,6,7` | frame rate `1,2,3,4,6,7` |
| `-dropframe` | set the drop-frame flag (frame rate 4 only) | set the drop-frame flag (frame rate 4 only) |

Planes without depth data are left out of the export.

```
3dplaneforge in.mvc -export-ofs planes/ -fps 4 -dropframe
3dplaneforge in.mvc -export-ofs planes/ -plane 4
3dplaneforge in.mvc -export-json planes.json
3dplaneforge in.mvc -export-json planes/
```

### Import

Both formats are read with the same options; only the source differs.

| Option | OFS | JSON |
| --- | --- | --- |
| `-from-ofs PATH` | an OFS file or a directory of them | |
| `-from-json PATH` | | a `.json` file or a directory of them |
| `-plane SPEC` | choose the target plane(s) | choose the target plane(s) |
| `-override-depth N` | resolve frame-count mismatches | resolve frame-count mismatches |

When importing an OFS file without `-plane`, the plane id is taken from `guid[15]` inside the file. When importing a directory, `PATH/3D-Plane-NN.ofs` is loaded for each plane in ascending order; the same names are used for the JSON files of a directory.

The depth-0 rule of the writing options applies to imported planes as well: a plane that holds depth-0 frames is refused unless `-force` is given, and then those frames are written as depth `+1`.

The import `-plane` value accepts a single index (`5`), an inclusive range (`0-3`), a comma-separated list (`0,2,7`), or a combination (`0-3,7`). With no `-plane`, each file keeps the plane id from its GUID; with one target, files are assigned sequentially from that plane; with several targets, the count must equal the number of loaded files and they are assigned in order.

```
3dplaneforge in.mvc out.mvc -from-ofs planes/
3dplaneforge in.mvc out.mvc -from-ofs 3D-Plane-00.ofs -plane 12
3dplaneforge in.mvc out.mvc -from-ofs planes/ -plane 0-10
3dplaneforge in.mvc out.mvc -from-json planes.json
3dplaneforge in.mvc out.mvc -from-json planes/ -plane 0-10
```

### Conversion

Both formats are converted into each other, with the input path as the source and the output path as the destination.

| Option | Description |
| --- | --- |
| `-ofs-to-json` | convert the input OFS file or directory to plane JSON |
| `-json-to-ofs` | convert the input plane JSON to an OFS file or directory |

```
3dplaneforge planes/ -ofs-to-json planes.json
3dplaneforge planes.json -json-to-ofs planes/
```

The conversion is lossless: the OFS and the JSON form of a plane hold the same data.

### Blu-ray ISO input

A `.iso` input is read directly at its original offsets. The image must be
decrypted (AACS and BD+ images are refused) and seekable, which covers a local
file as well as an SMB or NFS mount.

3D planes can be edited, and also added to an ISO that has none. Adding planes
rebuilds the 3D video on the disc; [TECHNICAL.md](TECHNICAL.md) explains what a
player needs and how the tool writes it. For subtitles in depth, also assign the
subtitle track to a plane with `-set-sub-plane`.

| Option | Description |
| --- | --- |
| `-analyze` | show the selected playlist's planes and subtitle assignments |
| `-verify` | check the 3D planes and their indexes without changing the image |
| `-json` | print the result as JSON: analysis, lists, `-verify`, edits, imports and `-undo` |
| `-list-playlists` | list titles, playlists and durations |
| `-dump-sei` | dump the first OFMD SEI NAL of the selected playlist |
| `-list-subs` | list the selected playlist's subtitle tracks and their 3D planes |
| `-playlist ID[,ID...]\|all` | select playlists (default: the probable 3D playlist) |
| `-debug` | show additional diagnostics, including detailed subtitle fields |
| `-report FILE` | write a JSON analysis or subtitle report to `FILE` |
| `-show-empty` | include all-zero planes in the report |
| `-full-scan` | read whole 3D streams instead of their entry points |
| `-io-stats` | print image read/write counters to standard error |
| `-export-ofs DIR` | export the playlist's planes to `DIR/3D-Plane-NN.ofs` |
| `-export-json PATH` | export the playlist's planes as JSON |
| `-set-sub-plane TRACK=PLANE` | assign a PG subtitle track to a 3D plane (repeatable) |
| `-set-default-sub TRACK[=all\|=forced]` | mark a PG subtitle track as default |
| `-depth N -plane P` | set plane(s) `P` to depth `N` in place |
| `-min-depth N -max-depth N -interval N -plane P` | sweep plane(s) `P` in place |
| `-adjust-depth N -plane P` | add `N` to the existing depths of plane(s) `P` |
| `-clear-plane -plane P` | empty plane(s) `P` |
| `-copy-plane N -plane P` | copy plane `N` onto plane(s) `P` |
| `-range START-END` | limit one of the five edits above to some frames or a time span |
| `-batch-job FILE` | apply a JSON batch job in place |
| `-from-ofs PATH` | import an OFS file or directory in place |
| `-from-json PATH` | import plane JSON in place |
| `-override-depth N` | resolve an import frame-count mismatch with depth `N` |
| `-dry-run` | show what an edit or `-undo` would do, without writing |
| `-no-undo` | change the image without writing an undo file; use it only on a copy |
| `-undo` | restore the image from its `.pf-undo` journal |

Without `-playlist`, every command uses the probable playlist: the first title
in the 3D title list. `-list-playlists` shows that complete list and the reason
for each selection; add `-debug` for additional title details. A selection
accepts one five-digit id (or plain decimal), a comma-separated list, or `all`.
Analysis, listing, `-verify`, depth edits and batch jobs accept several
playlists; exports, imports, `-range` and `-set-default-sub` need exactly one.
For edits, `all` means every playlist that has 3D planes. When an image has no 3D
playlist, the probable playlist falls back to the main playlist.

```
3dplaneforge movie.iso -analyze
3dplaneforge movie.iso -analyze -json
3dplaneforge movie.iso -list-playlists
3dplaneforge movie.iso -list-subs
3dplaneforge movie.iso -list-subs -playlist 00001 -report subs.json
3dplaneforge movie.iso -analyze -playlist all -report all.json
3dplaneforge movie.iso -analyze -playlist 00001,00002
3dplaneforge movie.iso -list-subs -debug
3dplaneforge movie.iso -export-json planes.json
3dplaneforge movie.iso -export-ofs planes/ -playlist 00001 -fps 4 -dropframe
3dplaneforge movie.iso -set-sub-plane 0=5
3dplaneforge movie.iso -set-sub-plane 0=5 -set-sub-plane 1=6
3dplaneforge movie.iso -set-sub-plane 0=5 -playlist 00001 -dry-run
3dplaneforge movie.iso -set-default-sub 0
3dplaneforge movie.iso -set-default-sub 1=forced -playlist 00001 -dry-run
3dplaneforge movie.iso -plane 3 -depth 7
3dplaneforge movie.iso -plane 5 -min-depth -5 -max-depth 5 -interval 4
3dplaneforge movie.iso -plane 3 -depth 7 -playlist 00001 -dry-run
3dplaneforge movie.iso -batch-job batch.json
3dplaneforge movie.iso -from-json planes.json
3dplaneforge movie.iso -from-ofs planes/ -plane 4,5
3dplaneforge movie.iso -from-json planes.json -plane 4 -override-depth 7
3dplaneforge movie.iso -plane 0-3 -adjust-depth -2 -playlist all
3dplaneforge movie.iso -plane 5 -copy-plane 0
3dplaneforge movie.iso -plane 3 -depth 9 -range 0:10:00-0:12:30
3dplaneforge movie.iso -verify
3dplaneforge movie.iso -undo -dry-run
3dplaneforge movie.iso -undo
```

The JSON analysis report includes the OFMD frame rate as both its real value
and the stored code, for example `"frame_rate": "23.976 (1)"`. OFS and plane
JSON keep the numeric code, because that is what those formats store.

The subtitle table comes from the playlist's `STN_table_SS` extension. Every
PG track shows the 3D plane (`offset_sequence`) it is assigned to; TextST
tracks are listed but carry no plane assignment. Streams that share a PID are
one track even when several play items repeat them. By default, analyze and
`-list-subs` show only the track number, the language name with its code
(`English (eng)`) and the plane. `-debug` adds the PID, type, stereo, SS-plane
and offset-sequence fields.

A subtitle assignment names a track number, not a PID: `-set-sub-plane 0=5`.
Every underlying occurrence of that track's PID is patched in each selected
playlist, and one line is printed per changed track. The selected plane must be
defined by both `number_of_offset_sequences` and the dependent clip's OFMD
metadata. The playlist and its backup are patched through a sector journal, and
a stereo PG track also updates its SS plane. `-dry-run` prints the old and new
plane without writing. The journal is `<image>.pf-undo`; `-undo` restores every
recorded sector and then renames the journal to `.pf-undo.done`. The journal
identifies its image, and `-undo` refuses a different one. A missing
backup only warns; a backup with a different size is refused. Assignment
cannot be combined with analysis or export commands.

`-set-default-sub` uses the same 0-based track numbers as `-list-subs` and
writes the tsMuxer-compatible `SET_STREAM` navigation command immediately before
the selected playlist's `PlayPL` command. The track must be present in the
playlist's first play item. The mode defaults to `all`, which enables all
presentation-graphics elements; `=forced` selects forced elements only. The edit
replaces the last existing `SET_STREAM` command before `PlayPL`, keeping its
audio selector, or replaces a harmless no-blank command when there is none. It
patches one 12-byte command in `BDMV/MovieObject.bdmv` and in the backup, so the
image size does not change. The same journal and `-undo` path applies; a missing
backup only warns. Default selection needs exactly one playlist and cannot be
combined with analysis, export, depth, sweep, batch or import commands.

To read planes, the tool uses the disc's own index: it reads only the start of
every group of pictures (GOP), a few percent of the 3D stream. The time stamps
there prove that no plane message was missed. A stretch that the index leaves
out is read completely. If the index is absent or mostly wrong, or with `-full-scan`, the whole stream is read.

Depth editing rewrites the depth bytes of 3D planes in their OFMD SEI
messages. `P` is one plane or a list such as `0-3,7`. `-depth N` fills the plane with one value; `-min-depth`,
`-max-depth` and `-interval` sweep through the range in interval-sized runs and
reverse at each end, skipping depth 0. The edit uses the explicit playlist or
the probable playlist and applies `-plane` to that playlist. When the target plane
is already defined, only depth bytes change: the OFMD block and the image size
stay the same. A target plane above the current plane count grows the OFMD
layout to all 32 planes at once, so later additions are quick in-place edits:
the dependent view and SSIF are rebuilt, the image is extended, and every OFMD
message is raised together with the plane count of every playlist that plays the
clip. A clip shared by several selected playlists is changed once, and the tool
names other playlists that play an edited clip.

`-adjust-depth` moves existing depths. Empty frames stay empty, a depth never
becomes 0 (it stops at 1 or -1), and depths are held at -127..127 with a
warning. `-range` takes frame numbers from 0, both ends included (`100-250`),
or times from the start of the playlist's 3D video, without the end itself
(`0:01:00-0:02:30.5`). Leave out the end to continue to the last frame
(`5000-`).

`-verify` reports damaged plane messages, changing plane counts, an index that
does not match the planes, subtitles on missing planes, 3D data
stored more than 500 ms after its base video, plane messages without priority
packets, scattered 3D video, 3D video cut inside a chunk, an unexpected frame rate code, and a differing
backup playlist. It exits with 1 when it finds an error; warnings alone exit with 0.
With `-full-scan` it also compares the index with the complete stream.

`-verify` only reports. To fix the layout of a disc, use 3D Blu-ray ISO Repair.

A playlist without 3D planes gets 32 of them when a depth, batch or import
command names a plane. `-adjust-depth`, `-clear-plane`, `-copy-plane` and
`-range` need existing planes. Subtitles must then be assigned with `-set-sub-plane`.
`-fps`, `-dropframe` and an output path do not apply. Depth 0 marks an empty
plane and is rejected unless `-force` writes it as +1. `-dry-run` reports the
affected messages, frames and bytes without writing; a real edit uses the same
journal and `-undo` path as a subtitle assignment.

Large writes stage changed sectors in a temporary file before committing them.
The temporary file can require twice the changed-sector size, in addition to
the undo journal; insufficient temporary storage causes the write to fail.

When the metadata partition has to grow, 3DPlaneForge relocates the complete
metadata file into one new contiguous extent and writes its mirror immediately
after it. Both metadata file entries, the mapping and free ranges, the logical
volume integrity size table and both volume descriptor copies are updated in the
same journaled operation, and the anchors stay outside the partition. Keeping
all metadata in one extent matters because some readers map only the first
metadata extent.

Adding planes rewrites the interleaved 3D video as one unbroken run, because
players freeze when parts of it lie elsewhere. Files behind it are moved to make
room, so the image grows only by about the added data. Null packets fill each
chunk to its block size, so the 3D data stays exactly beside its base video. This
is checked before anything is written; a rebuild that would shift it is refused.
Expect the time of copying the whole video once, and **an undo journal about as
large as the video**. The rebuilt 3D stream is first written to the temporary
folder, which needs room for it: about 11 GB for a 50 GB disc. Before the image is
changed, the tool checks that its drive has room for the journal and the growth.

If the undo file would be larger than 1 GiB, the tool asks before it starts:
write it, go on without it, or cancel. Without it, writing is much faster (5
instead of 9 minutes for a 50 GB disc) and needs only the temporary file, but the change cannot be undone and **an interrupted
write leaves a broken image**, so use it only on a copy. `-no-undo` makes that
choice in advance. With `-json`, or when no one can answer (scripts, redirected
input), the undo file is always written. `-no-undo` is refused while the image
still has an undo file from an earlier change, because that file could no longer
restore it.

A batch job applies several fixed-depth or sweep entries in one pass. The
existing JSON batch format is used, for example:

```json
[
  { "type": "static", "plane": 3, "depth": 7 },
  { "type": "sweep", "plane": 5, "min-depth": -5, "max-depth": 5, "interval": 4 }
]
```

An import loads OFS or plane JSON into the image without writing a new stream.
Without `-plane`, each loaded plane keeps its file plane id. One `-plane` value
is the base of a consecutive range; a plane list must name exactly as many
targets as there are loaded planes. Imported depths must match the playlist's
total frame count: a mismatch is refused unless `-override-depth D` is given,
which pads a short plane with `D` or fills a long plane entirely with `D`. A
frame rate that differs from the OFMD frame rate only warns. Imports and batch
jobs use the explicit playlist or the probable playlist and follow the same rules as
`-depth`: an existing plane is patched in place, a higher plane grows the
layout, and a playlist without planes gets them. `-dry-run`
reports the change without writing, and the journal and `-undo` work as
described above.

Plane indexes and plane counts stop at 32 (planes 0..31). Requests for plane 32
or above are refused for depth, sweep, batch, import and subtitle assignment
before the image is read or written. Unchanged sectors are not journaled. `-undo` restores every
recorded sector and truncates the image back to the size recorded when the
journal was created.

### File formats

Plane JSON holds the same information as an OFS file, with the per-frame depths run-length encoded into segments. A path ending in `.json` names one file that holds every plane; any other path names a directory that holds one `3D-Plane-NN.json` file per plane.

```json
{
  "format": "3dplaneforge-planes",
  "version": 1,
  "frame_rate": 4,
  "drop_frame": false,
  "num_frames": 167955,
  "planes_details": {
    "4": {
      "plane_id": 4,
      "guid": "8f3c1a2b4d5e6f708192a3b4c5d6e7f8",
      "start_timecode": 0,
      "reserved": "00000000",
      "frame_rate": 4,
      "drop_frame": false,
      "num_frames": 167955,
      "segments": [
        { "start_frame": 0, "end_frame": 100, "depth": 1 },
        { "start_frame": 101, "end_frame": 167954, "depth": -7 }
      ]
    }
  }
}
```

The segments of a plane must cover its frames without a gap, and `end_frame` is inclusive. A plane is named by its plane id, which is also the last byte of its GUID. A file that holds no GUID gets a fresh one, and the GUID of a plane is not part of an OFMD block, so it is lost when metadata is written into an MVC stream and regenerated on the next export.

The frame rate and drop-frame flag of the file are the defaults of its planes; a plane may carry its own values, which is what keeps the conversion lossless when files of different frame rates are combined.

### Progress

A progress line is printed while analyzing, writing or exporting:

```
Analyzing:  63% [###############---------] 9.1 GB / 14.4 GB  142.0 MB/s
```

For ISO analysis, one indicator covers all unique clips in the selected
playlists. Progress is written to standard error and can be turned off with
`-quiet` or `-json`. `-h`/`-help` prints the built-in help and `-V`/`-version`
prints the version.

## Frame-count mismatch behaviour

A plane is written only when its frame count matches the MVC stream.

* Without `-override-depth`, a mismatch is reported and 3DPlaneForge exits with an error.
* With `-override-depth D`:
  * MVC longer than the plane data: the plane depth data is written first and the remaining frames are filled with depth `D`.
  * MVC shorter than the plane data: every frame of the plane is written as depth `D`.

## Format notes

* OFS 3D-Plane file: 41-byte header (signature `89 4F 46 53 0D 0A 1A 0A`, version `0100`, 16-byte GUID at offset 12, frame-rate and drop-frame nibbles at offset 28, four reserved bytes at offset 29, start timecode at offset 33, frame count at offset 37), then a little-endian `u64` length and one signed-magnitude depth byte per frame. Depth encoding: `0x80` = 0, `<0x80` = positive, `>0x80` = negative.
* Plane JSON: the same fields as an OFS file, with the depth bytes replaced by run-length encoded segments and the GUID kept as 32 hex digits.
* OFMD block: `"OFMD"` magic, frame-rate byte, plane and frame counts, then `planes * frames` depth bytes, wrapped in the nested SEI container used on Blu-ray. When the plane count grows, the nested and nesting SEI payload sizes are rewritten.
* Base view: parsed access-unit by access-unit (the first slice of each picture has `first_mb_in_slice == 0`), so both single-slice and multi-slice encodings are supported. GOP boundaries are the IDR pictures; each GOP becomes one OFMD message, split if it exceeds the 127-frame OFMD limit.
* Raw streams that already have planes: every message is changed where it stands. A GOP without a message, whether the stream holds both views or only the second one, gets a new one of the right length; planes that are not being edited are left empty in it. An imported plane file may cover all frames, or only the frames that had messages. A second copy of a message in the same picture gets the same depths and is not counted as extra frames.

## Source layout

| File | Contents |
| --- | --- |
| `src/pf.h` | shared types and declarations |
| `src/annexb.c` | Annex-B reader, RBSP/EBSP conversion |
| `src/pfio.c` | 64-bit image I/O, sector cache, undo journal |
| `src/udf.c` | UDF 2.50/2.60 reader and writer, making room for rebuilt video |
| `src/bdmv.c` | MPLS/CLPI parsing, playlists and subtitle tables |
| `src/m2ts.c` | M2TS source-packet demuxer and span mapping |
| `src/tswrite.c` | rebuilding transport streams, SSIF interleaving |
| `src/isofs.c` | ISO commands: analyze, verify, dump, list-playlists, list-subs, export, subtitle, depth, batch and import edits |
| `src/ofmd.c` | OFMD parsing/construction and SEI wrapping |
| `src/ofs.c` | OFS file reader/writer |
| `src/mvc.c` | scan, writers, plane sources, export/import |
| `src/progress.c` | progress reporting |
| `src/jval.c` | JSON value parser |
| `src/pjson.c` | plane JSON reader/writer |
| `src/main.c` | command-line interface and JSON batch parsing |
| `src/version.h` | the version number (single source) |
| `src/version.rc` | Windows `VERSIONINFO` resource |

## Credits

OFMD/OFS format details follow [OFSExtractor](https://github.com/TheGreatMcPain/OFSExtractor).
