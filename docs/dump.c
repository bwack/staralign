/* Exports what staralign computes for one video/recording pair, as JSON.
   cc -O2 -w -fopenmp -o dump dump.c -lm
   ./dump recording.wav video.mp4 > data.json
   python3 render.py data.json algorithm.png\n   With only a recording:  ./dump recording.wav > p.json; python3 phrase.py p.json phrase.png */
#define main staralign_main
#include "../staralign.c"
#undef main

#define T0   4.6        /* excerpt shown: seconds into the video */
#define SPAN 3.0

static void excerpt(const File *f, double from, double span)
{
    float re[NFFT], im[NFFT], cs[NFFT / 2], sn[NFFT / 2];
    size_t s = (size_t)(from * RATE), n = (size_t)(span * RATE);
    for (int i = 0; i < NFFT / 2; i++) {
        cs[i] = (float)cos(2 * M_PI * i / NFFT);
        sn[i] = -(float)sin(2 * M_PI * i / NFFT);
    }
    printf("{\"wave\":[");
    for (size_t i = 0; i < n; i += 4) printf("%s%.4f", i ? "," : "", f->pcm[s + i]);
    printf("],\"spec\":[");
    size_t t0 = s / HOP, frames = (size_t)(span * FPS);
    for (size_t t = t0; t < t0 + frames; t++) {
        for (int i = 0; i < NFFT; i++) {
            re[i] = f->pcm[t * HOP + i] * (0.5f - 0.5f * (float)cos(2 * M_PI * i / NFFT));
            im[i] = 0;
        }
        fft(re, im, cs, sn);
        printf("%s[", t > t0 ? "," : "");
        for (int k = 0; k < NBIN; k++)
            printf("%s%.1f", k ? "," : "", log(re[k] * re[k] + im[k] * im[k] + 1e-10));
        printf("]");
    }
    printf("],\"peaks\":[");
    int first = 1;
    for (size_t i = 0; i < f->npeaks; i++) {
        double t = (double)f->peaks[i].t / FPS - t0 / FPS;
        if (t < 0 || t >= span) continue;
        printf("%s[%.4f,%d]", first ? "" : ",", t, f->peaks[i].f);
        first = 0;
    }
    printf("]}");
}

/* the first phrase: from the start up to the first pause of over a second */
static int phrase(char *path)
{
    File f = { .path = path };
    if (!decode(&f)) return 1;
    fingerprint(&f);
    size_t step = RATE / 50, quiet = 0, end = 0;
    for (size_t i = 0; i + step <= f.n && !end; i += step) {
        double e = 0;
        for (size_t k = 0; k < step; k++) e += (double)f.pcm[i + k] * f.pcm[i + k];
        quiet = sqrt(e / step) < 0.01 ? quiet + step : 0;
        if (quiet > RATE && i > quiet) end = i + step - quiet;
    }
    if (!end) return 1;
    double span = (double)end / RATE + 0.3;
    printf("{\"span\":%.3f,\"phrase\":", span);
    excerpt(&f, 0, span);
    printf("}\n");
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 2) return phrase(argv[1]);
    if (argc != 3) return 2;
    nfiles = 2;
    files = calloc(2, sizeof *files);
    files[0] = (File){ .path = argv[1] };
    files[1] = (File){ .path = argv[2], .is_video = 1 };
    for (int i = 0; i < 2; i++) {
        if (!(files[i].ok = decode(&files[i]))) return 1;
        fingerprint(&files[i]);
    }
    build_index();
    const File *a = &files[0], *v = &files[1];
    Match m = match_pair(v, 0);
    if (m.audio < 0) return 1;

    printf("{\"offset\":%.6f,\"votes\":%ld,\"next\":%ld,\"agree\":%d,\"active\":%d,",
           m.offset, m.votes, m.runner_up, m.agree, m.active);
    printf("\"reclen\":%.3f,\"t0\":%.3f,\"span\":%.3f,\"camera\":", (double)a->n / RATE, T0, SPAN);
    excerpt(v, T0, SPAN);
    printf(",\"recorder\":");
    excerpt(a, m.offset + T0, SPAN);

    /* votes: every matching pair says "the video starts here" */
    size_t vframes = (v->n - NFFT) / HOP + 1, n = (a->n - NFFT) / HOP + 1 + vframes;
    unsigned *hist = calloc(n, sizeof *hist);
    for (size_t i = 0; i < v->nmarks; i++) {
        uint32_t h = v->marks[i].hash;
        if (bucket[h + 1] - bucket[h] > MAX_BUCKET) continue;
        for (uint32_t p = bucket[h]; p < bucket[h + 1]; p++)
            hist[post[p].t + vframes - v->marks[i].t]++;
    }
    printf(",\"votehist\":[");
    int first = 1;
    for (size_t i = 0; i < n; i++)
        if (hist[i]) {
            printf("%s[%.3f,%u]", first ? "" : ",", ((long)i - (long)vframes) / FPS, hist[i]);
            first = 0;
        }

    /* fine alignment: the same correlation refine() does, for one window */
    const long R = RATE / 20;
    long base = lround(lround(m.offset * FPS) / FPS * RATE), start = (long)(T0 * RATE);
    size_t len = (size_t)(WIN_SEC * RATE);
    printf("],\"coarse\":%.6f,\"xcorr\":[", (double)base / RATE);
    for (long lag = -R; lag <= R; lag++) {
        double xy = 0, xx = 0, yy = 0;
        for (size_t i = 0; i < len; i++) {
            long p = start + (long)i, q = p + base + lag;
            double x = v->pcm[p] - v->pcm[p - 1], y = a->pcm[q] - a->pcm[q - 1];
            xy += x * y; xx += x * x; yy += y * y;
        }
        printf("%s[%.3f,%.4f]", lag > -R ? "," : "", 1000.0 * lag / RATE, fabs(xy) / sqrt(xx * yy));
    }
    printf("]}\n");
    return 0;
}
