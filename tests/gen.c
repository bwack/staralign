/* Test sound: a "recorder" track of speech-like babble, and "camera"
   cuts of it with echo, muffling, noise, clock drift and a loud scratch. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#define SR 48000

static double rnd(void) { return rand() / (RAND_MAX + 1.0); }

static void save(const char *p, const float *x, long n)
{
    FILE *f = fopen(p, "wb");
    if (!f) { perror(p); exit(1); }
    fwrite(x, sizeof *x, (size_t)n, f);
    fclose(f);
}

/* Speech-like babble: syllables built from vowels, "sss" and plosives
   ("k", "t": a click and a short puff of noise), in phrases with pauses. */
typedef struct { double b0, a1, a2, y1, y2; } Res;

static Res res(double freq, double bw)
{
    double r = exp(-M_PI * bw / SR);
    return (Res){ 1 - r, 2 * r * cos(2 * M_PI * freq / SR), -r * r, 0, 0 };
}

static double step(Res *f, double in)
{
    double y = f->b0 * in + f->a1 * f->y1 + f->a2 * f->y2;
    f->y2 = f->y1;
    f->y1 = y;
    return y;
}

static long samples(double lo, double hi) { return (long)(SR * (lo + (hi - lo) * rnd())); }

/* scale a finished sound to the wanted peak level and put it on the track */
static void put(float *x, long n, long *pos, const double *s, long len, double level)
{
    double peak = 1e-9;
    for (long k = 0; k < len; k++)
        if (fabs(s[k]) > peak) peak = fabs(s[k]);
    for (long k = 0; k < len && *pos < n; k++, (*pos)++)
        x[*pos] += (float)(level * s[k] / peak);
}

static void vowel(float *x, long n, long *pos)
{
    static const double form[5][3] = {          /* a, e, i, o, u */
        {730, 1090, 2440}, {530, 1840, 2480}, {270, 2290, 3010},
        {570, 840, 2410}, {300, 870, 2240}
    };
    static double s[SR];
    long len = samples(0.09, 0.28);
    int v = (int)(5 * rnd());
    Res f[3];
    for (int i = 0; i < 3; i++) f[i] = res(form[v][i] * (0.9 + 0.2 * rnd()), 70 + 40 * i);
    double f0 = 95 + 60 * rnd(), glide = 0.8 + 0.4 * rnd(), phase = 0, g = 0, prev = 0;
    for (long k = 0; k < len; k++) {
        phase += f0 * (1 + (glide - 1) * k / len) * (1 + 0.02 * (rnd() - 0.5)) / SR;
        double pulse = 0;
        if (phase >= 1) { phase -= 1; pulse = 1; }
        g += 0.08 * (pulse - g);                /* soften the glottal pulse */
        double src = g - prev + 0.0005 * (rnd() - 0.5);
        prev = g;
        double edge = fmin(1.0, fmin(k, len - k) / (0.025 * SR));
        s[k] = edge * (step(&f[0], src) + 0.6 * step(&f[1], src) + 0.3 * step(&f[2], src));
    }
    put(x, n, pos, s, len, 0.12 + 0.14 * rnd());
}

static void hiss(float *x, long n, long *pos)
{
    static double s[SR];
    long len = samples(0.08, 0.22);
    Res f = res(4000 + 2500 * rnd(), 2500);
    double prev = 0;
    for (long k = 0; k < len; k++) {
        double w = rnd() - 0.5;
        s[k] = sin(M_PI * k / len) * step(&f, w - prev);
        prev = w;
    }
    put(x, n, pos, s, len, 0.04 + 0.05 * rnd());
}

static void plosive(float *x, long n, long *pos)
{
    static double s[SR];
    long click = samples(0.002, 0.005), len = click + samples(0.015, 0.05);
    Res f = res(1500 + 3000 * rnd(), 1500);
    *pos += samples(0.025, 0.06);               /* mouth closed */
    for (long k = 0; k < len; k++) {
        double env = k < click ? 1.0 : 0.35 * exp(-3.0 * (k - click) / (len - click));
        s[k] = env * step(&f, rnd() - 0.5);
    }
    put(x, n, pos, s, len, 0.08 + 0.12 * rnd());
}

static void voice(float *x, long n)
{
    long pos = 0;
    while (pos < n) {
        long end = pos + samples(8.0, 12.0);    /* one phrase */
        while (pos < end && pos < n) {
            double r = rnd();
            if (r < 0.45) plosive(x, n, &pos);
            else if (r < 0.70) hiss(x, n, &pos);
            vowel(x, n, &pos);
            r = rnd();
            if (r < 0.25) plosive(x, n, &pos);
            else if (r < 0.40) hiss(x, n, &pos);
            if (rnd() < 0.3) pos += samples(0.05, 0.2);     /* between words */
        }
        pos += samples(1.6, 2.4);               /* breathing pause */
    }
    for (long i = 0; i < n; i++) x[i] += (float)(0.002 * (rnd() - 0.5));
}

/* camera audio starting `at` seconds into the recorder track */
static void camera(const char *path, const float *x, long n, double at, double secs, double drift)
{
    long len = (long)(secs * SR);
    float *y = calloc((size_t)len, sizeof *y);
    double lp = 0;
    for (long i = 0; i < len; i++) {
        double p = (at + (1 + drift) * i / SR) * SR, s = 0;
        long q = (long)floor(p);
        double fr = p - q;
        if (q >= 0 && q + 1 < n) s = x[q] * (1 - fr) + x[q + 1] * fr;
        long e = q - SR / 40;                       /* room echo */
        if (e >= 0 && e < n) s += 0.35 * x[e];
        lp += 0.45 * (s - lp);                      /* muffled */
        y[i] = (float)(0.4 * lp + 0.012 * (rnd() - 0.5));
        if (i > len / 3 && i < len / 3 + 3 * SR)    /* 3 s scratch/bump */
            y[i] += (float)(0.5 * (rnd() - 0.5));
    }
    save(path, y, len);
    free(y);
}

int main(void)
{
    long n = 600L * SR;
    float *x = calloc((size_t)n, sizeof *x), *other = calloc((size_t)(60 * SR), sizeof *other);
    srand(1);
    voice(x, n);
    save("rec.raw", x, n);
    camera("a.raw", x, n, 37.2500, 60, 0);
    camera("b.raw", x, n, 200.1234, 200, 80e-6);    /* drifting camera clock */
    camera("c.raw", x, n, -4.0, 30, 0);             /* camera started first  */
    /* the recorder stops at 300 s and is restarted at 340 s */
    save("part1.raw", x, 300L * SR);
    save("part2.raw", x + 340L * SR, n - 340L * SR);
    camera("d.raw", x, n, 200.0, 240, 0);
    srand(999);
    voice(other, 60 * SR);
    camera("unrelated.raw", other, 60 * SR, 0, 45, 0);
    return 0;
}
