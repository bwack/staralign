/*
 * staralign - find where each video belongs inside an external audio recording
 * (landmark / "constellation" fingerprinting) and replace the camera sound.
 */
#define _GNU_SOURCE
#define VERSION "0.1.0"

#include <dirent.h>
#include <fcntl.h>
#include <getopt.h>
#include <limits.h>
#include <math.h>
#include <omp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#ifndef _WIN32
#include <sys/wait.h>
#endif
#include <unistd.h>

#define RATE      8000
#define NFFT      1024
#define HOP       128
#define NBIN      (NFFT / 2)
#define FPS       ((double)RATE / HOP)
#define PEAK_T    8           /* a peak is the loudest point +-8 frames ...   */
#define PEAK_F    12          /* ... and +-12 frequency bins                  */
#define FANOUT    6
#define MAX_DT    63
#define MAX_DF    64
#define HASH_BITS 24
#define MAX_BUCKET 600        /* hashes more common than this carry no info   */
#define WIN_SEC   5.0
/* libgomp stops running tasks in parallel above 64 per thread; stay well below */
#define PIECES    (4 * omp_get_num_threads())

typedef struct { uint32_t hash, t; } Mark;
typedef struct { uint32_t t; uint16_t f; float v; } Peak;   /* v: loudness */
typedef struct { uint32_t file, t; } Post;
typedef struct {
    char *path;
    int is_video, ok;
    float *pcm;  size_t n;
    Mark *marks; size_t nmarks;
    Peak *peaks; size_t npeaks;     /* the stars, sorted by time */
} File;

typedef struct {
    int audio;                /* index into file list, -1 = none              */
    double offset;            /* audio time = offset + (1 + drift) * video t  */
    double drift;
    long votes, runner_up;
    int agree, active, refined;
} Match;

#define MAX_SEG 32
typedef struct { Match m; double from, to; } Seg;   /* seconds of the video  */
typedef struct {
    Seg seg[MAX_SEG];         /* the parts covered by recordings, in order    */
    int nseg;
    Match guess;              /* best unconvincing match, if nseg == 0        */
    Match *cand; int ncand;   /* every recording this video was found in      */
    Match *peer; int npeer;   /* no recordings: other videos with its sound   */
} Video;

static File *files;
static size_t nfiles, cap_files;

static void *xmalloc(size_t n)
{
    void *p = malloc(n ? n : 1);
    if (!p) { fprintf(stderr, "out of memory\n"); exit(1); }
    return p;
}

static void *xrealloc(void *p, size_t n)
{
    p = realloc(p, n ? n : 1);
    if (!p) { fprintf(stderr, "out of memory\n"); exit(1); }
    return p;
}

#ifdef _WIN32
#include "win32.h"
#else
#define samepath(a, b) (!strcmp(a, b))
static void console_setup(void) {}
#endif

/* ------------------------------------------------------------------ files */

static int has_ext(const char *name, const char *const *list)
{
    const char *dot = strrchr(name, '.');
    if (!dot) return 0;
    for (; *list; list++)
        if (!strcasecmp(dot + 1, *list)) return 1;
    return 0;
}

static void scan(const char *dir, const char *skip, int recursive)
{
    static const char *const aext[] = {"wav", "mp3", "flac", "m4a", "aac", "ogg", NULL};
    static const char *const vext[] = {"mp4", "mov", "mkv", "avi", "m4v", "mts", NULL};
    DIR *d = opendir(dir);
    if (!d) { perror(dir); return; }
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        char *path;
        if (asprintf(&path, "%s/%s", dir, e->d_name) < 0) exit(1);
        struct stat st;
        if (lstat(path, &st)) { free(path); continue; }
        if (S_ISDIR(st.st_mode)) {
            char *real = realpath(path, NULL);
            if (recursive && (!real || !skip || !samepath(real, skip)))
                scan(path, skip, recursive);
            free(real);
            free(path);
            continue;
        }
        int a = has_ext(path, aext), v = has_ext(path, vext);
        if (!a && !v) { free(path); continue; }
        int dup = 0;
        for (size_t i = 0; i < nfiles; i++)
            if (!strcmp(files[i].path, path)) dup = 1;
        if (dup) { free(path); continue; }
        if (nfiles == cap_files) {
            cap_files = cap_files ? cap_files * 2 : 64;
            files = xrealloc(files, cap_files * sizeof *files);
        }
        files[nfiles++] = (File){ .path = path, .is_video = v };
    }
    closedir(d);
}

static int by_path(const void *a, const void *b)
{
    return strcmp(((const File *)a)->path, ((const File *)b)->path);
}

/* ----------------------------------------------------------------- ffmpeg */

#ifndef _WIN32
/* Run a program without a shell. If out != NULL, capture its stdout. */
static int run(char *const argv[], char **out, size_t *len)
{
    int fd[2];
    if (out && pipe2(fd, O_CLOEXEC)) return -1;
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        if (out) dup2(fd[1], STDOUT_FILENO);
        execvp(argv[0], argv);
        perror(argv[0]);
        _exit(127);
    }
    if (out) {
        close(fd[1]);
        size_t cap = 1 << 20, n = 0;
        char *buf = xmalloc(cap);
        for (;;) {
            if (n + 1 >= cap) buf = xrealloc(buf, cap *= 2);
            ssize_t r = read(fd[0], buf + n, cap - n - 1);
            if (r <= 0) break;
            n += (size_t)r;
        }
        close(fd[0]);
        buf[n] = 0;
        *out = buf;
        *len = n;
    }
    int status;
    if (waitpid(pid, &status, 0) < 0) return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}
#endif

/* "file:" stops ffmpeg from reading a ':' in a name as a protocol. */
static char *furl(const char *path)
{
    char *s;
    if (asprintf(&s, "file:%s", path) < 0) exit(1);
    return s;
}

/* ffmpeg reads WAV in 4 KB pieces by default, which is very slow (seen on
   WSL2: 14 s instead of 1 s for an hour of audio). Returns arguments added. */
static int wav_opts(char **argv, const char *path)
{
    static const char *const wav[] = {"wav", NULL};
    if (!has_ext(path, wav)) return 0;
    argv[0] = "-max_size";
    argv[1] = "1048576";
    return 2;
}

static int decode(File *f)
{
    char *in = furl(f->path), *out = NULL, rate[16];
    size_t len = 0;
    snprintf(rate, sizeof rate, "%d", RATE);
    /* first_pts=0 keeps sample 0 at timestamp 0 if the track starts late */
    char *argv[32] = { "ffmpeg", "-nostdin", "-v", "error" };
    int n = 4;
    n += wav_opts(argv + n, f->path);
    char *rest[] = { "-i", in, "-map", "0:a:0", "-vn",
                     "-af", "aresample=async=1:first_pts=0",
                     "-ac", "1", "-ar", rate, "-f", "f32le", "-", NULL };
    memcpy(argv + n, rest, sizeof rest);
    int rc = run(argv, &out, &len);
    free(in);
    if (rc || len < NFFT * sizeof(float)) { free(out); return 0; }
    f->pcm = (float *)out;
    f->n = len / sizeof(float);
    return 1;
}

static double duration(const char *path)
{
    char *in = furl(path), *out = NULL;
    size_t len = 0;
    char *argv[] = { "ffprobe", "-v", "error", "-show_entries", "format=duration",
                     "-of", "csv=p=0", in, NULL };
    int rc = run(argv, &out, &len);
    double d = (rc || !out) ? 0 : atof(out);
    free(in);
    free(out);
    return d;
}

/* ----------------------------------------------------------- constellation */

static void fft(float *re, float *im, const float *cs, const float *sn)
{
    for (int i = 1, j = 0; i < NFFT; i++) {
        int bit = NFFT >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) {
            float t = re[i]; re[i] = re[j]; re[j] = t;
            t = im[i]; im[i] = im[j]; im[j] = t;
        }
    }
    for (int len = 2; len <= NFFT; len <<= 1) {
        int step = NFFT / len;
        for (int i = 0; i < NFFT; i += len)
            for (int k = 0; k < len / 2; k++) {
                int a = i + k, b = a + len / 2;
                float c = cs[k * step], s = sn[k * step];
                float tr = re[b] * c - im[b] * s, ti = re[b] * s + im[b] * c;
                re[b] = re[a] - tr; im[b] = im[a] - ti;
                re[a] += tr;        im[a] += ti;
            }
    }
}

#define BLOCK 1024            /* frames handled at a time, about 16 s     */

typedef struct { float win[NFFT], cs[NFFT / 2], sn[NFFT / 2]; } Tables;

/*
 * The stars of frames [from, to). Only this stretch of the spectrogram is held,
 * plus PEAK_T frames either side so that stars at the edges come out the same.
 */
static Peak *find_peaks(const File *f, const Tables *tb, size_t frames,
                        size_t from, size_t to, size_t *count)
{
    size_t first = from > PEAK_T ? from - PEAK_T : 0;
    size_t last = to + PEAK_T < frames ? to + PEAK_T : frames;
    size_t nt = last - first;
    float *spec = xmalloc(nt * NBIN * sizeof *spec);
    float *fmx = xmalloc(nt * NBIN * sizeof *fmx);

    for (size_t t = 0; t < nt; t++) {
        float re[NFFT], im[NFFT];
        const float *pcm = f->pcm + (first + t) * HOP;
        for (int i = 0; i < NFFT; i++) { re[i] = pcm[i] * tb->win[i]; im[i] = 0; }
        fft(re, im, tb->cs, tb->sn);
        for (int k = 0; k < NBIN; k++)
            spec[t * NBIN + k] = logf(re[k] * re[k] + im[k] * im[k] + 1e-10f);
    }
    /* max filter over frequency; the time direction is checked per candidate */
    for (size_t t = 0; t < nt; t++)
        for (int k = 0; k < NBIN; k++) {
            float m = -1e30f;
            for (int j = k - PEAK_F; j <= k + PEAK_F; j++)
                if (j >= 0 && j < NBIN && spec[t * NBIN + j] > m) m = spec[t * NBIN + j];
            fmx[t * NBIN + k] = m;
        }

    size_t np = 0, cp = 1024;
    Peak *pk = xmalloc(cp * sizeof *pk);
    for (size_t t = from - first; t < to - first; t++) {
        float mean = 0;
        for (int k = 0; k < NBIN; k++) mean += spec[t * NBIN + k];
        mean /= NBIN;
        for (int k = 3; k < NBIN; k++) {
            float v = spec[t * NBIN + k];
            /* must stand out from its frame and not be digital silence */
            if (v < fmx[t * NBIN + k] || v < mean + 2.0f || v < -9.0f) continue;
            size_t lo = t > PEAK_T ? t - PEAK_T : 0;
            size_t hi = t + PEAK_T < nt ? t + PEAK_T : nt - 1;
            int top = 1;
            for (size_t u = lo; u <= hi; u++)
                if (fmx[u * NBIN + k] > v) { top = 0; break; }
            if (!top) continue;
            if (np == cp) pk = xrealloc(pk, (cp *= 2) * sizeof *pk);
            pk[np].t = (uint32_t)(first + t);
            pk[np].f = (uint16_t)k;
            pk[np++].v = v;
        }
    }
    free(spec);
    free(fmx);
    *count = np;
    return pk;
}

static void fingerprint(File *f)
{
    size_t frames = (f->n - NFFT) / HOP + 1;
    Tables tb;
    for (int i = 0; i < NFFT; i++)
        tb.win[i] = 0.5f - 0.5f * (float)cos(2 * M_PI * i / NFFT);
    for (int i = 0; i < NFFT / 2; i++) {
        tb.cs[i] = (float)cos(2 * M_PI * i / NFFT);
        tb.sn[i] = -(float)sin(2 * M_PI * i / NFFT);
    }

    /* blocks of frames are searched independently, then joined in order */
    size_t nblk = (frames + BLOCK - 1) / BLOCK;
    Peak **blk = xmalloc(nblk * sizeof *blk);
    size_t *cnt = xmalloc(nblk * sizeof *cnt);
#pragma omp taskloop num_tasks(PIECES) shared(tb)
    for (size_t b = 0; b < nblk; b++) {
        size_t end = (b + 1) * BLOCK < frames ? (b + 1) * BLOCK : frames;
        blk[b] = find_peaks(f, &tb, frames, b * BLOCK, end, &cnt[b]);
    }
    size_t np = 0;
    for (size_t b = 0; b < nblk; b++) np += cnt[b];
    Peak *pk = xmalloc(np * sizeof *pk);
    for (size_t b = 0, at = 0; b < nblk; b++) {
        memcpy(pk + at, blk[b], cnt[b] * sizeof *pk);
        at += cnt[b];
        free(blk[b]);
    }
    free(blk);
    free(cnt);

    f->marks = xmalloc(np * FANOUT * sizeof *f->marks);
    f->nmarks = 0;
    for (size_t i = 0; i < np; i++) {
        int made = 0;
        for (size_t j = i + 1; j < np && made < FANOUT; j++) {
            uint32_t dt = pk[j].t - pk[i].t;
            if (dt > MAX_DT) break;
            if (dt == 0 || abs(pk[j].f - pk[i].f) > MAX_DF) continue;
            uint32_t h = ((uint32_t)pk[i].f << 15) | ((uint32_t)pk[j].f << 6) | dt;
            f->marks[f->nmarks++] = (Mark){ h, pk[i].t };
            made++;
        }
    }
    f->peaks = pk;
    f->npeaks = np;
}

/* ------------------------------------------------------------------ index */

static uint32_t *bucket;      /* bucket[h] .. bucket[h+1] index into post     */
static Post *post;

/* there are no recordings: the videos are looked up in each other */
static int video_refs;

static void build_index(void)
{
    size_t total = 0, nb = (size_t)1 << HASH_BITS;
    bucket = calloc(nb + 1, sizeof *bucket);
    if (!bucket) exit(1);
    for (size_t i = 0; i < nfiles; i++) {
        if ((files[i].is_video && !video_refs) || !files[i].ok) continue;
        for (size_t m = 0; m < files[i].nmarks; m++) bucket[files[i].marks[m].hash + 1]++;
        total += files[i].nmarks;
    }
    for (size_t h = 1; h <= nb; h++) bucket[h] += bucket[h - 1];
    post = xmalloc(total * sizeof *post);
    uint32_t *fill = xmalloc(nb * sizeof *fill);
    memcpy(fill, bucket, nb * sizeof *fill);
    for (size_t i = 0; i < nfiles; i++) {
        if ((files[i].is_video && !video_refs) || !files[i].ok) continue;
        for (size_t m = 0; m < files[i].nmarks; m++)
            post[fill[files[i].marks[m].hash]++] = (Post){ (uint32_t)i, files[i].marks[m].t };
    }
    free(fill);
}

/* -------------------------------------------------------------- alignment */

static int by_double(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static double median(double *v, int n)
{
    qsort(v, (size_t)n, sizeof *v, by_double);
    return n & 1 ? v[n / 2] : (v[n / 2 - 1] + v[n / 2]) / 2;
}

/*
 * Cross-correlate the raw waveforms around the coarse offset. Returns the
 * offset in seconds, or NAN when the correlation is too weak to trust.
 */
static double refine(const File *v, const File *a, size_t start, size_t len, double coarse)
{
    const long R = RATE / 20;                       /* search +-50 ms         */
    long base = lround(coarse * RATE);
    if (start + len > v->n || len < RATE) return NAN;
    long s0 = (long)start + base;
    if (s0 - R < 1 || s0 + (long)len + R >= (long)a->n) return NAN;

    double best = 0, ev = 0;
    long best_lag = 0;
    float *x = xmalloc(len * sizeof *x);
    float *y = xmalloc((len + 2 * (size_t)R) * sizeof *y);
    /* first difference flattens the spectrum and sharpens the peak */
    for (size_t i = 0; i < len; i++) {
        size_t p = start + i;
        x[i] = v->pcm[p] - (p ? v->pcm[p - 1] : 0);
        ev += (double)x[i] * x[i];
    }
    for (long i = 0; i < (long)len + 2 * R; i++)
        y[i] = a->pcm[s0 - R + i] - a->pcm[s0 - R + i - 1];
    for (long lag = 0; lag <= 2 * R; lag++) {
        double xy = 0, yy = 0;
        for (size_t i = 0; i < len; i++) {
            xy += (double)x[i] * y[(size_t)lag + i];
            yy += (double)y[(size_t)lag + i] * y[(size_t)lag + i];
        }
        double c = fabs(xy) / sqrt(ev * yy + 1e-20);
        if (c > best) { best = c; best_lag = lag - R; }
    }
    free(x);
    free(y);
    if (best < 0.08 || labs(best_lag) >= R) return NAN;
    return (double)(base + best_lag) / RATE;
}

static Match match_pair(const File *v, int ai)
{
    Match r = { .audio = -1 };
    const File *a = &files[ai];
    size_t vframes = (v->n - NFFT) / HOP + 1;
    size_t n = (a->n - NFFT) / HOP + 1 + vframes;
    uint32_t *hist = calloc(n + 2, sizeof *hist);
    if (!hist) exit(1);
    for (size_t m = 0; m < v->nmarks; m++) {
        uint32_t h = v->marks[m].hash;
        if (bucket[h + 1] - bucket[h] > MAX_BUCKET) continue;
        for (uint32_t p = bucket[h]; p < bucket[h + 1]; p++)
            if (post[p].file == (uint32_t)ai)
                hist[post[p].t + vframes - v->marks[m].t]++;
    }
    long top = 0;
    size_t at = 0;
    for (size_t i = 1; i < n; i++) {
        long s = (long)hist[i - 1] + hist[i] + hist[i + 1];
        if (s > top) { top = s; at = i; }
    }
    /* The runner-up is taken from the same recording only: a second copy
       of a recording (backup, mp3 export) must not count against it. */
    long second = 0;
    for (size_t i = 1; i < n; i++) {
        if (i + (size_t)FPS > at && i < at + (size_t)FPS) continue;
        long s = (long)hist[i - 1] + hist[i] + hist[i + 1];
        if (s > second) second = s;
    }
    free(hist);
    if (top < 20 || top < 3 * second) return r;
    r.audio = ai;
    r.votes = top;
    r.runner_up = second;
    int best_delta = (int)((long)at - (long)vframes);

    /* let every window of the video vote on the winning offset */
    size_t wf = (size_t)(WIN_SEC * FPS);
    size_t nw = vframes / wf + 1;
    int *marks = calloc(nw, sizeof *marks), *hits = calloc(nw, sizeof *hits);
    double *off = xmalloc(nw * sizeof *off), *tim = xmalloc(nw * sizeof *tim);
    if (!marks || !hits) exit(1);
    for (size_t m = 0; m < v->nmarks; m++) {
        size_t w = v->marks[m].t / wf;
        uint32_t h = v->marks[m].hash;
        long ta = (long)v->marks[m].t + best_delta;
        if (ta < 0 || ta >= (long)((a->n - NFFT) / HOP + 1)) continue;
        marks[w]++;
        if (bucket[h + 1] - bucket[h] > MAX_BUCKET) continue;
        for (uint32_t p = bucket[h]; p < bucket[h + 1]; p++)
            if (post[p].file == (uint32_t)ai && labs((long)post[p].t - ta) <= 3) {
                hits[w]++;
                break;
            }
    }

    double coarse = best_delta / FPS;
    double *fine = xmalloc(nw * sizeof *fine);
#pragma omp taskloop num_tasks(PIECES)
    for (size_t w = 0; w < nw; w++) {
        fine[w] = NAN;
        if (marks[w] < 20 || hits[w] < 5) continue;
        size_t start = w * wf * HOP, len = (size_t)(WIN_SEC * RATE);
        if (start + len > v->n) len = start < v->n ? v->n - start : 0;
        fine[w] = refine(v, a, start, len, coarse);
    }
    for (size_t w = 0; w < nw; w++) {
        if (marks[w] < 20) continue;                /* silent: no vote        */
        r.active++;
        if (hits[w] < 5) continue;
        r.agree++;
        if (isnan(fine[w])) continue;
        size_t start = w * wf * HOP, len = (size_t)(WIN_SEC * RATE);
        if (start + len > v->n) len = v->n - start;
        tim[r.refined] = (start + len / 2.0) / RATE;
        off[r.refined++] = fine[w];
    }
    free(fine);

    r.offset = coarse;
    if (r.refined) {
        /* Theil-Sen line fit, so a few bad windows cannot pull the result */
        if (r.refined >= 4) {
            double *slope = xmalloc((size_t)r.refined * (size_t)r.refined * sizeof *slope);
            int ns = 0;
            for (int i = 0; i < r.refined; i++)
                for (int j = i + 1; j < r.refined; j++)
                    if (tim[j] - tim[i] >= 60) slope[ns++] = (off[j] - off[i]) / (tim[j] - tim[i]);
            if (ns >= 3) r.drift = median(slope, ns);
            if (fabs(r.drift) > 500e-6) r.drift = 0; /* not a real clock error */
            free(slope);
        }
        for (int i = 0; i < r.refined; i++) off[i] -= r.drift * tim[i];
        r.offset = median(off, r.refined);
    }
    free(marks);
    free(hits);
    free(off);
    free(tim);
    return r;
}

enum { NO_MATCH, UNSURE, MATCH };
static const char *const level_name[] = {"NO MATCH", "UNSURE", "MATCH"};

static int level_of(const Match *m, double min_conf)
{
    if (m->audio < 0 || m->agree == 0) return NO_MATCH;
    double conf = 100.0 * m->agree / m->active;
    return conf >= min_conf && m->refined ? MATCH : UNSURE;
}

static double min_conf = 40;  /* percent of windows that must agree          */
static double *rank;          /* per recording: how well it matches in all    */

/* Recordings that match better overall come first, so that of two copies of
   one recording every video uses the same one. */
static int by_rank(const void *a, const void *b)
{
    const Match *x = a, *y = b;
    if (rank[x->audio] != rank[y->audio]) return rank[x->audio] < rank[y->audio] ? 1 : -1;
    if (x->audio != y->audio) return x->audio - y->audio;
    return 0;
}

/* the part of the video that a recording spans */
static void coverage(const File *v, const Match *m, double *from, double *to)
{
    double speed = 1 + m->drift, dur = (double)v->n / RATE;
    double end = ((double)files[m->audio].n / RATE - m->offset) / speed;
    *from = m->offset < 0 ? -m->offset / speed : 0;
    *to = end < dur ? end : dur;
}

/* add what [from, to] covers that no better recording already does */
static void add_segment(Video *out, const Match *m, double from, double to)
{
    for (int i = 0; i < out->nseg && from < to; i++) {
        double f = out->seg[i].from, t = out->seg[i].to;
        if (t <= from || f >= to) continue;
        if (f > from) add_segment(out, m, from, f);
        from = t;
        i = -1;
    }
    if (to - from < 1.0 || out->nseg == MAX_SEG) return;
    int at = out->nseg++;
    for (; at && out->seg[at - 1].from > from; at--) out->seg[at] = out->seg[at - 1];
    out->seg[at] = (Seg){ *m, from, to };
}

/* look for one video in every recording */
static void match_video(const File *v, Video *out)
{
    out->cand = xmalloc(nfiles * sizeof *out->cand);
    out->ncand = 0;
    for (size_t a = 0; a < nfiles; a++) {
        if (files[a].is_video || !files[a].ok) continue;
        Match m = match_pair(v, (int)a);
        if (level_of(&m, min_conf) != NO_MATCH) out->cand[out->ncand++] = m;
    }
}

/* look for one video in every other video */
static void match_peers(size_t v, Video *out)
{
    out->peer = xmalloc(nfiles * sizeof *out->peer);
    for (size_t a = 0; a < nfiles; a++) {
        if (a == v || !files[a].ok) continue;
        Match m = match_pair(&files[v], (int)a);
        if (level_of(&m, min_conf) == MATCH) out->peer[out->npeer++] = m;
    }
}

/* decide which recordings cover which part of one video */
static void choose(const File *v, Video *out, const char *off)
{
    Match *cand = xmalloc(nfiles * sizeof *cand);
    int n = 0;
    out->nseg = 0;
    out->guess = (Match){ .audio = -1 };
    for (int i = 0; i < out->ncand; i++) {
        Match m = out->cand[i];
        if (off && off[m.audio]) continue;
        if (level_of(&m, min_conf) == MATCH) cand[n++] = m;
        else if (m.votes > out->guess.votes) out->guess = m;
    }
    qsort(cand, (size_t)n, sizeof *cand, by_rank);

    /* a short piece cannot show drift; use that of the best-measured one */
    int ref = -1;
    for (int i = 0; i < n; i++)
        if (cand[i].drift != 0 && (ref < 0 || cand[i].refined > cand[ref].refined)) ref = i;
    for (int i = 0; i < n; i++) {
        double from, to;
        coverage(v, &cand[i], &from, &to);
        if (ref >= 0 && cand[i].drift == 0 && to - from < 90) {
            cand[i].drift = cand[ref].drift;
            cand[i].offset -= cand[i].drift * (from + to) / 2;
            coverage(v, &cand[i], &from, &to);
        }
        add_segment(out, &cand[i], from, to);
    }
    free(cand);
}

/* off: recordings not to be used, may be NULL */
static void choose_all(Video *res, const char *off)
{
    if (!rank) rank = xmalloc(nfiles * sizeof *rank);
    for (size_t a = 0; a < nfiles; a++) rank[a] = 0;
    for (size_t i = 0; i < nfiles; i++) {
        if (!files[i].is_video || !files[i].ok) continue;
        for (int k = 0; k < res[i].ncand; k++) {
            const Match *m = &res[i].cand[k];
            if (level_of(m, min_conf) == MATCH) rank[m->audio] += m->votes;
        }
    }
    for (size_t i = 0; i < nfiles; i++)
        if (files[i].is_video && files[i].ok) choose(&files[i], &res[i], off);
}

/* ------------------------------------------------------------------ stars */

#define CELLS    64                 /* characters per line                  */
#define STAR_SEC 3.0                /* stretch of sound shown               */

/* is there a star in `a` close to frame t, bin f ? */
static int has_star(const File *a, long t, int f)
{
    size_t lo = 0, hi = a->npeaks;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if ((long)a->peaks[mid].t < t - 2) lo = mid + 1; else hi = mid;
    }
    for (; lo < a->npeaks && (long)a->peaks[lo].t <= t + 2; lo++)
        if (abs(a->peaks[lo].f - f) <= 1) return 1;
    return 0;
}

/* Braille dot for column x (0 .. 2*CELLS-1); high pitch at the top */
static void dot(uint8_t *line, long x, int f)
{
    static const uint8_t bit[2][4] = {{0x01, 0x02, 0x04, 0x40}, {0x08, 0x10, 0x20, 0x80}};
    int row = f >= 256 ? 0 : f >= 128 ? 1 : f >= 64 ? 2 : 3;   /* 2k, 1k, 500 Hz */
    if (x >= 0 && x < 2 * CELLS) line[x / 2] |= bit[x & 1][row];
}

static void print_line(const char *label, const uint8_t *line, const char *color)
{
    int tty = isatty(STDOUT_FILENO);
    printf("  %-8s %s", label, tty ? color : "");
    for (int i = 0; i < CELLS; i++)          /* U+2800 + dots, as UTF-8 */
        printf("\xe2%c%c", 0xA0 | (line[i] >> 6), 0x80 | (line[i] & 0x3F));
    printf("%s\n", tty ? "\033[0m" : "");
}

static void show_stars(const File *v, const File *a, const Match *m)
{
    const long span = (long)(STAR_SEC * FPS);
    char *shared = xmalloc(v->npeaks);
    long *ta = xmalloc(v->npeaks * sizeof *ta);
    for (size_t i = 0; i < v->npeaks; i++) {
        ta[i] = lround(m->offset * FPS + (1 + m->drift) * v->peaks[i].t);
        shared[i] = (char)has_star(a, ta[i], v->peaks[i].f);
    }
    /* show the stretch where the two skies agree best */
    size_t best_i = 0;
    long best = -1, n = 0;
    for (size_t i = 0, j = 0; i < v->npeaks; i++) {
        while (j < v->npeaks && v->peaks[j].t < v->peaks[i].t + span) n += shared[j++];
        if (n > best) { best = n; best_i = i; }
        n -= shared[i];
    }
    if (v->npeaks) {
        uint8_t cam[CELLS] = {0}, rec[CELLS] = {0}, both[CELLS] = {0};
        long t0 = v->peaks[best_i].t;
        for (size_t i = best_i; i < v->npeaks && (long)v->peaks[i].t < t0 + span; i++) {
            long x = (v->peaks[i].t - t0) * 2 * CELLS / span;
            dot(cam, x, v->peaks[i].f);
            if (shared[i]) dot(both, x, v->peaks[i].f);
        }
        long from = lround(m->offset * FPS + (1 + m->drift) * t0);
        for (size_t i = 0; i < a->npeaks; i++) {
            long rel = (long)a->peaks[i].t - from;
            if (rel >= 0 && rel < span) dot(rec, rel * 2 * CELLS / span, a->peaks[i].f);
        }
        printf("  stars:    %.0f s from %.1f s into the video\n", STAR_SEC, t0 / FPS);
        print_line("camera", cam, "\033[36m");
        print_line("recorder", rec, "\033[32m");
        print_line("shared", both, "\033[1;33m");
    }
    free(shared);
    free(ta);
}

/* A whole file on one line: only the brightest star of each column is kept,
   otherwise a long file would light up every dot. */
static void show_sky(const File *f, const char *color)
{
    uint8_t line[CELLS] = {0};
    const Peak *top[2 * CELLS] = {0};
    size_t frames = (f->n - NFFT) / HOP + 1;
    for (size_t i = 0; i < f->npeaks; i++) {
        size_t x = (size_t)f->peaks[i].t * 2 * CELLS / frames;
        if (!top[x] || f->peaks[i].v > top[x]->v) top[x] = &f->peaks[i];
    }
    for (int x = 0; x < 2 * CELLS; x++)
        if (top[x]) dot(line, x, top[x]->f);
    print_line("sky", line, color);
}

/* ----------------------------------------------------------------- output */

static int channels(const char *path)
{
    char *in = furl(path), *out = NULL;
    size_t len = 0;
    char *argv[] = { "ffprobe", "-v", "error", "-select_streams", "a:0", "-show_entries",
                     "stream=channels", "-of", "csv=p=0", in, NULL };
    int rc = run(argv, &out, &len);
    int n = (rc || !out) ? 0 : atoi(out);
    free(in);
    free(out);
    return n;
}

/* camera: rec == -1.  from/to are seconds of the video. */
typedef struct { int rec; const Match *m; double from, to; } Piece;

#define EDGE 0.1                  /* gaps shorter than this are not filled  */

/* lay the recordings on the video's time line and fill the holes */
static int timeline(const Video *s, double dur, Piece *p)
{
    int n = 0;
    double at = 0;
    for (int i = 0; i < s->nseg; i++) {
        double from = s->seg[i].from, to = s->seg[i].to < dur ? s->seg[i].to : dur;
        if (from - at > EDGE) p[n++] = (Piece){ -1, NULL, at, from };
        else from = at;
        if (to <= from) continue;
        p[n++] = (Piece){ s->seg[i].m.audio, &s->seg[i].m, from, to };
        at = to;
    }
    if (dur - at > EDGE) p[n++] = (Piece){ -1, NULL, at, dur };
    else if (n) p[n - 1].to = dur;
    return n;
}

/* how much to scale the camera sound so it is as loud as the recorder */
static double camera_gain(const File *v, const Piece *p, int n)
{
    double ev = 0, ea = 0, peak = 1e-9;
    for (int i = 0; i < n; i++) {
        size_t end = (size_t)(p[i].to * RATE);
        if (end > v->n) end = v->n;
        for (size_t k = (size_t)(p[i].from * RATE); k < end; k++) {
            if (p[i].rec < 0) {
                if (fabsf(v->pcm[k]) > peak) peak = fabsf(v->pcm[k]);
                continue;
            }
            const File *a = &files[p[i].rec];
            long j = lround(p[i].m->offset * RATE + (1 + p[i].m->drift) * (double)k);
            if (j < 0 || j >= (long)a->n) continue;
            ev += (double)v->pcm[k] * v->pcm[k];
            ea += (double)a->pcm[j] * a->pcm[j];
        }
    }
    double g = ev > 0 && ea > 0 ? sqrt(ea / ev) : 1;
    if (g > 10) g = 10;
    if (g < 0.1) g = 0.1;
    if (g * peak > 0.98) g = 0.98 / peak;           /* never clip */
    return g;
}

#define ADD(...) (len += snprintf(filter + len, FILTER_MAX - (size_t)len, __VA_ARGS__))
#define FILTER_MAX 32768

static int write_video(const File *v, const Video *s, const char *outdir, const char *ext)
{
    double dur = duration(v->path);
    if (dur <= 0) { fprintf(stderr, "  cannot read duration\n"); return 0; }

    const char *base = strrchr(v->path, '/');
    base = base ? base + 1 : v->path;
    int stem = (int)(strrchr(base, '.') - base);
    char *out, *tmp;
    if (asprintf(&out, "%s/%.*s_synced.%s", outdir, stem, base, ext) < 0) exit(1);
    if (asprintf(&tmp, "%s/.%.*s.partial.%s", outdir, stem, base, ext) < 0) exit(1);
    if (!access(out, F_OK)) {
        printf("  exists, not overwriting: %s\n", out);
        free(out); free(tmp);
        return 1;
    }

    Piece p[2 * MAX_SEG + 1];
    int np = timeline(s, dur, p);
    double gain = camera_gain(v, p, np);

    char *argv[5 * (2 * MAX_SEG + 1) + 32], *names[2 * MAX_SEG + 2];
    int na = 0, nn = 0, len = 0;
    char *filter = xmalloc(FILTER_MAX);
    char *head[] = { "ffmpeg", "-nostdin", "-v", "error", "-y", "-i" };
    for (int i = 0; i < 6; i++) argv[na++] = head[i];
    argv[na++] = names[nn++] = furl(v->path);

    /* every piece gets its own input, numbered from 1 */
    for (int i = 0; i < np; i++) {
        const char *path = p[i].rec < 0 ? v->path : files[p[i].rec].path;
        na += wav_opts(argv + na, path);
        argv[na++] = "-i";
        argv[na++] = names[nn++] = furl(path);

        ADD("[%d:a:0]", i + 1);
        if (p[i].rec < 0) {
            ADD("aresample=async=1:first_pts=0,atrim=start=%.6f:end=%.6f,"
                "asetpts=PTS-STARTPTS,aresample=48000,volume=%.4f", p[i].from, p[i].to, gain);
        } else {
            const Match *m = p[i].m;
            double speed = 1 + m->drift;
            double from = m->offset + speed * p[i].from, to = m->offset + speed * p[i].to;
            double lead = from < 0 ? -from / speed : 0;
            ADD("atrim=start=%.6f:end=%.6f,asetpts=PTS-STARTPTS", from > 0 ? from : 0, to);
            if (fabs(m->drift) * dur > 0.010)    /* more than 10 ms over the clip */
                ADD(",aresample=192000,asetrate=%.3f,aresample=48000", 192000 * speed);
            else
                ADD(",aresample=48000");
            if (lead > 0) ADD(",adelay=delays=%ldS:all=1", lround(lead * 48000));
        }
        if (np > 1) {
            /* same layout and exact length for every piece, with 10 ms fades
               at the joins so they do not click */
            long n = lround(p[i].to * 48000) - lround(p[i].from * 48000);
            ADD(channels(path) == 1 ? ",pan=stereo|c0=c0|c1=c0" : ",aformat=channel_layouts=stereo");
            ADD(",aformat=sample_fmts=s32,apad=whole_len=%ld,atrim=end_sample=%ld", n, n);
            if (i > 0) ADD(",afade=t=in:ss=0:ns=480");
            if (i < np - 1) ADD(",afade=t=out:ss=%ld:ns=480", n > 480 ? n - 480 : 0);
            ADD("[p%d];", i);
        }
    }
    if (np > 1) {
        for (int i = 0; i < np; i++) ADD("[p%d]", i);
        ADD("concat=n=%d:v=0:a=1", np);
    }
    ADD(",apad[a]");

    char length[32];
    snprintf(length, sizeof length, "%.6f", dur);
    char *tout = furl(tmp);
    char *codec = !strcmp(ext, "mkv") ? "flac" : "pcm_s24le";
    char *rest[] = { "-filter_complex", filter, "-map", "0:v:0", "-map", "[a]",
                     "-map_metadata", "0", "-c:v", "copy", "-c:a", codec,
                     "-t", length, tout, NULL };
    memcpy(argv + na, rest, sizeof rest);
    int ok = run(argv, NULL, NULL) == 0 && rename(tmp, out) == 0;
    if (ok) printf("  wrote %s\n", out);
    else { fprintf(stderr, "  FAILED: %s\n", out); unlink(tmp); }
    while (nn) free(names[--nn]);
    free(filter); free(tout); free(out); free(tmp);
    return ok;
}

static const char *clock_str(double sec, char *buf, size_t n)
{
    long t = lround(fabs(sec));
    snprintf(buf, n, "%s%ld:%02ld", sec < 0 && t ? "-" : "", t / 60, t % 60);
    return buf;
}

/* where the video lies on the recording's time line */
static void show_where(const File *v, const File *a, const Match *m)
{
    double total = (double)a->n / RATE, from = m->offset;
    double to = from + (double)v->n / RATE * (1 + m->drift);
    printf("  %-8s ", "where");
    for (int i = 0; i < CELLS; i++) {
        double l = total * i / CELLS, r = total * (i + 1) / CELLS;
        fputs(from < r && to > l ? "\u2588" : "\u2500", stdout);
    }
    putchar('\n');
}

static const char *base_name(const char *path)
{
    const char *s = strrchr(path, '/');
#ifdef _WIN32
    const char *back = strrchr(path, '\\');
    if (back > s) s = back;
#endif
    return s ? s + 1 : path;
}

static void print_match(const File *v, const Match *m)
{
    char t1[24], t2[24];
    double conf = 100.0 * m->agree / m->active;
    double end = m->offset + (double)v->n / RATE * (1 + m->drift);
    printf("  starts at %.4f s in the recording  (%s to %s)\n", m->offset,
           clock_str(m->offset, t1, sizeof t1), clock_str(end, t2, sizeof t2));
    printf("  windows:  %d of %d agree (%.0f%%), %ld hits, next best %ld\n",
           m->agree, m->active, conf, m->votes, m->runner_up);
    if (m->drift != 0) printf("  drift:    %+.1f ppm\n", m->drift * 1e6);
}

/* which part of the new sound comes from where, if it is not one recording */
static void print_timeline(const File *v, const Video *s)
{
    Piece p[2 * MAX_SEG + 1];
    int n = timeline(s, (double)v->n / RATE, p);
    if (n < 2) return;
    printf("  new sound:\n");
    for (int i = 0; i < n; i++) {
        int a = (int)p[i].from / 60, b = (int)p[i].to / 60;
        printf("    %d:%04.1f - %d:%04.1f  %s\n", a, p[i].from - 60 * a, b, p[i].to - 60 * b,
               p[i].rec < 0 ? "camera sound" : base_name(files[p[i].rec].path));
    }
}

static void print_video(const File *v, const Video *s, int level, int stars)
{
    printf("\nVIDEO: %s: %s\n", v->path, level_name[level]);
    if (stars) show_sky(v, "\033[36m");
    int n = s->nseg ? s->nseg : level == UNSURE;
    for (int i = 0; i < n; i++) {
        const Match *m = s->nseg ? &s->seg[i].m : &s->guess;
        if (s->nseg > 1) printf("  -- %s\n", base_name(files[m->audio].path));
        print_match(v, m);
        if (stars) {
            show_where(v, &files[m->audio], m);
            show_stars(v, &files[m->audio], m);
        }
    }
    if (s->nseg) print_timeline(v, s);
}

/* the recording a video is listed under, -1 if none */
static int home_of(const Video *s)
{
    return s->nseg ? s->seg[0].m.audio : s->guess.agree ? s->guess.audio : -1;
}

static double start_of(const Video *s)
{
    return s->nseg ? s->seg[0].m.offset : s->guess.offset;
}

#include "timeline.h"
#include "tui.h"

static void usage(void)
{
    puts("usage: staralign [-R] [--fps N]     interactive: see the timeline of the current\n"
         "                                    folder, untick files, write it\n"
         "       staralign [options] DIR [DIR ...]\n"
         "  Matches every video to the audio recording it belongs to.\n"
         "  Without --write it only reports.\n\n"
         "  -R, --recursive          also search subfolders\n"
         "  -t, --timeline FILE      write an .otio timeline of the original files\n"
         "      --fps N              frame rate of that timeline (default 30)\n"
         "      --keep-camera-sound  do not cut it from the timeline where a recorder plays\n"
         "  -s, --stars              draw the matching constellations\n"
         "  -w, --write              create new videos with the recorder sound\n"
         "  -o, --output DIR         where to put them (default: ./synced)\n"
         "  -c, --min-confidence N   percent of windows that must agree (default 40)\n"
         "      --mkv                MKV with FLAC audio (default: MOV with PCM)\n"
         "  -V, --version            show the version");
}

int main(int argc, char **argv)
{
    static const struct option opts[] = {
        {"write", no_argument, 0, 'w'}, {"output", required_argument, 0, 'o'},
        {"min-confidence", required_argument, 0, 'c'}, {"mkv", no_argument, 0, 'm'},
        {"help", no_argument, 0, 'h'}, {"stars", no_argument, 0, 's'},
        {"recursive", no_argument, 0, 'R'}, {"timeline", required_argument, 0, 't'},
        {"fps", required_argument, 0, 'f'}, {"version", no_argument, 0, 'V'},
        {"keep-camera-sound", no_argument, 0, 'k'}, {0, 0, 0, 0}
    };
    int do_write = 0, stars = 0, recursive = 0, c;
    const char *outdir = "synced", *ext = "mov", *timeline_path = NULL;
    double fps = 30;
    while ((c = getopt_long(argc, argv, "wsRt:o:c:hV", opts, NULL)) != -1) {
        if (c == 'V') { puts("staralign " VERSION); return 0; }
        else if (c == 'w') do_write = 1;
        else if (c == 's') stars = 1;
        else if (c == 'R') recursive = 1;
        else if (c == 'o') outdir = optarg;
        else if (c == 't') timeline_path = optarg;
        else if (c == 'k') keep_camera_sound = 1;
        else if (c == 'f' && atof(optarg) >= 1) fps = atof(optarg);
        else if (c == 'c') min_conf = atof(optarg);
        else if (c == 'm') ext = "mkv";
        else { usage(); return c == 'h' ? 0 : 2; }
    }
    console_setup();
    /* no folder and nothing to produce: show the current folder interactively */
    int interactive = optind == argc && !do_write && !timeline_path &&
                      isatty(STDIN_FILENO) && isatty(STDOUT_FILENO);
    if (optind == argc && !interactive) { usage(); return 2; }

    char *skip = realpath(outdir, NULL);     /* never re-read our own output */
    for (int i = optind; i < argc; i++) scan(argv[i], skip, recursive);
    if (optind == argc) scan(".", skip, recursive);
    if (timeline_path || interactive) {                     /* originals only, not our copies */
        size_t keep = 0;
        for (size_t i = 0; i < nfiles; i++)
            if (!files[i].is_video || !strstr(files[i].path, "_synced."))
                files[keep++] = files[i];
        nfiles = keep;
    }
    qsort(files, nfiles, sizeof *files, by_path);
    size_t nv = 0;
    for (size_t i = 0; i < nfiles; i++) nv += files[i].is_video;
    printf("found %u video and %u audio files\n", (unsigned)nv, (unsigned)(nfiles - nv));
    video_refs = nv == nfiles;          /* no recordings at all */
    if (!nv) return 1;
    if (video_refs) {
        if (!interactive && !timeline_path) {
            puts("no recordings; to line the videos up with each other, run it "
                 "without a folder or use -t");
            return 1;
        }
    }
    fflush(stdout);

    double t0 = omp_get_wtime(), t_decode = 0, t_print = 0;
#pragma omp parallel
#pragma omp single
    for (size_t i = 0; i < nfiles; i++)
#pragma omp task firstprivate(i)
    {
        File *f = &files[i];
        double t = omp_get_wtime();
        f->ok = decode(f);
#pragma omp atomic
        t_decode += omp_get_wtime() - t;
        t = omp_get_wtime();
        if (f->ok) fingerprint(f);
        else fprintf(stderr, "no usable sound, skipped: %s\n", f->path);
#pragma omp atomic
        t_print += omp_get_wtime() - t;
    }
    double t1 = omp_get_wtime();
    build_index();

    Video *res = xmalloc(nfiles * sizeof *res);
    memset(res, 0, nfiles * sizeof *res);
#pragma omp parallel
#pragma omp single
    for (size_t i = 0; i < nfiles; i++)
        if (files[i].is_video && files[i].ok)
#pragma omp task firstprivate(i)
        {
            if (video_refs) match_peers(i, &res[i]);
            else match_video(&files[i], &res[i]);
        }
    choose_all(res, NULL);
    double t2 = omp_get_wtime(), t_write = 0, sec_audio = 0, sec_video = 0;
    for (size_t i = 0; i < nfiles; i++) {
        if (!files[i].ok) continue;
        *(files[i].is_video ? &sec_video : &sec_audio) += (double)files[i].n / RATE;
    }

    if (interactive)
        return run_view(res, ".", fps);

    if (do_write && mkdir(outdir, 0755) && access(outdir, W_OK)) {
        perror(outdir);
        return 1;
    }

    /* one group per recording, its videos in the order they were filmed */
    int failed = 0;
    size_t *order = xmalloc(nfiles * sizeof *order);
    for (size_t r = 0; r < nfiles; r++) {
        const File *rec = &files[r];
        if (rec->is_video || !rec->ok) continue;
        size_t count = 0, used = 0;
        for (size_t i = 0; i < nfiles; i++) {
            if (!files[i].is_video || !files[i].ok) continue;
            int uses = home_of(&res[i]) == (int)r;
            for (int k = 0; k < res[i].nseg; k++) uses |= res[i].seg[k].m.audio == (int)r;
            used += uses;
            if (home_of(&res[i]) != (int)r) continue;
            size_t at = count++;
            for (; at && start_of(&res[order[at - 1]]) > start_of(&res[i]); at--)
                order[at] = order[at - 1];
            order[at] = i;
        }
        char len[24];
        printf("\n=== RECORDING: %s\n    length %s, %u matching video%s\n", rec->path,
               clock_str((double)rec->n / RATE, len, sizeof len), (unsigned)used, used == 1 ? "" : "s");
        if (stars) show_sky(rec, "\033[32m");
        for (size_t i = 0; i < nfiles; i++)
            for (int k = 1; files[i].is_video && files[i].ok && k < res[i].nseg; k++)
                if (res[i].seg[k].m.audio == (int)r && home_of(&res[i]) != (int)r) {
                    printf("    also used by: %s\n",
                           base_name(files[i].path));
                    break;
                }
        for (size_t k = 0; k < count; k++) {
            const File *v = &files[order[k]];
            const Video *s = &res[order[k]];
            print_video(v, s, s->nseg ? MATCH : UNSURE, stars);
            if (do_write && s->nseg) {
                double t = omp_get_wtime();
                failed += !write_video(v, s, outdir, ext);
                t_write += omp_get_wtime() - t;
            }
        }
    }
    free(order);

    int header = 0;
    for (size_t i = 0; !video_refs && i < nfiles; i++) {
        if (!files[i].is_video || !files[i].ok || home_of(&res[i]) >= 0) continue;
        if (!header++) printf("\n=== no recording found\n");
        print_video(&files[i], &res[i], NO_MATCH, stars);
    }

    if (timeline_path) export_timelines(res, timeline_path, fps);

    double total = sec_audio + sec_video, wall = omp_get_wtime() - t0;
    printf("\nspeed (seconds of sound processed per second)\n");
    printf("  input:    %.0f s recordings + %.0f s video sound\n", sec_audio, sec_video);
    printf("  analyse:  %6.2f s  %7.0f x  (decode %.0f%%, fingerprint %.0f%%)\n",
           t1 - t0, total / (t1 - t0 + 1e-9),
           100 * t_decode / (t_decode + t_print + 1e-9),
           100 * t_print / (t_decode + t_print + 1e-9));
    printf("  match:    %6.2f s  %7.0f x\n", t2 - t1, total / (t2 - t1 + 1e-9));
    if (t_write > 0) printf("  write:    %6.2f s\n", t_write);
    printf("  total:    %6.2f s  %7.0f x\n", wall, total / (wall + 1e-9));
    return failed ? 1 : 0;
}
