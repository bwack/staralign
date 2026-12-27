/* What staralign needs on Windows in place of the Linux calls. */
#include <direct.h>
#include <io.h>
#include <windows.h>

#define lstat(path, st)   stat(path, st)
#define realpath(path, x) _fullpath(NULL, path, 0)
#define mkdir(path, mode) _mkdir(path)
#define samepath(a, b)    (!_stricmp(a, b))

/* UTF-8 output, so the braille stars and colours show up */
static void console_setup(void)
{
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD mode;
    SetConsoleOutputCP(CP_UTF8);
    if (GetConsoleMode(h, &mode))
        SetConsoleMode(h, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
}

/* Windows passes one string to a program; quote the arguments the way the
   C runtime on the other side takes them apart again. */
static char *command_line(char *const argv[])
{
    size_t cap = 1;
    for (int i = 0; argv[i]; i++) cap += 2 * strlen(argv[i]) + 3;
    char *cmd = xmalloc(cap), *o = cmd;
    for (int i = 0; argv[i]; i++) {
        if (i) *o++ = ' ';
        *o++ = '"';
        size_t slashes = 0;
        for (const char *p = argv[i]; *p; p++) {
            if (*p == '\\') { slashes++; *o++ = '\\'; continue; }
            if (*p == '"') {
                while (slashes--) *o++ = '\\';
                *o++ = '\\';
            }
            slashes = 0;
            *o++ = *p;
        }
        while (slashes--) *o++ = '\\';
        *o++ = '"';
    }
    *o = 0;
    return cmd;
}

/* Run a program without a shell. If out != NULL, capture its stdout. */
static int run(char *const argv[], char **out, size_t *len)
{
    HANDLE rd = NULL, wr = NULL;
    char *cmd = command_line(argv);
    PROCESS_INFORMATION pi;
    BOOL ok = TRUE;

    /* one spawn at a time, or a child inherits another child's pipe */
#pragma omp critical(spawn)
    {
        STARTUPINFOA si = { .cb = sizeof si };
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
        si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
        si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
        if (out) {
            SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, TRUE };
            ok = CreatePipe(&rd, &wr, &sa, 1 << 20);
            if (ok) SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
            si.hStdOutput = wr;
        }
        if (ok) ok = CreateProcessA(NULL, cmd, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi);
        if (wr) CloseHandle(wr);
    }
    free(cmd);
    if (!ok) {
        fprintf(stderr, "cannot start %s (is it in PATH or next to staralign.exe?)\n", argv[0]);
        if (rd) CloseHandle(rd);
        return -1;
    }
    if (out) {
        size_t cap = 1 << 20, n = 0;
        char *buf = xmalloc(cap);
        for (;;) {
            if (n + 1 >= cap) buf = xrealloc(buf, cap *= 2);
            size_t room = cap - n - 1;
            DWORD got = 0;
            if (!ReadFile(rd, buf + n, room > (1 << 20) ? 1 << 20 : (DWORD)room, &got, NULL) || !got)
                break;
            n += got;
        }
        CloseHandle(rd);
        buf[n] = 0;
        *out = buf;
        *len = n;
    }
    DWORD status = 1;
    WaitForSingleObject(pi.hProcess, INFINITE);
    GetExitCodeProcess(pi.hProcess, &status);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return (int)status;
}
