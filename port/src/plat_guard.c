/*
 * The guardian (docs/port/README.md "Crash reports"): a player sees why the game ended, in a window, on Windows and on
 * Linux alike.
 *
 * A run that shows a window starts as the guardian: before anything else (plat_main.c, after the settings and the
 * language) the program starts itself again with the same arguments (TTT_GUARDED=1 in the copy's environment) and
 * waits for that copy, the game. The guardian does nothing else, so it never takes part in the crash it reports: the
 * game writes its report (plat_crash.c: a crash report from its signal handler, an error report from Port_Fatal) and
 * ends; the guardian, a process in a sound state, then reads the report the game left (written since the guardian
 * started, with a "guardian" line naming this process: TTT_GUARDED holds its id) and shows it in an error window (Port_WindowMessage, SDL's message box): what happened, the version,
 * the system, the processor, the memory, the graphics card, the VBlank, netplay, the game data and the report's file
 * name (not its folder, which holds the user's name: the window's "Open the folder" button shows it), to photograph
 * or send. Then it ends as the game did (the same exit code, or the same signal).
 *
 * A window is shown for a crash (a signal that means a fault or an abort; on Windows an exception code, even one that
 * left no report, such as a stack overflow) and for an exit with an error the game reported. Nothing is shown when
 * the game ended normally, was ended from outside (SIGTERM, SIGKILL, Ctrl+C) or exited with a code but no report.
 *
 * No guardian: runs without a window (headless, TTT_FRAMES, self-tests, tests' hidden windows), TTT_GUARD=0, or when
 * the copy cannot be started (the game then runs in this process, as before). TTT_GUARD=1 makes one in any run;
 * TTT_GUARD=print too, writing the window's text on stdout instead of showing it (tests). `ttt --error-dialog
 * <report>` shows the window of a report file and exits (with TTT_GUARD=print: writes it).
 *
 * The netplay restart from the overlay keeps the guardian on Linux (exec in place: the same process); on Windows the
 * new process starts its own (plat_net.c Port_NetRestart).
 */
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif
#include "plat_lang.h"
#include "plat_os.h"
#include "plat_settings.h"

const char *Port_CrashDir(void);          /* plat_crash.c */
const char *Port_CrashMachine(int which); /* plat_crash.c: 0 system, 1 processor, 2 memory */
const char *Port_BuildVersion(void);      /* plat_crash.c */
void Port_CrashStamp(char out[16]);       /* plat_crash.c: the UTC time as report names give it */
int Port_WindowWanted(void);              /* plat_window.c */
int Port_WindowMessage(const char *title, const char *text, const char *const *buttons, int n);
int Port_WindowOpenUrl(const char *url);

#if defined(_WIN32)
#define PLATFORM "Windows x86-64"
#elif defined(__x86_64__)
#define PLATFORM "Linux x86-64"
#else
#define PLATFORM "Linux x86"
#endif

#define REPORT_MAX 16384

static char sText[REPORT_MAX];
static int sPrint; /* TTT_GUARD=print */

/* ---------------------------------------------------------------------------------------------- the report */

/* The value of "key: " at the start of a line of the report (copied into out[n], "" when missing). */
static void field(const char *report, const char *key, char *out, size_t n) {
    size_t k = strlen(key);
    const char *p = report;
    out[0] = 0;
    while (p != NULL && *p) {
        if (strncmp(p, key, k) == 0 && p[k] == ':' && p[k + 1] == ' ') {
            const char *v = p + k + 2;
            size_t len = strcspn(v, "\r\n");
            snprintf(out, n, "%.*s", (int)(len < n ? len : n - 1), v);
            return;
        }
        p = strchr(p, '\n');
        p = p != NULL ? p + 1 : NULL;
    }
}

/* The game's report: the newest ttt-<kind>-<UTC time>-<pid>.txt of the reports' folder written since the guardian
   started (its time not before `since`) whose "guardian" line is this process's id (the game's own id is not known
   here: on Windows the copy starts the game once more, plat_os_win32.c PlatOs_MemPrepare). Read into out[n], its file
   name into name[nn]: 1, or 0 when there is none. */
static int find_report(const char *since, char *out, size_t n, char *name, size_t nn) {
    static char text[REPORT_MAX];
    const char *dir = Port_CrashDir();
    char best[256] = "", bestTime[16] = "", path[1400], me[24], g[24];
    PlatOsDir *d = PlatOs_DirOpen(dir);
    const char *e;
    FILE *f;
    snprintf(me, sizeof me, "%ld", (long)getpid());
    if (sPrint) {
        printf("ttt: guard search: %s, since %s, guardian %s\n", dir, since, me);
    }
    if (d == NULL) {
        return 0;
    }
    while ((e = PlatOs_DirNext(d)) != NULL) {
        size_t el = strlen(e), got;
        const char *t = strncmp(e, "ttt-", 4) == 0 ? strchr(e + 4, '-') : NULL;
        if (t == NULL || el >= sizeof best || el < 4 || strcmp(e + el - 4, ".txt") != 0 || strlen(++t) < 15 ||
            strncmp(t, since, 15) < 0 || strncmp(t, bestTime, 15) < 0) {
            continue;
        }
        snprintf(path, sizeof path, "%s/%s", dir, e);
        if ((f = fopen(path, "rb")) == NULL) {
            continue;
        }
        got = fread(text, 1, sizeof text - 1, f);
        fclose(f);
        text[got] = 0;
        field(text, "guardian", g, sizeof g);
        if (strcmp(g, me) == 0) {
            snprintf(best, sizeof best, "%s", e);
            snprintf(bestTime, sizeof bestTime, "%.15s", t);
            snprintf(out, n, "%s", text);
        }
    }
    PlatOs_DirClose(d);
    if (best[0] == 0) {
        return 0;
    }
    snprintf(name, nn, "%s", best);
    return 1;
}

/* ---------------------------------------------------------------------------------------------- the window */

/* An exception code that ended a Windows program, in words (the common ones). */
static const char *exception_name(unsigned code) {
    switch (code) {
    case 0xC0000005u:
        return "access violation";
    case 0xC00000FDu:
        return "stack overflow";
    case 0xC000001Du:
        return "illegal instruction";
    case 0xC0000094u:
        return "integer division by zero";
    case 0xC0000409u:
        return "fail fast (stack buffer overrun or abort)";
    case 0xC0000374u:
        return "heap corruption";
    case 0xC0000017u:
        return "out of memory";
    default:
        return "exception";
    }
}

static int put_line(int k, const char *label, const char *value) {
    if (value[0] == 0 || k >= (int)sizeof sText - 1) {
        return k;
    }
    return k + snprintf(sText + k, sizeof sText - (size_t)k, "%s: %s\n", label, value);
}

/* The window's text from a report (or, without one, from how the game ended and this machine). */
static void compose(const char *report, const char *name, int crashed, int how, unsigned code) {
    char what[600], build[160], system[200], cpu[160], memory[40], gpu[200], vb[24], net[40], data[200], when[120];
    char fn[200];
    int k;
    if (report != NULL) {
        field(report, "error", what, sizeof what);
        if (what[0] == 0) {
            char sig[80];
            field(report, "signal", sig, sizeof sig);
            field(report, "function", fn, sizeof fn);
            snprintf(what, sizeof what, "%s%s%s", sig, fn[0] ? " in " : "", fn);
        }
        field(report, "build", build, sizeof build);
        field(report, "platform", gpu, sizeof gpu);
        if (gpu[0]) {
            size_t bl = strlen(build);
            snprintf(build + bl, sizeof build - bl, " (%s)", gpu);
        }
        field(report, "system", system, sizeof system);
        field(report, "cpu", cpu, sizeof cpu);
        field(report, "memory", memory, sizeof memory);
        field(report, "gpu", gpu, sizeof gpu);
        field(report, "last vblank", vb, sizeof vb);
        field(report, "netplay", net, sizeof net);
        field(report, "game data", data, sizeof data);
    } else {
        if (how == 1 && code >= 0xC0000000u) {
            snprintf(what, sizeof what, "%s (0x%08X)", exception_name(code), code);
        } else if (how == 1) {
            snprintf(what, sizeof what, "signal %u", code);
        } else {
            snprintf(what, sizeof what, "exit code %u", code);
        }
        snprintf(build, sizeof build, "%s (%s)", Port_BuildVersion(), PLATFORM);
        snprintf(system, sizeof system, "%s", Port_CrashMachine(0));
        snprintf(cpu, sizeof cpu, "%s", Port_CrashMachine(1));
        snprintf(memory, sizeof memory, "%s", Port_CrashMachine(2));
        gpu[0] = vb[0] = net[0] = data[0] = 0;
    }
    when[0] = 0;
    if (vb[0]) {
        snprintf(when, sizeof when, "VBlank %s%s%s", vb, net[0] ? ", netplay " : "", net);
    }
    k = snprintf(sText, sizeof sText, "%s\n\n",
                 crashed ? Tr("error.crashed", "The game closed because of an error.")
                         : Tr("error.stopped", "The game stopped because of an error."));
    k = put_line(k, Tr("error.what", "What happened"), what);
    k = put_line(k, Tr("error.version", "Version"), build);
    k = put_line(k, Tr("error.system", "System"), system);
    k = put_line(k, Tr("error.cpu", "Processor"), cpu);
    k = put_line(k, Tr("error.memory", "Memory"), memory);
    k = put_line(k, Tr("error.gpu", "Graphics"), gpu);
    k = put_line(k, Tr("error.when", "When"), when);
    k = put_line(k, Tr("error.data", "Game data"), data);
    if (k < (int)sizeof sText - 1) {
        k += snprintf(sText + k, sizeof sText - (size_t)k, "\n");
    }
    k = put_line(k, Tr("error.report", "Report"), name != NULL ? name : Tr("error.no_report", "none"));
    if (k < (int)sizeof sText - 1) {
        snprintf(sText + k, sizeof sText - (size_t)k, "\n%s",
                 Tr("error.photo", "Please send a photo of this window, or the report file. They hold no personal "
                                   "data."));
    }
}

/* file:///<the reports' folder>, '\' as '/' and the bytes a URL cannot hold as %XX. */
static void folder_url(char *out, size_t n) {
    const char *p = Port_CrashDir();
    size_t k = (size_t)snprintf(out, n, "file://%s", p[0] == '/' ? "" : "/");
    for (; *p && k + 4 < n; p++) {
        unsigned char c = (unsigned char)*p;
        if (c == '\\') {
            out[k++] = '/';
        } else if (c <= ' ' || c >= 0x7F || c == '%' || c == '#' || c == '?') {
            k += (size_t)snprintf(out + k, n - k, "%%%02X", c);
        } else {
            out[k++] = (char)c;
        }
    }
    out[k] = 0;
}

/* Shows sText (print mode or no window possible: on stdout / stderr). */
static void show(int haveReport) {
    const char *title = Tr("error.title", "Tekken Tag Tournament: error");
    const char *buttons[2];
    int n = 0, hit;
    if (sPrint) {
        printf("ttt: guard: %s\n%s\nttt: guard: end\n", title, sText);
        fflush(stdout);
        return;
    }
    if (haveReport) {
        buttons[n++] = Tr("error.open_folder", "Open the folder");
    }
    buttons[n++] = Tr("error.close", "Close");
    while ((hit = Port_WindowMessage(title, sText, buttons, n)) == 0 && haveReport) {
        char url[1600];
        folder_url(url, sizeof url);
        Port_WindowOpenUrl(url); /* then the window again, until Close */
    }
    if (hit < 0) {
        fprintf(stderr, "ttt: guard: %s\n%s\n", title, sText);
    }
}

/* ---------------------------------------------------------------------------------------------- the guardian */

static int crash_signal(unsigned sig) {
#ifdef _WIN32
    return sig >= 0xC0000000u && sig != 0xC000013Au; /* (not Ctrl+C's STATUS_CONTROL_C_EXIT) */
#else
    return sig == SIGSEGV || sig == SIGBUS || sig == SIGILL || sig == SIGFPE || sig == SIGABRT || sig == SIGSYS ||
           sig == SIGTRAP;
#endif
}

/* After the game: the window when it crashed or reported an error, then this process ends as the game did. */
static void after(const char *since, int how, unsigned code) {
    static char report[REPORT_MAX];
    char name[256];
    int have = find_report(since, report, sizeof report, name, sizeof name);
    int crashed = how == 1 && crash_signal(code);
    if (crashed || (how == 0 && code != 0 && have)) {
        compose(have ? report : NULL, have ? name : NULL, crashed, how, code);
        show(have);
    }
    fflush(NULL);
#ifndef _WIN32
    if (how == 1) {
        signal((int)code, SIG_DFL);
        raise((int)code);
        _exit(128 + (int)code);
    }
#endif
    _exit((int)code);
}

/* `ttt --error-dialog <report>`: the window of that report, then exit 0 (1 when it cannot be read). */
static void dialog_args(int argc, char **argv) {
    static char report[REPORT_MAX];
    const char *name;
    size_t got;
    FILE *f;
    int i;
    for (i = 1; i + 1 < argc && strcmp(argv[i], "--error-dialog") != 0; i++) {
    }
    if (i + 1 >= argc) {
        return;
    }
    if ((f = fopen(argv[i + 1], "rb")) == NULL) {
        fprintf(stderr, "ttt: --error-dialog: cannot read %s\n", argv[i + 1]);
        exit(1);
    }
    got = fread(report, 1, sizeof report - 1, f);
    fclose(f);
    report[got] = 0;
    for (name = argv[i + 1] + strlen(argv[i + 1]); name > argv[i + 1] && name[-1] != '/' && name[-1] != '\\'; name--) {
    }
    compose(report, name, strncmp(report, "Tekken Tag Tournament PC port: crash report", 43) == 0, 0, 0);
    show(0);
    fflush(NULL);
    exit(0);
}

/* plat_main.c, after the settings and the language: returns in the game's process (or when there is no guardian);
   the guardian itself ends in after(). */
void Port_GuardMain(int argc, char **argv) {
    const char *g = getenv("TTT_GUARD");
    char me[24], since[16];
    unsigned code = 0;
    long pid;
    int how;
    sPrint = g != NULL && strcmp(g, "print") == 0;
    dialog_args(argc, argv);
    if (getenv("TTT_GUARDED") != NULL || (g != NULL && *g && !sPrint && atoi(g) == 0)) {
        return;
    }
    if (!sPrint && !(g != NULL && atoi(g) == 1) && !Port_WindowWanted()) {
        return;
    }
    Settings_Unexport(); /* (the game reads the settings file itself: its values must not reach it as variables) */
    snprintf(me, sizeof me, "%ld", (long)getpid());
    PlatOs_SetEnv("TTT_GUARDED", me, 1); /* (the game's reports name it: find_report) */
    Port_CrashStamp(since);
    fflush(NULL);
    pid = PlatOs_SpawnSelf(argv);
    if (pid < 0) {
        PlatOs_UnsetEnv("TTT_GUARDED"); /* the game in this process, as without a guardian */
        Settings_Load();                /* (its variables again) */
        return;
    }
    PlatOs_GuardSignals(pid);
    how = PlatOs_WaitChild(pid, &code);
    if (how < 0) {
        _exit(1);
    }
    after(since, how, code);
}
