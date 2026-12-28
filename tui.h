/*
 * Run with no folder: a terminal view of the timeline, where files can be left out before the
 * .otio is written.  Tracks on the left, numbered segments to the right.
 */
#include <signal.h>
#include <stdarg.h>
#ifdef _WIN32
#include <conio.h>
#else
#include <poll.h>
#include <sys/ioctl.h>
#include <termios.h>
#endif

enum { K_UP = 1000, K_DOWN, K_LEFT, K_RIGHT };

#ifdef _WIN32
static void raw_mode(int on) { (void)on; }

static int read_key(void)
{
    int c = _getch();
    if (c != 0 && c != 224) return c;
    c = _getch();
    return c == 72 ? K_UP : c == 80 ? K_DOWN : c == 75 ? K_LEFT : c == 77 ? K_RIGHT : 0;
}

static void screen_size(int *w, int *h)
{
    CONSOLE_SCREEN_BUFFER_INFO i;
    *w = 80;
    *h = 25;
    if (GetConsoleScreenBufferInfo(GetStdHandle(STD_OUTPUT_HANDLE), &i)) {
        *w = i.srWindow.Right - i.srWindow.Left + 1;
        *h = i.srWindow.Bottom - i.srWindow.Top + 1;
    }
}
#else
static struct termios cooked;

static void raw_mode(int on)
{
    static int saved;
    if (!saved) saved = !tcgetattr(STDIN_FILENO, &cooked);
    struct termios t = cooked;
    if (on) {
        t.c_lflag &= ~(tcflag_t)(ICANON | ECHO | ISIG);
        t.c_cc[VMIN] = 1;
        t.c_cc[VTIME] = 0;
    }
    if (saved) tcsetattr(STDIN_FILENO, TCSANOW, &t);
}

static int next_byte(int wait_ms)
{
    struct pollfd p = { STDIN_FILENO, POLLIN, 0 };
    unsigned char c;
    if (poll(&p, 1, wait_ms) <= 0 || read(STDIN_FILENO, &c, 1) != 1) return -1;
    return c;
}

static int read_key(void)
{
    int c = next_byte(-1);
    if (c < 0) return 'q';
    if (c != 27 || next_byte(50) != '[') return c;
    c = next_byte(50);
    return c == 'A' ? K_UP : c == 'B' ? K_DOWN : c == 'D' ? K_LEFT : c == 'C' ? K_RIGHT : 0;
}

static void screen_size(int *w, int *h)
{
    struct winsize s;
    *w = 80;
    *h = 25;
    if (!ioctl(STDOUT_FILENO, TIOCGWINSZ, &s) && s.ws_col && s.ws_row) {
        *w = s.ws_col;
        *h = s.ws_row;
    }
}
#endif

static void full_screen(int on)
{
    fputs(on ? "\033[?1049h\033[?25l" : "\033[?25h\033[?1049l", stdout);
    fflush(stdout);
    raw_mode(on);
}

static void interrupted(int sig)
{
    (void)sig;
    full_screen(0);
    _exit(130);
}

typedef struct Place { int set; long first, at; } Place;

typedef struct {
    char *off, *by_clock;
    int *num, *group;                /* per file: its number, its group     */
    int *row, rows;                  /* the listed files                    */
    int cursor, top, zoom, scroll, timeline;
    struct Place *set;               /* which files belong together         */
} View;

static const int colours[] = {36, 33, 35, 32, 34, 31};

static void time_label(double sec, char *buf, size_t n)
{
    long t = (long)sec;
    snprintf(buf, n, "%ld:%02ld", t / 60, t % 60);
}

#define MAXW 512

/* one track: the clips of `track` as [---4---] on a line of w columns */
static void draw_track(const View *v, const char *label, const Item *item, int n, int track,
                       int w, long total, int selected)
{
    char text[MAXW];
    int who[MAXW];
    for (int c = 0; c < w; c++) { text[c] = '.'; who[c] = -1; }
    double per = (double)w * v->zoom / (total ? total : 1);
    for (int i = 0; i < n; i++) {
        if (item[i].track != track) continue;
        long c0 = (long)(item[i].start * per) - v->scroll;
        long c1 = (long)((item[i].start + item[i].len) * per) - v->scroll;
        char num[12];
        int digits = snprintf(num, sizeof num, "%d", v->num[item[i].file]);
        /* a short clip may grow to show its number, up to the next one */
        long limit = w + v->scroll;
        for (int k = 0; k < n; k++)
            if (k != i && item[k].track == track && item[k].start >= item[i].start + item[i].len) {
                long s = (long)(item[k].start * per) - v->scroll;
                if (s < limit) limit = s;
            }
        if (c1 - c0 < digits + 2) c1 = c0 + digits + 2 <= limit ? c0 + digits + 2 : limit;
        if (c1 <= c0) c1 = c0 + 1;
        long size = c1 - c0;
        for (long c = c0; c < c1; c++) {
            if (c < 0 || c >= w) continue;
            long at = c - c0, from = (size - digits) / 2;
            char ch = '-';
            if (size >= digits + 2 && at == 0) ch = '[';
            else if (size >= digits + 2 && at == size - 1) ch = ']';
            else if (size >= digits && at >= from && at < from + digits) ch = num[at - from];
            else if (size < digits) ch = '|';
            text[c] = ch;
            who[c] = item[i].file;
        }
    }
    printf(" %-3s ", label);
    int last = -2;
    for (int c = 0; c < w; c++) {
        if (who[c] != last) {
            last = who[c];
            if (last < 0) fputs("\033[0;90m", stdout);
            else printf("\033[0;%s%dm", last == selected ? "7;1;" : "",
                        colours[(v->num[last] - 1) % 6]);
        }
        putchar(text[c]);
    }
    fputs("\033[0m\033[K\n", stdout);
}

static void status_of(const View *v, const Video *res, size_t f, char *buf, size_t n)
{
    int used = 0;                              /* does a video take its sound? */
    for (size_t i = 0; !files[f].is_video && i < nfiles; i++)
        for (int k = 0; files[i].is_video && files[i].ok && !v->off[i] && k < res[i].nseg; k++)
            used |= res[i].seg[k].m.audio == (int)f;
    if (v->off[f]) snprintf(buf, n, "left out");
    else if (!files[f].ok) snprintf(buf, n, "no sound");
    else if (!files[f].is_video) snprintf(buf, n, used ? "recording" : "recording, unused");
    else if (res[f].nseg) {
        const Match *m = &res[f].seg[0].m;
        snprintf(buf, n, "match %d%%", 100 * m->agree / m->active);
    } else if (video_refs) {
        const Match *best = NULL;              /* a ticked video it matches  */
        for (int k = 0; k < res[f].npeer; k++)
            if (!v->off[res[f].peer[k].audio] && (!best || res[f].peer[k].votes > best->votes))
                best = &res[f].peer[k];
        if (best) snprintf(buf, n, "match %d%% with %d", 100 * best->agree / best->active,
                           v->num[best->audio]);
        else snprintf(buf, n, "no match");
    } else snprintf(buf, n, v->by_clock[f] ? "by file name" : "not matched");
    if (!v->off[f] && chosen_track[f]) {
        size_t used_len = strlen(buf);
        snprintf(buf + used_len, n - used_len, ", set to V%d", chosen_track[f]);
    }
}

/* path below the folder we were started in, e.g. "dir1/a.mp4" */
static const char *shown_name(size_t f)
{
    const char *p = files[f].path;
    return p[0] == '.' && p[1] == '/' ? p + 2 : p;
}

/* list order: the files of a folder together, the top folder first */
static int by_folder(const void *a, const void *b)
{
    const char *x = shown_name((size_t)*(const int *)a);
    const char *y = shown_name((size_t)*(const int *)b);
    size_t dx = (size_t)(base_name(x) - x), dy = (size_t)(base_name(y) - y);
    int c = strncmp(x, y, dx < dy ? dx : dy);
    if (!c && dx != dy) c = dx < dy ? -1 : 1;
    return c ? c : strcmp(x + dx, y + dy);
}

/* List order: files that match each other are kept together, and both the
   groups and the files in them follow the timeline. */
static const Place *places;                  /* per file, used while sorting */

static int by_place(const void *a, const void *b)
{
    const Place *x = &places[*(const int *)a], *y = &places[*(const int *)b];
    if (x->first != y->first) return x->first < y->first ? -1 : 1;
    if (x->set != y->set) return x->set - y->set;
    if (x->at != y->at) return x->at < y->at ? -1 : 1;
    return by_folder(a, b);
}

static int root_of(const Place *p, int f)
{
    while (p[f].set != f) f = p[f].set;
    return f;
}

/* sorts v->row and returns which group each file belongs to */
static Place *group_rows(View *v, const Video *res, const Plan *plan)
{
    Place *p = xmalloc(nfiles * sizeof *p);
    for (size_t f = 0; f < nfiles; f++) p[f] = (Place){ (int)f, LONG_MAX, LONG_MAX };

    for (size_t i = 0; i < nfiles; i++) {
        if (!files[i].is_video || !files[i].ok) continue;
        for (int k = 0; k < res[i].ncand; k++)
            if (level_of(&res[i].cand[k], min_conf) == MATCH)
                p[root_of(p, res[i].cand[k].audio)].set = root_of(p, (int)i);
        for (int k = 0; k < res[i].npeer; k++)
            p[root_of(p, res[i].peer[k].audio)].set = root_of(p, (int)i);
    }
    for (size_t f = 0; f < nfiles; f++) p[f].set = root_of(p, (int)f);

    long end = 0;                        /* later timelines come after */
    for (int g = 0; g < plan->ngroups; g++) {
        long last = end;
        for (int i = 0; i < plan->g[g].n; i++) {
            const Item *it = &plan->g[g].item[i];
            if (end + it->start < p[it->file].at) p[it->file].at = end + it->start;
            if (end + it->start + it->len > last) last = end + it->start + it->len;
        }
        end = last;
    }
    for (size_t f = 0; f < nfiles; f++)
        if (p[f].at < p[p[f].set].first) p[p[f].set].first = p[f].at;
    for (size_t f = 0; f < nfiles; f++) p[f].first = p[p[f].set].first;

    places = p;
    qsort(v->row, (size_t)v->rows, sizeof *v->row, by_place);
    for (int r = 0; r < v->rows; r++) v->num[v->row[r]] = r + 1;
    return p;
}

/* the bracket in front of the files of one group */
static const char *bracket(const View *v, int r)
{
    int set = v->set[v->row[r]].set;
    int above = r > 0 && v->set[v->row[r - 1]].set == set;
    int below = r + 1 < v->rows && v->set[v->row[r + 1]].set == set;
    return above ? below ? "\u2502" : "\u2514" : below ? "\u250c" : " ";
}

static void draw(View *v, const Video *res, const double *len, const Arranged *t,
                 int ngroups, double fps, const char *title, const char *message)
{
    int cols, lines;
    screen_size(&cols, &lines);
    int w = cols - 6;
    if (w > MAXW) w = MAXW;
    if (w < 20) w = 20;

    long total = 1;
    for (int i = 0; i < t->nv; i++)
        if (t->video[i].start + t->video[i].len > total) total = t->video[i].start + t->video[i].len;
    for (int i = 0; i < t->na; i++)
        if (t->audio[i].start + t->audio[i].len > total) total = t->audio[i].start + t->audio[i].len;

    int tracks = t->nvideo + t->naudio;
    int list = lines - tracks - 8;
    if (list < 3) list = 3;
    if (list > v->rows) list = v->rows;
    if (v->cursor < v->top) v->top = v->cursor;
    if (v->cursor >= v->top + list) v->top = v->cursor - list + 1;
    if (v->top > v->rows - list) v->top = v->rows - list;

    int max_scroll = w * (v->zoom - 1);
    if (v->scroll > max_scroll) v->scroll = max_scroll;
    if (v->scroll < 0) v->scroll = 0;

    printf("\033[H\033[1m staralign  %.40s\033[0m  %g fps", title, fps);
    if (ngroups > 1) printf("   timeline %d of %d (Tab)", v->timeline + 1, ngroups);
    if (v->zoom > 1) printf("   zoom %dx", v->zoom);
    printf("\033[K\n\033[K\n");

    for (int r = v->top; r < v->top + list; r++) {
        size_t f = (size_t)v->row[r];
        char dur[24], status[32];
        time_label(len[f], dur, sizeof dur);
        status_of(v, res, f, status, sizeof status);
        int room = 34;                        /* wider for long folder paths */
        for (int k = 0; k < v->rows; k++) {
            int n = (int)strlen(shown_name((size_t)v->row[k]));
            if (n > room) room = n;
        }
        if (room > cols - 42) room = cols - 42;
        if (room < 12) room = 12;
        /* too long: cut after the folder, keeping it and the end of the name */
        const char *name = shown_name(f), *dots = "";
        int folder = (int)(base_name(name) - name), keep = 0;
        if ((int)strlen(name) > room) {
            if (folder < room - 12) keep = folder;    /* else no space for it */
            name += strlen(name) - (size_t)(room - 3 - keep);
            while ((*name & 0xc0) == 0x80) name++;       /* whole UTF-8 chars */
            dots = "...";
        }
        printf("%s%s%c [%c] \033[%dm%3d\033[39m  %.*s%s%-*s %6s  %s\033[0m\033[K\n",
               r == v->cursor ? "\033[1m" : "", bracket(v, r), r == v->cursor ? '>' : ' ',
               v->off[f] ? ' ' : 'x', colours[(v->num[f] - 1) % 6], v->num[f],
               keep, shown_name(f), dots, room - keep - (int)strlen(dots), name, dur, status);
    }
    printf("\033[K\n");

    int selected = v->row[v->cursor];
    char label[16];
    for (int k = t->nvideo - 1; k >= 0; k--) {          /* V1 nearest the audio */
        snprintf(label, sizeof label, "V%d", k + 1);
        draw_track(v, label, t->video, t->nv, k, w, total, selected);
    }
    for (int k = 0; k < t->naudio; k++) {
        snprintf(label, sizeof label, "A%d", k + 1);
        draw_track(v, label, t->audio, t->na, k, w, total, selected);
    }

    /* time ruler */
    char ruler[MAXW + 16];
    memset(ruler, ' ', sizeof ruler);
    double per = (double)w * v->zoom / total;
    for (int c = 0; c < w - 6; c += 12) {
        char at[24];
        time_label((c + v->scroll) / per / fps, at, sizeof at);
        ruler[c] = '|';
        memcpy(ruler + c + 1, at, strlen(at));
    }
    printf("     \033[90m%.*s\033[0m\033[K\n", w, ruler);
    if (message[0]) printf(" \033[1m%.*s\033[0m\033[K\n", cols - 2, message);
    else printf(" %.*s\033[K\n %.*s\033[K\n",
                cols - 2, "up/down select  space tick  u/d video track up/down  a automatic track",
                cols - 2, "+/- zoom  left/right scroll  c camera sound  w write  q quit");
    printf("\033[J");
    fflush(stdout);
}

static void write_from_view(const Plan *plan, const char *suggest, double fps)
{
    char path[4096], line[4096];
    full_screen(0);
    printf("Timeline file [%s]: ", suggest);
    fflush(stdout);
    if (!fgets(line, sizeof line, stdin)) line[0] = 0;
    line[strcspn(line, "\r\n")] = 0;
    snprintf(path, sizeof path, "%s", line[0] ? line : suggest);
    for (int g = 0; g < plan->ngroups; g++) {
        char out[4096];
        group_path(out, sizeof out, path, g);
        Arranged t = arrange(plan->g[g].item, plan->g[g].n);
        if ((t.nv || t.na) && new_name(out, sizeof out) && write_otio(out, &t, fps))
            printf("  wrote %s\n", out);
        arranged_free(&t);
    }
    printf("Press Enter to go back.");
    fflush(stdout);
    if (!fgets(line, sizeof line, stdin)) line[0] = 0;
    full_screen(1);
}

static int run_view(Video *res, const char *dir, double fps)
{
    View v = { .zoom = 1 };
    double *len = durations();
    v.off = calloc(nfiles, 1);
    v.num = xmalloc(nfiles * sizeof *v.num);
    v.row = xmalloc(nfiles * sizeof *v.row);
    chosen_track = calloc(nfiles, sizeof *chosen_track);
    chosen_when = calloc(nfiles, sizeof *chosen_when);
    int choices = 0;
    if (!v.off || !chosen_track || !chosen_when) exit(1);
    for (size_t i = 0; i < nfiles; i++) v.row[v.rows++] = (int)i;
    Plan first = make_plan(res, len, fps, v.off);       /* everything ticked */
    v.set = group_rows(&v, res, &first);
    plan_free(&first);

    char *full = realpath(dir, NULL), suggest[4096], title[256];
    snprintf(title, sizeof title, "%s", base_name(full ? full : dir));
    snprintf(suggest, sizeof suggest, "%s/%s.otio", dir, title[0] ? title : "timeline");
    free(full);

    signal(SIGINT, interrupted);
    signal(SIGTERM, interrupted);
    full_screen(1);
    for (;;) {
        Plan plan = make_plan(res, len, fps, v.off);
        v.group = plan.group;
        v.by_clock = plan.by_clock;
        if (v.timeline >= plan.ngroups) v.timeline = 0;
        Arranged t = arrange(plan.g[v.timeline].item, plan.g[v.timeline].n);
        draw(&v, res, len, &t, plan.ngroups, fps, title, "");

        int key = read_key(), f = v.row[v.cursor], w, h;
        screen_size(&w, &h);
        if (key == K_UP && v.cursor > 0) v.cursor--;
        else if (key == K_DOWN && v.cursor < v.rows - 1) v.cursor++;
        else if ((key == 'u' || key == 'd') && files[f].is_video) {
            for (int i = 0; i < t.nv; i++) {
                if (t.video[i].file != f) continue;       /* not on screen */
                int to = t.video[i].track + (key == 'u' ? 2 : 0);      /* 1 = V1 */
                if (to >= 1 && to <= t.nv) {
                    chosen_track[f] = to;
                    chosen_when[f] = ++choices;
                }
                break;
            }
        }
        else if (key == 'a') chosen_track[f] = 0;
        else if (key == ' ') {
            v.off[f] = !v.off[f];
            if (!files[f].is_video) choose_all(res, v.off);   /* use others  */
        }
        else if ((key == '+' || key == '=') && v.zoom < 64) {
            v.zoom *= 2;
            v.scroll = v.scroll * 2 + (w - 6) / 2;    /* keep the middle     */
        } else if (key == '-' && v.zoom > 1) {
            v.zoom /= 2;
            v.scroll = (v.scroll - (w - 6) / 2) / 2;
        } else if (key == K_LEFT) v.scroll -= (w - 6) / 4;
        else if (key == K_RIGHT) v.scroll += (w - 6) / 4;
        else if (key == '\t') v.timeline = (v.timeline + 1) % plan.ngroups;
        else if (key == 'c') keep_camera_sound = !keep_camera_sound;
        else if (key == 'w') write_from_view(&plan, suggest, fps);

        arranged_free(&t);
        plan_free(&plan);
        if (key == 'q' || key == 3) break;
    }
    full_screen(0);
    free(v.off); free(v.num); free(v.row); free(v.set); free(len);
    free(chosen_track); free(chosen_when);
    chosen_track = chosen_when = NULL;
    return 0;
}
