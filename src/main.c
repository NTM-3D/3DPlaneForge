/* 3DPlaneForge command line interface. */
#include "pf.h"
#include "pfio.h"
#include "isofs.h"

#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <ctype.h>

/* ═══════════════════════════════════════════════════════════════════════
 * Options
 * ═══════════════════════════════════════════════════════════════════════ */
typedef struct {
    const char *input;
    const char *output;
    const char *report;
    const char *base_view;
    const char *batch_job;
    const char *export_ofs;
    const char *from_ofs;
    const char *export_json;
    const char *from_json;
    const char *playlist;
    const char *sub_plane[64];
    int         nsub_plane;
    const char *set_default_sub;
    int ofs_to_json;
    int json_to_ofs;
    const char *plane_spec;

    int analyze, dump_sei, show_empty, force, dropframe, help, version, quiet;
    int list_subs, list_playlists, debug, io_stats, dry_run, undo, json_output, full_scan, verify, no_undo;

    int have_plane,   plane, plane_is_list;
    int have_depth,   depth;
    int have_min,     min_depth;
    int have_max,     max_depth;
    int have_interval, interval;
    int have_fps,     fps;
    int have_override, override_depth;
    int have_adjust, adjust, clear_plane, have_copy, copy_from;
    const char *range;
} Options;

static const char *USAGE =
"usage: 3dplaneforge [options] <input> [output]\n"
"\n"
"Inspect 3D Blu-ray images and video streams, adjust subtitle depth,\n"
"and import or export 3D-plane settings.\n"
"\n"
"analysis:\n"
"  -analyze                 show 3D planes and their depth settings\n"
"  -json                    print machine-readable JSON for analysis, lists or edits\n"
"  -dump-sei                show detailed 3D metadata for troubleshooting\n"
"  -list-subs               list subtitle tracks and their 3D planes\n"
"  -list-playlists          list every playlist with runtime and title notes\n"
"  -report FILE             write the analysis report as JSON to FILE\n"
"  -show-empty              include empty planes in the report\n"
"  -playlist ID[,ID...]|all select playlist(s) (default: probable 3D playlist)\n"
"  -set-sub-plane TRACK=PLANE reassign a PG subtitle track (repeatable)\n"
"  -set-default-sub TRACK[=all|=forced]\n"
"                           mark a subtitle track as default in the playlist\n"
"  -debug                   show detailed diagnostics\n"
"  -verify                  check the 3D planes of an ISO without changing it\n"
"  -no-undo                 do not write an undo file; use only on a copy\n"
"  -undo                    restore an image from its .pf-undo journal\n"
"\n"
"writing:\n"
"  -base-view FILE          base video (needed to add planes to a raw stream)\n"
"  -plane N                 plane index 0..31; ISO edits also take 0-3,7\n"
"  -depth N                 fixed depth -127..127 (0 is not valid)\n"
"  -min-depth N             sweep minimum depth -127..127 (0 is not valid)\n"
"  -max-depth N             sweep maximum depth -127..127 (0 is not valid)\n"
"  -interval N              sweep hold interval (>0; 1 updates every frame)\n"
"  -adjust-depth N          ISO: add N to the existing depths of the plane(s)\n"
"  -clear-plane             ISO: empty the plane(s) given with -plane\n"
"  -copy-plane N            ISO: copy plane N onto the plane(s) given with -plane\n"
"  -range START-END         ISO: change only these frames (100-250) or this\n"
"                           time span (0:01:00-0:02:30.5)\n"
"  -batch-job FILE          JSON batch job (array of entries)\n"
"  -force                   overwrite the output file; also allow depth 0\n"
"\n"
"export:\n"
"  -export-ofs DIR          export planes to 3D-Plane-NN.ofs files in DIR\n"
"  -export-json PATH        export planes to plane JSON; a .json file holds\n"
"                           every plane, a directory holds one file per plane\n"
"  -plane N                 with export, write only plane N\n"
"  -fps N                   frame rate for export: 1..4, 6 or 7\n"
"  -dropframe               mark exported planes as drop-frame (fps 4 only)\n"
"\n"
"import:\n"
"  -from-ofs PATH           import OFS file or directory into the output stream\n"
"                           or ISO image\n"
"  -from-json PATH          import plane JSON into the output stream or ISO\n"
"  -plane N|A-B|A,B,...     with import, choose the target plane(s)\n"
"  -override-depth N        depth -127..127 used to resolve frame mismatches\n"
"\n"
"conversion:\n"
"  -ofs-to-json             convert the input OFS file or directory to plane JSON\n"
"  -json-to-ofs             convert the input plane JSON to OFS file or directory\n"
"\n"
"misc:\n"
"  -io-stats                print image I/O counters to stderr\n"
"  -full-scan               read whole 3D streams instead of their entry points\n"
"  -dry-run                 validate without writing\n"
"  -quiet                   suppress progress output\n"
"  -h, -help                show this help\n"
"  -V, -version             show version\n";

/* ═══════════════════════════════════════════════════════════════════════
 * small helpers
 * ═══════════════════════════════════════════════════════════════════════ */
static int file_exists(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (f) { fclose(f); return 1; }
    return 0;
}

/* A raw write never replaces its own input, and replaces another file only
 * with -force. */
static void check_output(const Options *o)
{
    if (pf_same_file(o->input, o->output) ||
        (o->base_view && pf_same_file(o->base_view, o->output)))
        pf_fatal("the output must not be the input file: %s", o->output);
    if (file_exists(o->output) && !o->force)
        pf_fatal("output exists: %s (use -force)", o->output);
}

static long parse_int(const char *s, const char *what)
{
    char *end = NULL;
    errno = 0;
    long v = strtol(s, &end, 10);
    if (errno != 0 || end == s || *end != '\0')
        pf_fatal("invalid integer for %s: '%s'", what, s);
    return v;
}

static int is_plain_int(const char *s)
{
    if (*s == '+' || *s == '-') s++;
    if (!*s) return 0;
    for (; *s; s++)
        if (*s < '0' || *s > '9') return 0;
    return 1;
}

/* Parse a plane specification: a single index, a range "A-B", a list
 * "A,B,C", or any combination such as "0-3,7".  Returns the number of
 * plane indices produced. */
static int parse_plane_spec(const char *spec, int *out, int max)
{
    int n = 0;
    const char *s = spec;
    if (!*s)
        pf_fatal("empty plane list");
    while (*s) {
        char *end = NULL;
        errno = 0;
        long a = strtol(s, &end, 10);
        if (errno != 0 || end == s)
            pf_fatal("invalid plane list: '%s'", spec);
        s = end;
        long b = a;
        if (*s == '-') {
            s++;
            errno = 0;
            b = strtol(s, &end, 10);
            if (errno != 0 || end == s)
                pf_fatal("invalid plane range: '%s'", spec);
            s = end;
        }
        if (a > b) { long t = a; a = b; b = t; }
        if (a < 0 || b >= MAX_PLANE_COUNT)
            pf_fatal("plane %ld is out of range 0..%d", a < 0 ? a : b,
                     MAX_PLANE_COUNT - 1);
        for (long v = a; v <= b; v++) {
            if (n >= max)
                pf_fatal("plane list has more than %d entries", max);
            out[n++] = (int)v;
        }
        if (*s == ',') { s++; continue; }
        if (*s == '\0') break;
        pf_fatal("invalid plane list: '%s'", spec);
    }
    return n;
}

static void jstr(FILE *o, const char *s)
{
    fputc('"', o);
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        unsigned char c = *p;
        switch (c) {
        case '"':  fputs("\\\"", o); break;
        case '\\': fputs("\\\\", o); break;
        case '\n': fputs("\\n", o); break;
        case '\r': fputs("\\r", o); break;
        case '\t': fputs("\\t", o); break;
        case '\b': fputs("\\b", o); break;
        case '\f': fputs("\\f", o); break;
        default:
            if (c < 0x20) fprintf(o, "\\u%04x", c);
            else          fputc(c, o);
        }
    }
    fputc('"', o);
}

/* ═══════════════════════════════════════════════════════════════════════
 * analyze
 * ═══════════════════════════════════════════════════════════════════════ */
static void dump_sei(const char *path)
{
    FILE *fp = fopen(path, "rb");
    if (!fp) pf_fatal("cannot open '%s'", path);
    PfReader r;
    pf_reader_init(&r, fp);
    int found = 0;
    while (pf_reader_next(&r) == PF_NAL) {
        if (r.nal_type != NAL_SEI) continue;
        size_t rlen = 0;
        uint8_t *rbsp = ebsp_to_rbsp(r.nal + 1, r.nal_len - 1, &rlen);
        long idx = find_ofmd(rbsp, rlen);
        if (idx < 0) { free(rbsp); continue; }
        uint8_t hb = r.nal_len ? r.nal[0] : 0;
        printf("NAL header byte: 0x%02x  (nal_ref_idc=%d, type=%d)\n",
               hb, (hb >> 5) & 3, hb & 0x1f);
        printf("SEI NAL RBSP: %lu bytes, OFMD at offset %ld\n",
               (unsigned long)rlen, idx);
        size_t end = (size_t)idx + 20;
        if (end > rlen) end = rlen;
        for (size_t i = 0; i < end; i += 16) {
            printf("  %4lu: ", (unsigned long)i);
            for (size_t k = 0; k < 16 && i + k < end; k++) {
                if (k) putchar(' ');
                printf("%02x", rbsp[i + k]);
            }
            putchar('\n');
        }
        free(rbsp);
        found = 1;
        break;
    }
    pf_reader_free(&r);
    fclose(fp);
    if (!found)
        printf("No SEI NAL with OFMD found.\n");
}

static const char *nal_name(int nt)
{
    switch (nt) {
    case 1:  return "non-IDR slice";
    case 5:  return "IDR slice";
    case 6:  return "SEI";
    case 7:  return "SPS";
    case 8:  return "PPS";
    case 9:  return "AUD";
    case 14: return "prefix";
    case 15: return "subset SPS";
    case 20: return "MVC ext slice";
    case 24: return "type-24 (frame marker)";
    default: return "?";
    }
}

static int cmd_analyze(const Options *o)
{
    if (o->dump_sei) { dump_sei(o->input); return 0; }

    ScanResult sr;
    pf_scan(o->input, &sr);

    if (o->report || o->json_output) {
        FILE *out = stdout;
        if (o->report) {
            out = fopen(o->report, "w");
            if (!out) pf_fatal("cannot write '%s'", o->report);
        }
        fprintf(out, "{\n");
        fprintf(out, "  \"input\": ");
        jstr(out, o->input);
        fprintf(out, ",\n");
        fprintf(out, "  \"ofmd_messages\": %lld,\n", sr.ofmd_messages);
        fprintf(out, "  \"planes\": %d,\n", sr.planes);
        fprintf(out, "  \"plane_details\": {");
        int first = 1;
        for (int p = 0; p < sr.planes; p++) {
            PlaneStat *st = &sr.ps[p];
            int mn = st->have_minmax ? st->min : 0;
            int mx = st->have_minmax ? st->max : 0;
            const char *type = (mn == 0 && mx == 0) ? "empty"
                             : (mn == mx) ? "static" : "dynamic";
            if (!o->show_empty && strcmp(type, "empty") == 0)
                continue;
            if (!first) fprintf(out, ",");
            first = 0;
            fprintf(out, "\n    \"%d\": {\n", p);
            fprintf(out, "      \"type\": \"%s\",\n", type);
            fprintf(out, "      \"frames\": %lld,\n", st->frames);
            fprintf(out, "      \"min\": %d,\n", mn);
            fprintf(out, "      \"max\": %d,\n", mx);
            fprintf(out, "      \"changes\": %lld\n", st->changes);
            fprintf(out, "    }");
        }
        if (!first) fprintf(out, "\n  ");
        fprintf(out, "}");
        if (!sr.ofmd_messages) {
            fputs(",\n  \"nal_counts\": {", out);
            int first_count = 1;
            for (int nt = 0; nt < 32; nt++) {
                if (!sr.nal_counts[nt])
                    continue;
                fprintf(out, "%s\"%d\": %lld", first_count ? "" : ", ",
                        nt, sr.nal_counts[nt]);
                first_count = 0;
            }
            fputc('}', out);
        }
        fprintf(out, "\n}\n");
        if (o->report) {
            fclose(out);
            printf("Wrote %s\n", o->report);
        }
    } else {
        printf("File: %s\n", o->input);
        pf_print_plane_summary(stdout, &sr, o->show_empty);
        if (o->debug && sr.ofmd_messages) {
            printf("Details: %lld OFMD message(s), %d plane slots\n",
                   sr.ofmd_messages, sr.planes);
        }
        if (!sr.ofmd_messages) {
            puts("To add 3D planes, provide the base video with -base-view.");
            if (o->debug) {
                printf("\nVideo units: %lld\n", sr.nal_total);
                for (int nt = 0; nt < 32; nt++)
                    if (sr.nal_counts[nt])
                        printf("  type %2d (%s): %lld\n",
                               nt, nal_name(nt), sr.nal_counts[nt]);
            }
        }
    }
    scan_result_free(&sr);
    return 0;
}

/* ═══════════════════════════════════════════════════════════════════════
 * set / sweep
 * ═══════════════════════════════════════════════════════════════════════ */
static int cmd_set(const Options *o)
{
    if (o->plane_is_list)
        pf_fatal("-plane must be a single index for -depth");
    if (o->plane < 0 || o->plane >= MAX_PLANE_COUNT)
        pf_fatal("plane must be 0..%d", MAX_PLANE_COUNT - 1);
    if (o->depth < -MAX_OFFSET || o->depth > MAX_OFFSET)
        pf_fatal("depth must be -%d..%d", MAX_OFFSET, MAX_OFFSET);
    int depth = pf_depth_value(o->depth, o->force, "-depth");

    PlaneSource *sources[MAX_PLANES];
    memset(sources, 0, sizeof(sources));
    sources[o->plane] = src_static(depth);

    WriteStats st;
    memset(&st, 0, sizeof(st));
    pf_write_stream(o->input, o->output, sources, &st, o->base_view);
    src_free(sources[o->plane]);

    if (!o->json_output) {
        printf("Saved: %s\nPlane %d: depth %d\n", o->output, o->plane, depth);
        if (o->debug)
            printf("Details: %lld OFMD message(s) modified, %lld GOP(s) injected, "
                   "%lld plane(s) created\n", st.messages_modified,
                   st.injected_gops, st.planes_created);
        return 0;
    }
    printf("{\n");
    printf("  \"output\": ");
    jstr(stdout, o->output);
    printf(",\n");
    printf("  \"plane\": %d,\n", o->plane);
    printf("  \"depth\": %d,\n", depth);
    printf("  \"ofmd_modified\": %lld,\n", st.messages_modified);
    printf("  \"gops_injected\": %lld,\n", st.injected_gops);
    printf("  \"created\": %s\n", st.planes_created > 0 ? "true" : "false");
    printf("}\n");
    return 0;
}

static int cmd_sweep(const Options *o)
{
    if (o->plane_is_list)
        pf_fatal("-plane must be a single index for a sweep");
    if (o->plane < 0 || o->plane >= MAX_PLANE_COUNT)
        pf_fatal("plane must be 0..%d", MAX_PLANE_COUNT - 1);
    if (o->min_depth < -MAX_OFFSET || o->min_depth > MAX_OFFSET ||
        o->max_depth < -MAX_OFFSET || o->max_depth > MAX_OFFSET)
        pf_fatal("depths must be -%d..%d", MAX_OFFSET, MAX_OFFSET);
    int min_depth = pf_depth_value(o->min_depth, o->force, "-min-depth");
    int max_depth = pf_depth_value(o->max_depth, o->force, "-max-depth");
    if (min_depth > max_depth)
        pf_fatal("min depth %d is above max depth %d", min_depth, max_depth);
    if (o->interval <= 0)
        pf_fatal("interval must be > 0");

    ScanResult sr;
    pf_scan(o->input, &sr);
    long long tf;
    if (sr.ofmd_messages > 0) {
        tf = sr.total_frames + sr.gap_frames;
    } else {
        if (!o->base_view) {
            scan_result_free(&sr);
            pf_fatal("no 3D planes found; provide the base video with -base-view");
        }
        tf = pf_base_view_frames(o->base_view);
    }

    PlaneSource *sources[MAX_PLANES];
    memset(sources, 0, sizeof(sources));
    sources[o->plane] = src_sweep(min_depth, max_depth, o->interval);

    WriteStats st;
    memset(&st, 0, sizeof(st));
    pf_write_stream_pre(o->input, o->output, sources, &st, o->base_view, &sr);
    src_free(sources[o->plane]);
    scan_result_free(&sr);

    if (!o->json_output) {
        printf("Saved: %s\nPlane %d: depth %d to %d, changing every %d frame(s)\n",
               o->output, o->plane, min_depth, max_depth, o->interval);
        if (o->debug)
            printf("Details: %lld frames, %lld OFMD message(s) modified, "
                   "%lld GOP(s) injected, %lld plane(s) created\n",
                   tf, st.messages_modified, st.injected_gops, st.planes_created);
        return 0;
    }
    printf("{\n");
    printf("  \"output\": ");
    jstr(stdout, o->output);
    printf(",\n");
    printf("  \"plane\": %d,\n", o->plane);
    printf("  \"mode\": \"sweep\",\n");
    printf("  \"min_depth\": %d,\n", min_depth);
    printf("  \"max_depth\": %d,\n", max_depth);
    printf("  \"interval\": %d,\n", o->interval);
    printf("  \"total_frames\": %lld,\n", tf);
    printf("  \"ofmd_modified\": %lld,\n", st.messages_modified);
    printf("  \"gops_injected\": %lld,\n", st.injected_gops);
    printf("  \"created\": %s\n", st.planes_created > 0 ? "true" : "false");
    printf("}\n");
    return 0;
}

/* ═══════════════════════════════════════════════════════════════════════
 * batch
 * ═══════════════════════════════════════════════════════════════════════ */
typedef struct {
    int plane;
    int mode;      /* 0 static, 1 sweep */
    int depth;
    int min, max, interval;
} BatchEnt;

static int parse_batch(const char *path, BatchEnt *ents, int *out_n, int force)
{
    size_t len = 0;
    char *txt = pf_read_file(path, &len);
    const char *p = txt;
    if (len >= 3 && (unsigned char)p[0] == 0xEF &&
        (unsigned char)p[1] == 0xBB && (unsigned char)p[2] == 0xBF)
        p += 3;

    char err[128];
    Jv *root = json_parse(p, err, sizeof(err));
    if (!root || err[0]) {
        json_free(root);
        pf_fatal("batch job error: bad JSON: %s", err[0] ? err : "parse error");
    }
    if (root->t != JV_ARR)
        pf_fatal("batch job error: top-level must be an array");
    if (root->an == 0)
        pf_fatal("batch job error: need >= 1 entry");
    if (root->an > MAX_PLANE_COUNT)
        pf_fatal("batch job error: max %d entries", MAX_PLANE_COUNT);

    int seen[MAX_PLANES];
    memset(seen, 0, sizeof(seen));
    int n = 0;
    for (int i = 0; i < root->an; i++) {
        Jv *e = root->arr[i];
        if (e->t != JV_OBJ)
            pf_fatal("batch job error: entry %d is not an object", i + 1);
        Jv *t = jget(e, "type");
        if (!t || t->t != JV_STR)
            pf_fatal("batch job error: entry %d missing 'type'", i + 1);

        BatchEnt *be = &ents[n];
        memset(be, 0, sizeof(*be));

        if (strcmp(t->str, "static") == 0) {
            if (e->on != 3)
                pf_fatal("batch job error: entry %d must have keys type, plane, depth", i + 1);
            Jv *pl = jget(e, "plane"), *dp = jget(e, "depth");
            if (!pl || pl->t != JV_NUM) pf_fatal("batch job error: entry %d bad 'plane'", i + 1);
            if (!dp || dp->t != JV_NUM) pf_fatal("batch job error: entry %d bad 'depth'", i + 1);
            if (pl->num < 0 || pl->num >= MAX_PLANE_COUNT) pf_fatal("batch job error: entry %d plane out of range", i + 1);
            if (dp->num < -MAX_OFFSET || dp->num > MAX_OFFSET) pf_fatal("batch job error: entry %d depth out of range", i + 1);
            be->mode = 0;
            be->plane = (int)pl->num;
            be->depth = pf_depth_value((int)dp->num, force, "batch job depth");
        } else if (strcmp(t->str, "sweep") == 0) {
            if (e->on != 5)
                pf_fatal("batch job error: entry %d must have keys type, plane, min-depth, max-depth, interval", i + 1);
            Jv *pl = jget(e, "plane"), *mn = jget(e, "min-depth"),
               *mx = jget(e, "max-depth"), *iv = jget(e, "interval");
            if (!pl || pl->t != JV_NUM) pf_fatal("batch job error: entry %d bad 'plane'", i + 1);
            if (!mn || mn->t != JV_NUM) pf_fatal("batch job error: entry %d bad 'min-depth'", i + 1);
            if (!mx || mx->t != JV_NUM) pf_fatal("batch job error: entry %d bad 'max-depth'", i + 1);
            if (!iv || iv->t != JV_NUM) pf_fatal("batch job error: entry %d bad 'interval'", i + 1);
            if (pl->num < 0 || pl->num >= MAX_PLANE_COUNT) pf_fatal("batch job error: entry %d plane out of range", i + 1);
            if (mn->num < -MAX_OFFSET || mn->num > MAX_OFFSET ||
                mx->num < -MAX_OFFSET || mx->num > MAX_OFFSET)
                pf_fatal("batch job error: entry %d depth out of range", i + 1);
            if (iv->num < 1) pf_fatal("batch job error: entry %d interval < 1", i + 1);
            be->mode = 1;
            be->plane = (int)pl->num;
            be->min = pf_depth_value((int)mn->num, force, "batch job min-depth");
            be->max = pf_depth_value((int)mx->num, force, "batch job max-depth");
            be->interval = (int)iv->num;
        } else {
            pf_fatal("batch job error: entry %d bad type '%s'", i + 1, t->str);
        }

        if (seen[be->plane])
            pf_fatal("batch job error: entry %d duplicate plane %d", i + 1, be->plane);
        seen[be->plane] = 1;
        n++;
    }

    json_free(root);
    free(txt);
    *out_n = n;
    return 0;
}

static int cmd_batch(const Options *o)
{
    BatchEnt ents[MAX_PLANES];
    int n = 0;
    parse_batch(o->batch_job, ents, &n, o->force);


    ScanResult sr;
    pf_scan(o->input, &sr);
    if (sr.ofmd_messages == 0 && !o->base_view) {
        scan_result_free(&sr);
        pf_fatal("no 3D planes found; provide the base video with -base-view");
    }

    PlaneSource *sources[MAX_PLANES];
    memset(sources, 0, sizeof(sources));
    int planes[MAX_PLANES];
    for (int i = 0; i < n; i++) {
        sources[ents[i].plane] = ents[i].mode == 0
            ? src_static(ents[i].depth)
            : src_sweep(ents[i].min, ents[i].max, ents[i].interval);
        planes[i] = ents[i].plane;
    }

    WriteStats st;
    memset(&st, 0, sizeof(st));
    pf_write_stream_pre(o->input, o->output, sources, &st, o->base_view, &sr);
    scan_result_free(&sr);

    for (int i = 0; i < n; i++)
        src_free(sources[ents[i].plane]);

    /* bubble sort plane list */
    for (int i = 0; i < n; i++)
        for (int k = i + 1; k < n; k++)
            if (planes[k] < planes[i]) { int t = planes[i]; planes[i] = planes[k]; planes[k] = t; }

    if (!o->json_output) {
        printf("Saved: %s\nUpdated %d plane(s): ", o->output, n);
        for (int i = 0; i < n; i++)
            printf("%s%d", i ? ", " : "", planes[i]);
        putchar('\n');
        if (o->debug)
            printf("Details: %lld OFMD message(s) modified, %lld GOP(s) injected, "
                   "%lld plane(s) created\n", st.messages_modified,
                   st.injected_gops, st.planes_created);
        return 0;
    }
    printf("{\n");
    printf("  \"output\": ");
    jstr(stdout, o->output);
    printf(",\n");
    printf("  \"mode\": \"batch\",\n");
    printf("  \"entries\": %d,\n", n);
    printf("  \"planes\": [");
    for (int i = 0; i < n; i++) {
        if (i) printf(", ");
        printf("%d", planes[i]);
    }
    printf("],\n");
    printf("  \"ofmd_modified\": %lld,\n", st.messages_modified);
    printf("  \"gops_injected\": %lld,\n", st.injected_gops);
    printf("  \"created\": %s\n", st.planes_created > 0 ? "true" : "false");
    printf("}\n");
    return 0;
}

/* ═══════════════════════════════════════════════════════════════════════
 * argument parsing / main
 * ═══════════════════════════════════════════════════════════════════════ */
static int takes_value(const char *name)
{
    while (*name == '-') name++;
    static const char *with_val[] = {
        "report", "base-view", "batch-job", "plane", "depth",
        "min-depth", "max-depth", "interval", "export-ofs", "fps",
        "from-ofs", "override-depth", "export-json", "from-json",
        "playlist", "set-sub-plane", "set-default-sub", "adjust-depth",
        "copy-plane", "range", NULL
    };
    for (int i = 0; with_val[i]; i++)
        if (strcmp(name, with_val[i]) == 0) return 1;
    return 0;
}

static int json_requested(int argc, char **argv)
{
    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (arg[0] != '-' || !arg[1])
            continue;
        while (*arg == '-') arg++;
        const char *eq = strchr(arg, '=');
        size_t len = eq ? (size_t)(eq - arg) : strlen(arg);
        if (len == 4 && strncmp(arg, "json", 4) == 0)
            return 1;
        if (!eq && takes_value(arg) && i + 1 < argc)
            i++;
    }
    return 0;
}

int main(int argc, char **argv)
{
    if (!json_requested(argc, argv)) {
        printf(PF_NAME " v" PF_VERSION "\nNTM-3D\n\n");
        fflush(stdout);
    }
    if (argc < 2) {
        fputs(USAGE, stdout);
        return 0;
    }

    Options o;
    memset(&o, 0, sizeof(o));
    o.depth = o.min_depth = o.max_depth = o.override_depth = 0;

    const char *pos[4];
    int npos = 0;

    for (int i = 1; i < argc; i++) {
        char *a = argv[i];
        if (a[0] == '-' && a[1] != '\0') {
            /* An option token; leading dashes are not significant. */
            const char *nm = a;
            while (*nm == '-') nm++;
            if (*nm == '\0') {                 /* bare "-" */
                if (npos >= 4) pf_fatal("too many positional arguments");
                pos[npos++] = a;
                continue;
            }
            char name[64];
            const char *val = NULL;
            char *eq = strchr(nm, '=');
            if (eq) {
                size_t l = (size_t)(eq - nm);
                if (l >= sizeof(name)) pf_fatal("unknown option: %s", a);
                memcpy(name, nm, l); name[l] = '\0';
                val = eq + 1;
            } else {
                snprintf(name, sizeof(name), "%s", nm);
            }
            if (takes_value(name) && !val) {
                if (i + 1 >= argc) pf_fatal("option -%s requires a value", name);
                val = argv[++i];
            }

            if (strcmp(name, "analyze") == 0)          o.analyze = 1;
            else if (strcmp(name, "json") == 0)        o.json_output = 1;
            else if (strcmp(name, "dump-sei") == 0)    o.dump_sei = 1;
            else if (strcmp(name, "list-subs") == 0)   o.list_subs = 1;
            else if (strcmp(name, "list-playlists") == 0) o.list_playlists = 1;
            else if (strcmp(name, "debug") == 0)       o.debug = 1;
            else if (strcmp(name, "show-empty") == 0)  o.show_empty = 1;
            else if (strcmp(name, "io-stats") == 0)    o.io_stats = 1;
            else if (strcmp(name, "full-scan") == 0)   o.full_scan = 1;
            else if (strcmp(name, "dry-run") == 0)     o.dry_run = 1;
            else if (strcmp(name, "verify") == 0)      o.verify = 1;
            else if (strcmp(name, "undo") == 0)        o.undo = 1;
            else if (strcmp(name, "no-undo") == 0)     o.no_undo = 1;
            else if (strcmp(name, "force") == 0)       o.force = 1;
            else if (strcmp(name, "dropframe") == 0)   o.dropframe = 1;
            else if (strcmp(name, "quiet") == 0)       o.quiet = 1;
            else if (strcmp(name, "h") == 0 || strcmp(name, "help") == 0)     o.help = 1;
            else if (strcmp(name, "V") == 0 || strcmp(name, "version") == 0)  o.version = 1;
            else if (strcmp(name, "report") == 0)      o.report = val;
            else if (strcmp(name, "playlist") == 0)    o.playlist = val;
            else if (strcmp(name, "set-sub-plane") == 0) {
                if (o.nsub_plane >= (int)(sizeof(o.sub_plane) / sizeof(o.sub_plane[0])))
                    pf_fatal("too many -set-sub-plane options");
                o.sub_plane[o.nsub_plane++] = val;
            }
            else if (strcmp(name, "set-default-sub") == 0)
                o.set_default_sub = val;
            else if (strcmp(name, "base-view") == 0)   o.base_view = val;
            else if (strcmp(name, "batch-job") == 0)   o.batch_job = val;
            else if (strcmp(name, "export-ofs") == 0)  o.export_ofs = val;
            else if (strcmp(name, "from-ofs") == 0)    o.from_ofs = val;
            else if (strcmp(name, "export-json") == 0) o.export_json = val;
            else if (strcmp(name, "from-json") == 0)   o.from_json = val;
            else if (strcmp(name, "ofs-to-json") == 0) o.ofs_to_json = 1;
            else if (strcmp(name, "json-to-ofs") == 0) o.json_to_ofs = 1;
            else if (strcmp(name, "plane") == 0) {
                o.plane_spec = val; o.have_plane = 1;
                if (is_plain_int(val)) o.plane = (int)parse_int(val, "-plane");
                else                   o.plane_is_list = 1;
            }
            else if (strcmp(name, "depth") == 0)       { o.depth = (int)parse_int(val, "-depth"); o.have_depth = 1; }
            else if (strcmp(name, "min-depth") == 0)   { o.min_depth = (int)parse_int(val, "-min-depth"); o.have_min = 1; }
            else if (strcmp(name, "max-depth") == 0)   { o.max_depth = (int)parse_int(val, "-max-depth"); o.have_max = 1; }
            else if (strcmp(name, "interval") == 0)    { o.interval = (int)parse_int(val, "-interval"); o.have_interval = 1; }
            else if (strcmp(name, "adjust-depth") == 0) { o.adjust = (int)parse_int(val, "-adjust-depth"); o.have_adjust = 1; }
            else if (strcmp(name, "copy-plane") == 0)  { o.copy_from = (int)parse_int(val, "-copy-plane"); o.have_copy = 1; }
            else if (strcmp(name, "clear-plane") == 0) o.clear_plane = 1;
            else if (strcmp(name, "range") == 0)       o.range = val;
            else if (strcmp(name, "fps") == 0)         { o.fps = (int)parse_int(val, "-fps"); o.have_fps = 1; }
            else if (strcmp(name, "override-depth") == 0) { o.override_depth = (int)parse_int(val, "-override-depth"); o.have_override = 1; }
            else pf_fatal("unknown option: %s", a);
        } else {
            if (npos >= 4) pf_fatal("too many positional arguments");
            pos[npos++] = a;
        }
    }

    pf_quiet = o.quiet || o.json_output;

    if (o.json_output && (o.version || o.help))
        pf_fatal("-json is available for analysis, lists, undo and edits");
    if (o.version) return 0;
    if (o.help)    { fputs(USAGE, stdout); return 0; }

    if (npos >= 1) o.input  = pos[0];
    if (npos >= 2) o.output = pos[1];

    if (!o.input)
        pf_fatal("no input file given (try -help)");

    if (o.json_output && o.report)
        pf_fatal("-json cannot be combined with -report; use either console JSON or a report file");
    if (o.json_output &&
        (o.dump_sei || o.export_ofs || o.export_json ||
         (!pf_path_has_ext(o.input, ".iso") && (o.from_ofs || o.from_json)) ||
         o.ofs_to_json || o.json_to_ofs ||
         (!pf_path_has_ext(o.input, ".iso") && !o.analyze && !o.have_depth && !o.have_min && !o.have_max &&
          !o.have_interval && !o.batch_job)))
        pf_fatal("-json is available for analysis, lists, undo and edits");

    if (o.no_undo && (o.undo || !pf_path_has_ext(o.input, ".iso")))
        pf_fatal("-no-undo is for changes to a Blu-ray ISO");

    if (o.undo) {
        if (!pf_path_has_ext(o.input, ".iso"))
            pf_fatal("-undo requires a Blu-ray ISO input");
        if (o.analyze || o.verify || o.dump_sei || o.list_subs ||
            o.list_playlists || o.export_ofs || o.export_json || o.nsub_plane ||
            o.set_default_sub || o.have_depth ||
            o.have_min || o.have_max || o.have_interval || o.batch_job ||
            o.from_ofs || o.from_json || o.have_adjust || o.clear_plane ||
            o.have_copy)
            pf_fatal("-undo cannot be combined with other operations");
        if (o.json_output) {
            uint32_t sectors = 0;
            uint64_t size = 0;
            if (pf_image_undo_quiet(o.input, o.dry_run, &sectors, &size) != 0)
                return 1;
            printf("{\n  \"input\": ");
            jstr(stdout, o.input);
            printf(",\n  \"operation\": \"undo\",\n  \"dry_run\": %s,\n"
                   "  \"sectors\": %lu,\n  \"original_size\": %llu\n}\n",
                   o.dry_run ? "true" : "false", (unsigned long)sectors,
                   (unsigned long long)size);
            return 0;
        }
        return (o.dry_run ? pf_image_undo_preview(o.input)
                          : pf_image_undo(o.input)) == 0 ? 0 : 1;
    }

    if (pf_path_has_ext(o.input, ".iso")) {
        int is_export = (o.export_ofs != NULL || o.export_json != NULL);
        int is_sub = o.nsub_plane > 0;
        int is_default_sub = o.set_default_sub != NULL;
        int is_depth = o.have_depth;
        int is_sweep = o.have_min || o.have_max || o.have_interval;
        int is_batch = o.batch_job != NULL;
        int is_import = o.from_ofs != NULL || o.from_json != NULL;
        int nchange = !!o.have_adjust + !!o.clear_plane + !!o.have_copy;
        int is_write = is_sub || is_default_sub || is_depth || is_sweep ||
                       is_batch || is_import || nchange;

        if (o.base_view)
            pf_fatal("-base-view is for raw streams; an ISO contains its own "
                     "base video");
        if (o.ofs_to_json || o.json_to_ofs)
            pf_fatal("-ofs-to-json and -json-to-ofs do not take an ISO; use "
                     "-export-json or -export-ofs");
        if (nchange > 1 ||
            (nchange && (is_sub || is_default_sub || is_depth || is_sweep ||
                         is_batch || is_import)))
            pf_fatal("-adjust-depth, -clear-plane and -copy-plane cannot be "
                     "combined with each other or with other edits");
        if (o.range && !(nchange || is_depth || is_sweep))
            pf_fatal("-range applies to -depth, sweep options, -adjust-depth, "
                     "-clear-plane and -copy-plane");
        if (is_write && o.report)
            pf_fatal("-report applies to analysis and lists; use -json for "
                     "the result of an edit");
        if (!is_write && o.output)
            pf_fatal("unexpected argument '%s'; analysis and export of an ISO "
                     "take no output path", o.output);
        if (!is_export && !is_write && (o.have_fps || o.dropframe))
            pf_fatal("-fps/-dropframe apply to export only");

        if (o.verify && (o.analyze || o.dump_sei || o.list_subs ||
                         o.list_playlists || is_export || is_write || o.report))
            pf_fatal("-verify cannot be combined with other operations");
        if (o.no_undo && !is_write)
            pf_fatal("-no-undo needs an operation that changes the ISO");
        if (!(o.analyze || o.verify || o.dump_sei || o.list_subs || o.list_playlists ||
              is_export || is_write))
            pf_fatal("ISO input requires -analyze, -verify, -dump-sei, -list-subs, "
                     "-list-playlists, -set-sub-plane, -set-default-sub, "
                     "-depth, sweep options, -export-ofs or -export-json");

        if (is_write) {
            if (o.analyze || o.dump_sei || o.list_subs || o.list_playlists)
                pf_fatal("an ISO write cannot be combined with analysis commands");
            if (is_export)
                pf_fatal("an ISO write cannot be combined with export");
            if (o.output)
                pf_fatal("ISO writes modify the image in place; do not give an "
                         "output path");
        }

        if (o.list_playlists && is_export)
            pf_fatal("-list-playlists cannot be combined with export");
        if (o.export_ofs && o.export_json)
            pf_fatal("-export-ofs and -export-json cannot be combined");
        if (o.from_ofs && o.from_json)
            pf_fatal("-from-ofs and -from-json cannot be combined");
        if ((is_sub || is_default_sub) &&
            (is_depth || is_sweep || is_batch || is_import))
            pf_fatal("subtitle edits cannot be combined with depth edits");
        if (is_import && (is_depth || is_sweep || is_batch))
            pf_fatal("import cannot be combined with depth/sweep/batch options");
        if (is_depth && is_sweep)
            pf_fatal("-depth cannot be combined with sweep options");
        if (is_batch && (o.have_plane || o.have_depth || is_sweep))
            pf_fatal("-batch-job cannot be combined with manual plane/sweep options");

        if ((is_depth || is_sweep || nchange) && !o.have_plane)
            pf_fatal("-plane required with -depth, sweep options, "
                     "-adjust-depth, -clear-plane or -copy-plane");
        if (o.have_adjust && (o.adjust == 0 || o.adjust < -2 * MAX_OFFSET ||
                              o.adjust > 2 * MAX_OFFSET))
            pf_fatal("-adjust-depth must be -%d..%d and not 0",
                     2 * MAX_OFFSET, 2 * MAX_OFFSET);
        if (o.have_copy && (o.copy_from < 0 || o.copy_from >= MAX_PLANE_COUNT))
            pf_fatal("-copy-plane must be 0..%d", MAX_PLANE_COUNT - 1);
        if (is_depth) {
            if (o.depth < -MAX_OFFSET || o.depth > MAX_OFFSET)
                pf_fatal("depth must be -%d..%d", MAX_OFFSET, MAX_OFFSET);
        }
        if (is_sweep) {
            if (!o.have_min || !o.have_max || !o.have_interval)
                pf_fatal("sweep needs -min-depth -max-depth -interval");
            if (o.min_depth < -MAX_OFFSET || o.min_depth > MAX_OFFSET ||
                o.max_depth < -MAX_OFFSET || o.max_depth > MAX_OFFSET)
                pf_fatal("depths must be -%d..%d", MAX_OFFSET, MAX_OFFSET);
            if (o.interval <= 0)
                pf_fatal("interval must be > 0");
            if (o.min_depth > o.max_depth)
                pf_fatal("min depth %d is above max depth %d",
                         o.min_depth, o.max_depth);
        }
        if (is_write && (o.have_fps || o.dropframe))
            pf_fatal("-fps/-dropframe apply to export only");
        if (is_export && o.plane_is_list)
            pf_fatal("-plane for export must be a single index");
        if (is_export && o.have_fps && o.fps != 1 && o.fps != 2 && o.fps != 3 &&
            o.fps != 4 && o.fps != 6 && o.fps != 7)
            pf_fatal("-fps must be 1, 2, 3, 4, 6 or 7");
        if (o.have_override) {
            if (!is_import)
                pf_fatal("-override-depth is only valid with -from-ofs or "
                         "-from-json");
            if (o.override_depth < -MAX_OFFSET || o.override_depth > MAX_OFFSET)
                pf_fatal("-override-depth must be -%d..%d",
                         MAX_OFFSET, MAX_OFFSET);
        }

        int targets[MAX_PLANES];
        int ntargets = 0;
        if ((is_import || is_depth || is_sweep || nchange) && o.have_plane)
            ntargets = parse_plane_spec(o.plane_spec, targets, MAX_PLANE_COUNT);
        for (int i = 0; i < ntargets; i++) {
            for (int k = 0; k < i; k++)
                if (targets[k] == targets[i])
                    pf_fatal("plane %d is listed twice", targets[i]);
            if (o.have_copy && targets[i] == o.copy_from)
                pf_fatal("plane %d cannot be copied onto itself", targets[i]);
        }

        IsoPlaneSpec specs[MAX_PLANES];
        int nspec = 0;
        if (is_batch) {
            BatchEnt ents[MAX_PLANES];
            parse_batch(o.batch_job, ents, &nspec, o.force);
            for (int i = 0; i < nspec; i++) {
                specs[i].plane = ents[i].plane;
                specs[i].mode = ents[i].mode;
                specs[i].depth = ents[i].depth;
                specs[i].min_depth = ents[i].min;
                specs[i].max_depth = ents[i].max;
                specs[i].interval = ents[i].interval;
            }
        }

        IsoRequest req;
        memset(&req, 0, sizeof(req));
        req.input = o.input;
        req.report = o.report;
        req.playlist = o.playlist;
        req.export_ofs = o.export_ofs;
        req.export_json = o.export_json;
        req.sub_plane = o.sub_plane;
        req.nsub_plane = o.nsub_plane;
        req.set_default_sub = o.set_default_sub;
        req.analyze = o.analyze;
        req.verify = o.verify;
        req.no_undo = o.no_undo;
        req.json_output = o.json_output;
        req.dump_sei = o.dump_sei;
        req.list_subs = o.list_subs;
        req.list_playlists = o.list_playlists;
        req.debug = o.debug;
        req.show_empty = o.show_empty;
        req.io_stats = o.io_stats;
        req.full_scan = o.full_scan;
        req.dry_run = o.dry_run;
        req.have_fps = o.have_fps;
        req.fps = o.fps;
        req.drop_frame = o.dropframe;
        req.have_adjust = o.have_adjust;
        req.adjust = o.adjust;
        req.clear_plane = o.clear_plane;
        req.have_copy = o.have_copy;
        req.copy_from = o.copy_from;
        req.range = o.range;
        req.have_plane = o.have_plane;
        req.plane = o.plane;
        req.have_depth = is_depth;
        req.depth = is_depth ? pf_depth_value(o.depth, o.force, "-depth") : 0;
        req.have_min = is_sweep;
        req.min_depth = is_sweep ?
            pf_depth_value(o.min_depth, o.force, "-min-depth") : 0;
        req.have_max = is_sweep;
        req.max_depth = is_sweep ?
            pf_depth_value(o.max_depth, o.force, "-max-depth") : 0;
        req.have_interval = is_sweep;
        req.interval = is_sweep ? o.interval : 0;
        req.batch = is_batch ? specs : NULL;
        req.nbatch = nspec;
        req.from_ofs = o.from_ofs;
        req.from_json = o.from_json;
        req.have_override = o.have_override;
        req.override_depth = o.override_depth;
        req.targets = targets;
        req.ntargets = ntargets;
        req.force = o.force;
        return iso_run(&req);
    }

    if (o.nsub_plane)
        pf_fatal("-set-sub-plane requires a Blu-ray ISO input");
    if (o.set_default_sub)
        pf_fatal("-set-default-sub requires a Blu-ray ISO input");

    if (o.list_subs)
        pf_fatal("-list-subs requires a Blu-ray ISO input");
    if (o.list_playlists)
        pf_fatal("-list-playlists requires a Blu-ray ISO input");
    if (o.playlist)
        pf_fatal("-playlist requires a Blu-ray ISO input");
    if (o.have_adjust || o.clear_plane || o.have_copy || o.range)
        pf_fatal("-adjust-depth, -clear-plane, -copy-plane and -range require "
                 "a Blu-ray ISO input");
    if (o.verify)
        pf_fatal("-verify requires a Blu-ray ISO input");
    if (o.dry_run)
        pf_fatal("-dry-run requires a Blu-ray ISO input");
    if (o.full_scan)
        pf_fatal("-full-scan requires a Blu-ray ISO input");
    if (o.io_stats)
        pf_fatal("-io-stats requires a Blu-ray ISO input");

    if (o.analyze || o.dump_sei)
        return cmd_analyze(&o);

    if (o.export_ofs) {
        if (o.plane_is_list)
            pf_fatal("-plane for -export-ofs must be a single index");
        if (o.have_fps && o.fps != 1 && o.fps != 2 && o.fps != 3 &&
            o.fps != 4 && o.fps != 6 && o.fps != 7)
            pf_fatal("-fps must be 1, 2, 3, 4, 6 or 7");
        if (o.have_override)
            pf_fatal("-override-depth is only valid with -from-ofs");
        return cmd_export(o.input, o.export_ofs,
                          o.have_fps ? o.fps : 0, o.have_fps, o.dropframe,
                          o.have_plane, o.plane, o.force, o.debug);
    }

    if (o.export_json) {
        if (o.plane_is_list)
            pf_fatal("-plane for -export-json must be a single index");
        if (o.have_fps && o.fps != 1 && o.fps != 2 && o.fps != 3 &&
            o.fps != 4 && o.fps != 6 && o.fps != 7)
            pf_fatal("-fps must be 1, 2, 3, 4, 6 or 7");
        if (o.have_override)
            pf_fatal("-override-depth is only valid with -from-ofs or -from-json");
        return cmd_export_json(o.input, o.export_json,
                               o.have_fps ? o.fps : 0, o.have_fps, o.dropframe,
                               o.have_plane, o.plane, o.force, o.debug);
    }

    if (o.ofs_to_json) {
        if (o.have_plane || o.have_fps || o.dropframe || o.have_override)
            pf_fatal("-ofs-to-json takes no plane, fps or depth options");
        if (!o.output)
            pf_fatal("output path required with -ofs-to-json");
        return cmd_ofs_to_json(o.input, o.output, o.force);
    }

    if (o.json_to_ofs) {
        if (o.have_plane || o.have_fps || o.dropframe || o.have_override)
            pf_fatal("-json-to-ofs takes no plane, fps or depth options");
        if (!o.output)
            pf_fatal("output path required with -json-to-ofs");
        return cmd_json_to_ofs(o.input, o.output, o.force);
    }

    if (o.from_ofs || o.from_json) {
        if (!o.output)
            pf_fatal("output file required with -from-ofs/-from-json");
        check_output(&o);
        if (o.have_override &&
            (o.override_depth < -MAX_OFFSET || o.override_depth > MAX_OFFSET))
            pf_fatal("-override-depth must be -%d..%d", MAX_OFFSET, MAX_OFFSET);
        if (o.have_fps || o.dropframe)
            pf_fatal("-fps/-dropframe apply to export only");
        if (o.have_depth || o.have_min || o.have_max || o.have_interval ||
            o.batch_job)
            pf_fatal("import cannot be combined with depth/sweep/batch options");

        int targets[MAX_PLANES];
        int ntargets = 0;
        if (o.have_plane)
            ntargets = parse_plane_spec(o.plane_spec, targets, MAX_PLANE_COUNT);

        if (o.from_json)
            return cmd_import_json(o.input, o.output, o.from_json,
                                   o.have_override, o.override_depth,
                                   o.base_view, targets, ntargets, o.force, o.debug);
        return cmd_import(o.input, o.output, o.from_ofs,
                          o.have_override, o.override_depth, o.base_view,
                          targets, ntargets, o.force, o.debug);
    }

    if (!o.output)
        pf_fatal("output file required (try -help)");
    check_output(&o);

    if (o.batch_job) {
        if (o.have_plane || o.have_depth || o.have_min || o.have_max || o.have_interval)
            pf_fatal("-batch-job cannot be combined with manual plane/sweep options");
        return cmd_batch(&o);
    }

    if (o.have_depth) {
        if (!o.have_plane)
            pf_fatal("-plane required with -depth");
        if (o.have_min || o.have_max || o.have_interval)
            pf_fatal("-depth cannot be combined with sweep options");
        return cmd_set(&o);
    }

    if (o.have_min || o.have_max || o.have_interval) {
        if (!o.have_plane)
            pf_fatal("-plane required with sweep options");
        if (!o.have_min || !o.have_max || !o.have_interval)
            pf_fatal("sweep needs -min-depth -max-depth -interval");
        return cmd_sweep(&o);
    }

    pf_fatal("no operation requested: use -batch-job, -depth, sweep options, "
             "-export-ofs or -from-ofs");
    return 0;
}
