/*
 * --timeline: write an OpenTimelineIO file that places the original files where
 * they belong. Kdenlive imports it as a new project; nothing is re-encoded.
 */
/* in frames.  in: where in the file the clip begins;  media: its whole length
   (0 while it is the same as len) */
typedef struct { int file, track; long start, len, in, media; } Item;

static int keep_camera_sound;     /* do not cut it where a recorder plays   */
#define MIN_PIECE 6               /* frames; shorter slivers are dropped    */

/* The next stretch of [*from, end) where `taken` has no sound. 0 when done. */
static int next_uncovered(const Item *taken, int n, long *from, long end, long *to)
{
    for (int again = 1; again;) {
        again = 0;
        for (int i = 0; i < n; i++)
            if (taken[i].start <= *from && *from < taken[i].start + taken[i].len) {
                *from = taken[i].start + taken[i].len;
                again = 1;
            }
    }
    if (*from >= end) return 0;
    *to = end;
    for (int i = 0; i < n; i++)
        if (taken[i].start > *from && taken[i].start < *to) *to = taken[i].start;
    return 1;
}

/* path as written into the timeline: relative to its folder when possible */
static void media_url(const char *path, const char *dir, char *url, size_t n)
{
    char *full = realpath(path, NULL);
    const char *p = full ? full : path;
    size_t d = strlen(dir);
    if (!strncmp(p, dir, d) && (p[d] == '/' || p[d] == '\\'))
        snprintf(url, n, "%s", p + d + 1);
    else if (!strncmp(p, "/mnt/", 5) && p[5] && p[6] == '/')   /* WSL drive */
        snprintf(url, n, "%c:%s", p[5] - 'a' + 'A', p + 6);
    else
        snprintf(url, n, "%s", p);
    for (char *c = url; *c; c++)
        if (*c == '\\') *c = '/';
    free(full);
}

static void json_string(FILE *f, const char *s)
{
    fputc('"', f);
    for (; *s; s++) {
        if (*s == '"' || *s == '\\') fputc('\\', f);
        if ((unsigned char)*s >= 32) fputc(*s, f);
    }
    fputc('"', f);
}

static void json_range(FILE *f, long start, long len, double fps)
{
    fprintf(f, "{\"OTIO_SCHEMA\":\"TimeRange.1\","
               "\"start_time\":{\"OTIO_SCHEMA\":\"RationalTime.1\",\"rate\":%g,\"value\":%ld},"
               "\"duration\":{\"OTIO_SCHEMA\":\"RationalTime.1\",\"rate\":%g,\"value\":%ld}}",
            fps, start, fps, len);
}

static int by_start(const void *a, const void *b)
{
    long x = ((const Item *)a)->start, y = ((const Item *)b)->start;
    return (x > y) - (x < y);
}

/* one OTIO track: the items with this track number, gaps in between.
   The items must be sorted by start. */
static void write_track(FILE *f, const Item *item, int n, int track, const char *name,
                        const char *kind, const char *dir, double fps, int *first)
{
    fprintf(f, "%s\n{\"OTIO_SCHEMA\":\"Track.1\",\"kind\":\"%s\",\"name\":\"%s\",\"children\":[",
            *first ? "" : ",", kind, name);
    *first = 0;
    long at = 0;
    const char *sep = "";
    for (int i = 0; i < n; i++) {
        const File *m = &files[item[i].file];
        if (item[i].track != track) continue;
        if (item[i].start > at) {
            fprintf(f, "%s\n {\"OTIO_SCHEMA\":\"Gap.1\",\"source_range\":", sep);
            json_range(f, 0, item[i].start - at, fps);
            fputc('}', f);
            sep = ",";
        }
        char url[4096];
        media_url(m->path, dir, url, sizeof url);
        fprintf(f, "%s\n {\"OTIO_SCHEMA\":\"Clip.2\",\"name\":", sep);
        json_string(f, base_name(m->path));
        fputs(",\"source_range\":", f);
        json_range(f, item[i].in, item[i].len, fps);
        fputs(",\"media_references\":{\"DEFAULT_MEDIA\":{\"OTIO_SCHEMA\":"
              "\"ExternalReference.1\",\"target_url\":", f);
        json_string(f, url);
        fputs(",\"available_range\":", f);
        json_range(f, 0, item[i].media ? item[i].media : item[i].len, fps);
        fputs("}},\"active_media_reference_key\":\"DEFAULT_MEDIA\"}", f);
        sep = ",";
        at = item[i].start + item[i].len;
    }
    fputs("]}", f);
}

/* video track the user chose per file, 1 = V1; 0 or no array = automatic */
static int *chosen_track, *chosen_when;

/* first track where [start, start + len) is free */
static int free_track(const Item *item, int n, long start, long len)
{
    for (int t = 0; ; t++) {
        int busy = 0;
        for (int i = 0; i < n && !busy; i++)
            busy = item[i].track == t && item[i].start < start + len &&
                   start < item[i].start + item[i].len;
        if (!busy) return t;
    }
}

/* The file is there already: ask whether to skip it or to number a new one.
   Existing files are never overwritten. Without a keyboard, skip. */
static int new_name(char *path, size_t n)
{
    if (access(path, F_OK)) return 1;
    printf("  %s already exists.\n", path);
    if (!isatty(STDIN_FILENO)) {
        printf("  skipped (nobody to ask)\n");
        return 0;
    }
    char base[4096], answer[32];
    snprintf(base, sizeof base, "%s", path);
    base[strlen(base) - 5] = 0;                      /* drop ".otio"        */
    for (int i = 1; ; i++) {
        snprintf(path, n, "%s (%d).otio", base, i);
        if (access(path, F_OK)) break;
    }
    for (;;) {
        printf("  [s]kip, or [n]ew file \"%s\"? ", base_name(path));
        fflush(stdout);
        if (!fgets(answer, sizeof answer, stdin) || *answer == 's' || *answer == 'S') break;
        if (*answer == 'n' || *answer == 'N') return 1;
    }
    printf("  skipped\n");
    return 0;
}

/* the items of one timeline, put on tracks the way they will be written */
typedef struct { Item *video, *audio; int nv, na, nvideo, naudio, nrec; } Arranged;

static Arranged arrange(Item *item, int n)
{
    Item *video = xmalloc((size_t)n * sizeof *video);
    Item *audio = xmalloc(((size_t)n * (size_t)n + 2 * (size_t)n + 1) * sizeof *audio);
    char *done = calloc((size_t)n + 1, 1);
    if (!done) exit(1);
    int nv = 0, na = 0, nvideo = 0, naudio = 0;
    qsort(item, (size_t)n, sizeof *item, by_start);

    /* longest first: this is the order of preference, both for V1 and for
       whose camera sound is heard */
    for (;;) {
        int best = -1;
        for (int i = 0; i < n; i++)
            if (!done[i] && files[item[i].file].is_video && (best < 0 || item[i].len > item[best].len))
                best = i;
        if (best < 0) break;
        done[best] = 1;
        video[nv] = item[best];
        video[nv++].track = -1;                              /* not placed */
    }

    /* clips the user put on a track go first, the latest choice before older
       ones; a clip that finds its track taken goes to the lowest free one */
    for (;;) {
        int best = -1;
        for (int i = 0; i < nv; i++)
            if (video[i].track < 0 && chosen_track && chosen_track[video[i].file] &&
                (best < 0 || chosen_when[video[i].file] > chosen_when[video[best].file]))
                best = i;
        if (best < 0) break;
        int want = chosen_track[video[best].file] - 1;
        for (int i = 0; i < nv; i++)
            if (video[i].track == want && video[i].start < video[best].start + video[best].len &&
                video[best].start < video[i].start + video[i].len)
                want = -1;
        video[best].track = want >= 0 ? want
                          : free_track(video, nv, video[best].start, video[best].len);
    }
    for (int i = 0; i < nv; i++) {
        if (video[i].track < 0)
            video[i].track = free_track(video, nv, video[i].start, video[i].len);
        if (video[i].track >= nvideo) nvideo = video[i].track + 1;
    }

    /* the recorders */
    for (int i = 0; i < n; i++) {
        if (files[item[i].file].is_video) continue;
        Item it = item[i];
        it.track = free_track(audio, na, it.start, it.len);
        if (it.track >= naudio) naudio = it.track + 1;
        audio[na++] = it;
    }
    int nrec = naudio;

    /* the camera sound: either only where nothing else is heard yet, on the
       same line, or complete on lines of its own. video[] is in priority order */
    for (int i = 0; i < nv; i++) {
        Item it = video[i];
        if (keep_camera_sound) {
            it.track += nrec;
            if (it.track >= naudio) naudio = it.track + 1;
            audio[na++] = it;
            continue;
        }
        long from = it.start, end = it.start + it.len, to;
        while (next_uncovered(audio, na, &from, end, &to)) {
            if (to - from >= MIN_PIECE) {
                audio[na++] = (Item){ it.file, 0, from, to - from, from - it.start, it.len };
                if (!naudio) naudio = 1;
            }
            from = to;
        }
    }
    qsort(video, (size_t)nv, sizeof *video, by_start);
    qsort(audio, (size_t)na, sizeof *audio, by_start);

    free(done);
    return (Arranged){ video, audio, nv, na, nvideo, naudio, nrec };
}

static void arranged_free(Arranged *a)
{
    free(a->video);
    free(a->audio);
}

static int write_otio(const char *path, const Arranged *t_, double fps)
{
    char *copy = strdup(path), *slash = strrchr(copy, '/');
#ifdef _WIN32
    char *back = strrchr(copy, '\\');
    if (back > slash) slash = back;
#endif
    if (slash) *slash = 0;
    char *dir = realpath(slash ? copy : ".", NULL);
    free(copy);
    FILE *f = dir ? fopen(path, "w") : NULL;
    if (!f) { perror(path); free(dir); return 0; }

    const Item *video = t_->video, *audio = t_->audio;
    int nv = t_->nv, na = t_->na, nvideo = t_->nvideo, naudio = t_->naudio, nrec = t_->nrec;

    fputs("{\"OTIO_SCHEMA\":\"Timeline.1\",\"name\":", f);
    json_string(f, base_name(path));
    fputs(",\"tracks\":{\"OTIO_SCHEMA\":\"Stack.1\",\"children\":[", f);
    int first = 1;
    char name[64];
    for (int t = 0; t < nvideo; t++) {
        snprintf(name, sizeof name, "video %d", t + 1);
        write_track(f, video, nv, t, name, "Video", dir, fps, &first);
    }
    for (int t = 0; t < naudio; t++) {
        if (!keep_camera_sound) snprintf(name, sizeof name, "audio %d", t + 1);
        else if (t < nrec) snprintf(name, sizeof name, "recorder %d", t + 1);
        else snprintf(name, sizeof name, "camera sound %d (mute)", t - nrec + 1);
        write_track(f, audio, na, t, name, "Audio", dir, fps, &first);
    }
    fputs("]}}\n", f);
    free(dir);
    return !fclose(f);
}

/* Start time taken from names like 20261226_213337 or 2026-12-26 21-57-45.
   Returns seconds, or NAN; style tells which kind of name it was. */
static double name_clock(const char *name, int *style)
{
    for (const char *p = name; *p; p++) {
        int y, mo, d, h, mi, se, n = 0;
        if (p > name && p[-1] >= '0' && p[-1] <= '9') continue;
        if (sscanf(p, "%4d%2d%2d_%2d%2d%2d%n", &y, &mo, &d, &h, &mi, &se, &n) == 6 && n == 15)
            *style = 0;
        else if (sscanf(p, "%4d-%2d-%2d %2d-%2d-%2d%n", &y, &mo, &d, &h, &mi, &se, &n) == 6 && n == 19)
            *style = 1;
        else continue;
        if (y < 2000 || mo < 1 || mo > 12 || d < 1 || d > 31 || h > 23 || mi > 59 || se > 59) continue;
        if (mo < 3) { y--; mo += 12; }              /* days since a fixed date */
        long days = 365L * y + y / 4 - y / 100 + y / 400 + (153 * (mo - 3) + 2) / 5 + d;
        return days * 86400.0 + h * 3600 + mi * 60 + se;
    }
    return NAN;
}

/*
 * Videos without matching sound are placed by the clock in their file name.
 * The matched videos of group 0 tell how that clock relates to the timeline.
 * pos[] gets their time by that clock, and by_clock[] is set.
 */
static void place_by_clock(const int *group, double *pos, char *by_clock)
{
    double *diff[2];
    int nd[2] = {0, 0}, style;
    diff[0] = xmalloc(nfiles * sizeof(double));
    diff[1] = xmalloc(nfiles * sizeof(double));
    for (size_t i = 0; i < nfiles; i++) {
        if (group[i] != 0 || !files[i].is_video) continue;
        double t = name_clock(base_name(files[i].path), &style);
        if (!isnan(t)) diff[style][nd[style]++] = t - pos[i];
    }
    for (size_t i = 0; i < nfiles; i++) {
        if (group[i] >= 0 || !files[i].is_video || !files[i].ok) continue;
        double t = name_clock(base_name(files[i].path), &style);
        if (isnan(t)) continue;
        int use = nd[style] ? style : !style;      /* prefer the same device  */
        if (!nd[use]) continue;
        pos[i] = t - median(diff[use], nd[use]);
        by_clock[i] = 1;
    }
    free(diff[0]); free(diff[1]);
}

/* Make the clips placed by clock touch their neighbours. Matched clips do not
   move: the sound decides where they are. Items must be sorted by start. */
static void close_gaps(Item *item, int n, const char *by_clock)
{
    long lo = LONG_MAX, min = LONG_MAX;
    for (int i = 0; i < n; i++)
        if (files[item[i].file].is_video && !by_clock[item[i].file] && item[i].start < lo)
            lo = item[i].start;
    if (lo == LONG_MAX) return;
    /* those before the first matched clip end where the next one starts */
    long edge = lo;
    int first_after = 0;
    while (first_after < n && item[first_after].start < lo) first_after++;
    for (int i = first_after - 1; i >= 0; i--)
        if (by_clock[item[i].file]) edge = item[i].start = edge - item[i].len;
    /* the others start where the video before them ends */
    for (int i = first_after; i < n; i++) {
        if (!by_clock[item[i].file]) continue;
        long end = lo;
        for (int k = 0; k < i; k++)
            if (files[item[k].file].is_video && item[k].start + item[k].len > end)
                end = item[k].start + item[k].len;
        item[i].start = end;
    }
    for (int i = 0; i < n; i++)
        if (item[i].start < min) min = item[i].start;
    for (int i = 0; i < n; i++) item[i].start -= min;
}

/*
 * Remove every stretch without video, from all tracks alike, so what remains
 * stays in sync.  A recording that runs through such a stretch is cut in two.
 * item[] is sorted by start and has room for n * (n + 1) entries.
 */
static int drop_dead_time(Item *item, int n)
{
    typedef struct { long from, to, at; } Span;  /* at: where it moves to   */
    Span *span = xmalloc((size_t)n * sizeof *span);
    int ns = 0;
    for (int i = 0; i < n; i++) {
        if (!files[item[i].file].is_video) continue;
        long from = item[i].start, to = from + item[i].len;
        if (ns && from <= span[ns - 1].to) {
            if (to > span[ns - 1].to) span[ns - 1].to = to;
        } else
            span[ns++] = (Span){ from, to, 0 };
    }
    if (!ns) { free(span); return n; }           /* only sound: leave it    */
    for (int k = 1; k < ns; k++)
        span[k].at = span[k - 1].at + span[k - 1].to - span[k - 1].from;

    Item *old = xmalloc((size_t)n * sizeof *old);
    memcpy(old, item, (size_t)n * sizeof *old);
    int m = 0;
    for (int i = 0; i < n; i++)
        for (int k = 0; k < ns; k++) {
            long from = old[i].start > span[k].from ? old[i].start : span[k].from;
            long to = old[i].start + old[i].len < span[k].to ? old[i].start + old[i].len
                                                             : span[k].to;
            if (to - from < (files[old[i].file].is_video ? 1 : MIN_PIECE)) continue;
            Item it = old[i];
            it.in += from - old[i].start;
            it.media = old[i].media ? old[i].media : old[i].len;
            it.start = span[k].at + from - span[k].from;
            it.len = to - from;
            item[m++] = it;
        }
    free(old);
    free(span);
    return m;
}

#define SLIP 2.0      /* file name times are only good to about a second     */

/*
 * Footage that no sound links (separate takes) goes on one timeline anyway, in
 * the order of the times in the video file names. Groups whose names carry no
 * time follow after. Afterwards everything matched is in group 0.
 */
static void join_groups(int *group, double *pos, const double *len, int ngroups)
{
    typedef struct { int g, timed; double shift, start, end; } Span;
    Span *span = xmalloc((size_t)(ngroups + 1) * sizeof *span);
    double *diff = xmalloc(nfiles * sizeof *diff);
    for (int g = 0; g < ngroups; g++) {
        span[g] = (Span){ g, 0, 0, 1e30, -1e30 };
        int n = 0, style;
        for (size_t i = 0; i < nfiles; i++) {
            if (group[i] != g) continue;
            if (pos[i] < span[g].start) span[g].start = pos[i];
            if (pos[i] + len[i] > span[g].end) span[g].end = pos[i] + len[i];
            if (!files[i].is_video) continue;
            double t = name_clock(base_name(files[i].path), &style);
            if (!isnan(t)) diff[n++] = t - pos[i];
        }
        if (n) {                               /* move to the clock of names */
            span[g].timed = 1;
            span[g].shift = median(diff, n);
            span[g].start += span[g].shift;
            span[g].end += span[g].shift;
        }
    }
    for (int i = 1; i < ngroups; i++) {       /* timed ones first, by start  */
        Span s = span[i];
        int at = i;
        for (; at && s.timed && (!span[at - 1].timed || span[at - 1].start > s.start); at--)
            span[at] = span[at - 1];
        span[at] = s;
    }
    double end = -1e30;
    for (int k = 0; k < ngroups; k++) {
        Span *s = &span[k];
        double more = 0;
        if (k && !s->timed) more = end - s->start;
        else if (k && s->start < end && end - s->start < SLIP) more = end - s->start;
        s->shift += more;
        if (s->end + more > end) end = s->end + more;
    }
    for (size_t i = 0; i < nfiles; i++) {
        if (group[i] < 0) continue;
        for (int k = 0; k < ngroups; k++)
            if (span[k].g == group[i]) { pos[i] += span[k].shift; break; }
        group[i] = 0;
    }
    free(diff);
    free(span);
}

/* may video i link recordings?  timed: only if its name gives a time */
static int links(size_t i, const char *off, int timed)
{
    int style;
    return files[i].is_video && files[i].ok && !(off && off[i]) &&
           (!timed || !isnan(name_clock(base_name(files[i].path), &style)));
}

/* place everything not yet placed that is linked by sound to group g */
static void spread(const Video *res, const char *off, int *group, double *pos,
                   int g, int timed)
{
    for (int again = 1; again;) {
        again = 0;
        for (size_t i = 0; i < nfiles; i++) {
            if (!links(i, off, timed)) continue;
            const Video *s = &res[i];
            for (int k = 0; k < s->nseg; k++) {
                int a = s->seg[k].m.audio;
                if (group[i] < 0 && group[a] == g) {
                    group[i] = g;
                    pos[i] = pos[a] + s->seg[k].m.offset;
                    again = 1;
                }
                if (group[i] == g && group[a] < 0) {
                    group[a] = g;
                    pos[a] = pos[i] - s->seg[k].m.offset;
                    again = 1;
                }
            }
            for (int k = 0; k < s->npeer; k++) {          /* video to video  */
                int a = s->peer[k].audio;
                if (off && off[a]) continue;
                if (group[i] < 0 && group[a] == g) {
                    group[i] = g;
                    pos[i] = pos[a] + s->peer[k].offset;
                    again = 1;
                }
                if (group[i] == g && group[a] < 0) {
                    group[a] = g;
                    pos[a] = pos[i] - s->peer[k].offset;
                    again = 1;
                }
            }
        }
    }
}

/* Where everything starts, worked out per group of files linked by sound.
   off: files left out of the timeline, may be NULL. */
typedef struct { Item *item; int n; } Group;
typedef struct { int ngroups; Group *g; int *group; char *by_clock; } Plan;

static Plan make_plan(const Video *res, const double *len, double fps,
                      const char *off)
{
    int *group = xmalloc(nfiles * sizeof *group);
    double *pos = xmalloc(nfiles * sizeof *pos);
    for (size_t i = 0; i < nfiles; i++) group[i] = -1;

    /* first link through videos that have a time in their name; the others
       (an edited video, say) then attach but cannot move those around */
    int ngroups = 0;
    for (int timed = 1; timed >= 0; timed--) {
        for (int g = 0; g < ngroups; g++) spread(res, off, group, pos, g, timed);
        for (size_t r = 0; r < nfiles; r++) {
            int used = 0;
            for (size_t i = 0; i < nfiles; i++)
                for (int k = 0; links(i, off, timed) && k < res[i].nseg; k++)
                    used |= res[i].seg[k].m.audio == (int)r;
            /* without recordings every video starts a take of its own */
            if (!used && !(video_refs && links(r, off, timed))) continue;
            if (group[r] >= 0) continue;
            group[r] = ngroups;
            pos[r] = 0;
            spread(res, off, group, pos, ngroups++, timed);
        }
    }

    char *by_clock = calloc(nfiles, 1);
    if (!by_clock) exit(1);
    join_groups(group, pos, len, ngroups);
    place_by_clock(group, pos, by_clock);

    Plan plan = { 1, NULL, group, by_clock };
    plan.g = xmalloc((size_t)plan.ngroups * sizeof *plan.g);
    for (int g = 0; g < plan.ngroups; g++) {
        Item *item = xmalloc((nfiles * (nfiles + 1) + 1) * sizeof *item);
        int n = 0;
        double first = INFINITY, end = 0;
        for (size_t i = 0; i < nfiles; i++)
            if (!(off && off[i]) && (group[i] == g || (g == 0 && by_clock[i])) && pos[i] < first)
                first = pos[i];
        for (size_t i = 0; i < nfiles; i++) {
            if ((off && off[i]) || (group[i] != g && !(g == 0 && by_clock[i])) || len[i] <= 0)
                continue;
            item[n++] = (Item){ (int)i, 0, lround((pos[i] - first) * fps), (long)(len[i] * fps), 0, 0 };
        }
        qsort(item, (size_t)n, sizeof *item, by_start);
        if (g == 0) close_gaps(item, n, by_clock);
        for (int i = 0; i < n; i++)
            if ((double)(item[i].start + item[i].len) / fps > end)
                end = (double)(item[i].start + item[i].len) / fps;
        /* what could not be placed goes after the end of the first timeline */
        for (size_t i = 0; g == 0 && i < nfiles; i++) {
            if ((off && off[i]) || group[i] >= 0 || by_clock[i] || len[i] <= 0) continue;
            item[n] = (Item){ (int)i, 0, lround(end * fps), (long)(len[i] * fps), 0, 0 };
            end = (double)(item[n].start + item[n].len) / fps;
            n++;
        }
        qsort(item, (size_t)n, sizeof *item, by_start);
        n = drop_dead_time(item, n);
        qsort(item, (size_t)n, sizeof *item, by_start);
        plan.g[g] = (Group){ item, n };
    }
    free(pos);
    return plan;
}

static void plan_free(Plan *p)
{
    for (int g = 0; g < p->ngroups; g++) free(p->g[g].item);
    free(p->g);
    free(p->group);
    free(p->by_clock);
}

static double *durations(void)
{
    double *len = xmalloc(nfiles * sizeof *len);
    for (size_t i = 0; i < nfiles; i++) len[i] = files[i].ok ? duration(files[i].path) : 0;
    return len;
}

/* name.otio for the first group, name_2.otio and so on for the others */
static void group_path(char *out, size_t n, const char *path, int g)
{
    const char *dot_at = strrchr(path, '.');
    int stem = dot_at && !strcasecmp(dot_at, ".otio") ? (int)(dot_at - path) : (int)strlen(path);
    if (g) snprintf(out, n, "%.*s_%d.otio", stem, path, g + 1);
    else snprintf(out, n, "%.*s.otio", stem, path);
}

static void export_timelines(const Video *res, const char *path, double fps)
{
    double *len = durations();
    Plan plan = make_plan(res, len, fps, NULL);
    for (int g = 0; g < plan.ngroups; g++) {
        const Item *item = plan.g[g].item;
        char out[4096];
        group_path(out, sizeof out, path, g);
        printf("\ntimeline %s (%g fps)\n", out, fps);
        for (int i = 0; i < plan.g[g].n; i++) {
            long s = item[i].start / (long)lround(fps);
            double rest = item[i].start / fps - 60 * (s / 60);
            printf("  %3ld:%05.2f  %s%s\n", s / 60, rest, base_name(files[item[i].file].path),
                   plan.group[item[i].file] >= 0 ? "" :
                   plan.by_clock[item[i].file] ? "   (no audio match: placed by file-name time)"
                                               : "   (not matched, parked at the end)");
        }
        Arranged t = arrange(plan.g[g].item, plan.g[g].n);
        if (new_name(out, sizeof out) && write_otio(out, &t, fps))
            printf("  wrote %s\n", out);
        arranged_free(&t);
    }
    plan_free(&plan);
    free(len);
}
