#ifndef _GNU_SOURCE
    #define _GNU_SOURCE
#endif
#include "console.h"
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#if defined(_WIN32) || defined(_WIN64)
    #include <windows.h>
    #include <conio.h>
    #include <io.h>
    #ifndef ENABLE_VIRTUAL_TERMINAL_PROCESSING
        #define ENABLE_VIRTUAL_TERMINAL_PROCESSING 0x0004
    #endif
#else
    #include <errno.h>
    #include <poll.h>
    #include <sys/ioctl.h>
    #include <termios.h>
    #include <unistd.h>
#endif

#define NOTE_SEC 4.0
#define WARN_SEC 12.0
#define FRAME_SEC (1.0 / 60)
#define MAX_NOTES 12
#define ROOM 4 // lines for notes that a block has to leave free

#define MAX(a, b) ((a) > (b) ? (a) : (b))

typedef struct { char* data; size_t size, cap; } Text;
typedef struct { const char* tag; char* text; double until; int warning; } Note;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER; // for all of these
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static pthread_t thread;
static volatile int live;           // there is a terminal, and the thread that draws
static int dirty, quit;
static Note notes[MAX_NOTES];
static int numNotes;
static char *status, *block;
static int blockLive; // see Console_BlockLive
static Text printed;                // what scrolls by and is not written yet
static const uint16_t* bar;
static const uint8_t (*barColors)[3];
static int barCount;
static int colors, trueColors;
static int rows;                    // of the part that is drawn over, the cursor is in the last one. only for whoever draws

static double seconds(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}

// ---- the terminal -------------------------------------------------------------------------------------------------------
static volatile sig_atomic_t forgetRows;  // something else has written to it, the old part is not where it was

#if defined(_WIN32) || defined(_WIN64)
static DWORD oldMode;
static UINT oldCodepage;
static void term_restore(void)
{
    DWORD n;
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    WriteConsoleA(out, "\x1b[0m\x1b[?7h\x1b[?25h", 14, &n, NULL);
    SetConsoleMode(out, oldMode);
    SetConsoleOutputCP(oldCodepage);
}

static BOOL WINAPI term_handler(DWORD event) { (void)event; term_restore(); return FALSE; } // then it ends as usual

static int term_setup(void)
{
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    if (!_isatty(_fileno(stdout)) || !GetConsoleMode(out, &oldMode) || !SetConsoleMode(out, oldMode | ENABLE_VIRTUAL_TERMINAL_PROCESSING)) return 0;
    oldCodepage = GetConsoleOutputCP();
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCtrlHandler(term_handler, TRUE);
    trueColors = 1;
    return 1;
}

static void term_size(int* columns, int* lines)
{
    CONSOLE_SCREEN_BUFFER_INFO info;
    if (!GetConsoleScreenBufferInfo(GetStdHandle(STD_OUTPUT_HANDLE), &info)) return;
    *columns = info.srWindow.Right - info.srWindow.Left + 1;
    *lines = info.srWindow.Bottom - info.srWindow.Top + 1;
}

static void term_write(const char* p, size_t n)
{
    DWORD done;
    while (n && WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), p, (DWORD)n, &done, NULL) && done) { p += done; n -= done; }
}
#else
static struct termios oldTerm;
static volatile sig_atomic_t termChanged;

static void term_write(const char* p, size_t n)
{
    while (n)
    {
        const ssize_t done = write(STDOUT_FILENO, p, n);
        if (done < 0 && errno == EINTR) continue;
        if (done <= 0) return;
        p += done;
        n -= (size_t)done;
    }
}

// these two are also called by the signal handlers, so only what is allowed there.
// keys that are typed would show up in the middle of everything, and the cursor would jump around. (in the background the terminal is not ours)
static void term_apply(void)
{
    struct termios t;
    if (tcgetpgrp(STDIN_FILENO) != getpgrp() || tcgetattr(STDIN_FILENO, &t) != 0) return;
    if (!termChanged) oldTerm = t;
    termChanged = 1;
    t.c_lflag &= ~(tcflag_t)(ECHO | ICANON); // ctrl+C and ctrl+Z go on to work, that is ISIG
    t.c_cc[VMIN] = 1;
    t.c_cc[VTIME] = 0;
    tcsetattr(STDIN_FILENO, TCSANOW, &t);
}

static void term_restore(void)
{
    static const char reset[] = "\x1b[0m\x1b[?7h\x1b[?25h";
    term_write(reset, sizeof(reset) - 1);
    if (!termChanged || tcgetpgrp(STDIN_FILENO) != getpgrp()) return;
    tcflush(STDIN_FILENO, TCIFLUSH); // nobody has read what was typed, the shell should not get it
    tcsetattr(STDIN_FILENO, TCSANOW, &oldTerm);
    termChanged = 0;
}

static void term_handler(int sig)
{
    const int error = errno;
    if (sig == SIGCONT) { term_apply(); forgetRows = 1; }
    else
    {
        term_restore();
        term_write("\n", 1);
        if (sig == SIGTSTP) kill(getpid(), SIGSTOP); // goes on with SIGCONT
        else { signal(sig, SIG_DFL); raise(sig); }
    }
    errno = error;
}

static int term_setup(void)
{
    const char *kind = getenv("TERM"), *depth = getenv("COLORTERM");
    if (!isatty(STDOUT_FILENO) || !kind || !strcmp(kind, "dumb")) return 0;
    trueColors = depth && (strstr(depth, "truecolor") || strstr(depth, "24bit"));
    static const int signals[] = {SIGINT, SIGTERM, SIGHUP, SIGQUIT, SIGTSTP, SIGCONT};
    for (size_t i = 0; i < sizeof(signals) / sizeof(*signals); i++)
    {
        struct sigaction old, act = {0};
        act.sa_handler = term_handler;
        act.sa_flags = SA_RESTART;
        sigemptyset(&act.sa_mask);
        if (sigaction(signals[i], NULL, &old) == 0 && old.sa_handler == SIG_DFL) sigaction(signals[i], &act, NULL); // nohup ignores some, that stays
    }
    term_apply();
    return 1;
}

static void term_size(int* columns, int* lines)
{
    struct winsize size;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &size) != 0 || !size.ws_col || !size.ws_row) return;
    *columns = size.ws_col;
    *lines = size.ws_row;
}
#endif

// ---- keys ---------------------------------------------------------------------------------------------------------------
#if defined(_WIN32) || defined(_WIN64)
int Console_Key(int ms)
{
    if (!live || !_isatty(_fileno(stdin))) return -1;
    for (; !_kbhit(); ms -= 10)
    {
        if (ms <= 0) return 0;
        Sleep(10);
    }
    const int key = _getch();
    if (key == 3) GenerateConsoleCtrlEvent(CTRL_C_EVENT, 0); // ctrl+C, _getch has taken it
    if (key != 0 && key != 0xE0) return key;
    switch (_getch()) // a key without a character is two
    {
        case 72: return KEY_UP;
        case 80: return KEY_DOWN;
        case 77: return KEY_RIGHT;
        case 75: return KEY_LEFT;
    }
    return 0;
}
#else
static int key_byte(int ms) // 0: none in that time, -1: the input is gone
{
    struct pollfd in = {STDIN_FILENO, POLLIN, 0};
    const int n = poll(&in, 1, ms);
    if (n == 0 || (n < 0 && errno == EINTR)) return 0;
    unsigned char c;
    const ssize_t got = n < 0 ? 0 : read(STDIN_FILENO, &c, 1);
    return got == 1 ? c : got < 0 && errno == EINTR ? 0 : -1;
}

int Console_Key(int ms)
{
    if (!live || !isatty(STDIN_FILENO)) return -1;
    if (!termChanged || tcgetpgrp(STDIN_FILENO) != getpgrp()) // in the background the keys are for somebody else
    {
        nanosleep(&(struct timespec){ms / 1000, ms % 1000 * 1000000L}, NULL);
        return 0;
    }
    int c = key_byte(ms);
    if (c != KEY_ESCAPE) return c;
    c = key_byte(30); // the arrows are escape, [ or O, and a letter. they come at once
    if (c <= 0) return KEY_ESCAPE;
    if (c != '[' && c != 'O') return 0; // with alt
    do c = key_byte(30); while (c > 0 && c < '@');
    return c == 'A' ? KEY_UP : c == 'B' ? KEY_DOWN : c == 'C' ? KEY_RIGHT : c == 'D' ? KEY_LEFT : 0;
}
#endif

// ---- texts --------------------------------------------------------------------------------------------------------------
static void text_add(Text* t, const char* p, size_t n)
{
    if (t->size + n > t->cap)
    {
        const size_t cap = (t->size + n) * 2 + 256;
        char* data = realloc(t->data, cap);
        if (!data) return;
        t->data = data;
        t->cap = cap;
    }
    memcpy(t->data + t->size, p, n);
    t->size += n;
}
static void text_puts(Text* t, const char* s) { text_add(t, s, strlen(s)); }

// the length of the escape sequence at p, 0: there is none
static size_t escape_length(const char* p)
{
    if (p[0] != '\x1b' || p[1] != '[') return 0;
    size_t n = 2;
    while (p[n] && (p[n] < '@' || p[n] > '~')) n++;
    return p[n] ? n + 1 : n;
}

// a line, up to its end or as much of it as there are columns. returns where the next one starts, NULL: that was the last one
static const char* text_line(Text* t, const char* p, int columns)
{
    for (size_t n; *p && *p != '\n'; p += n)
    {
        if ((n = escape_length(p)))
        {
            if (colors) text_add(t, p, n);
            continue;
        }
        n = 1;
        while ((p[n] & 0xC0) == 0x80) n++; // utf-8
        if (columns-- > 0 && *p != '\r') text_add(t, p, n);
    }
    return *p ? p + 1 : NULL;
}

// malloced, without the line ends around it
static char* format(const char* fmt, va_list args)
{
    va_list again;
    va_copy(again, args);
    const int n = vsnprintf(NULL, 0, fmt, again);
    va_end(again);
    char* text = n < 0 ? NULL : malloc((size_t)n + 1);
    if (!text) return NULL;
    vsnprintf(text, (size_t)n + 1, fmt, args);
    size_t from = strspn(text, "\r\n"), end = strlen(text);
    while (end > from && (text[end - 1] == '\n' || text[end - 1] == '\r')) end--;
    memmove(text, text + from, end - from);
    text[end - from] = 0;
    return text;
}

static int count_lines(const char* p)
{
    int n = p != NULL;
    for (; p && *p; p++) n += *p == '\n';
    return n;
}

static void print_lines(const char* p) // with the lock. into what scrolls by
{
    while (p)
    {
        p = text_line(&printed, p, 1 << 30);
        text_puts(&printed, "\n");
    }
}

// ---- drawing ------------------------------------------------------------------------------------------------------------
// the color of one of `halves` equal parts of the bar, -1: mostly not done
static int bar_color(int c, int halves)
{
    const int from = (int)((int64_t)barCount * c / halves), to = (int)((int64_t)barCount * (c + 1) / halves);
    int color = -1, done = 0, n = 0;
    for (int i = from; i < to || i == from; i++, n++)
    {
        const int piece = __atomic_load_n(&bar[i], __ATOMIC_RELAXED);
        if (!piece) continue;
        if (!done++) color = piece - 1;
    }
    return done * 2 < n ? -1 : color;
}

// layer: 38 the text color, 48 the one behind it
static void set_color(Text* t, int layer, int color)
{
    char s[32];
    const uint8_t* rgb = color < 0 ? NULL : barColors[color];
    if (!rgb) snprintf(s, sizeof(s), "\x1b[%d;5;236m", layer);
    else if (trueColors) snprintf(s, sizeof(s), "\x1b[%d;2;%d;%d;%dm", layer, rgb[0], rgb[1], rgb[2]);
    else snprintf(s, sizeof(s), "\x1b[%d;5;%dm", layer, 16 + (rgb[0] * 5 + 127) / 255 * 36 + (rgb[1] * 5 + 127) / 255 * 6 + (rgb[2] * 5 + 127) / 255);
    text_puts(t, s);
}

// two parts per cell: the left half block is the left one, what is behind it the right one
static void draw_bar(Text* t, int columns)
{
    int fg = -2, bg = -2; // what is set
    for (int c = 0; c < columns; c++)
    {
        if (!colors) { text_puts(t, bar_color(c, columns) < 0 ? "-" : "#"); continue; }
        const int left = bar_color(c * 2, columns * 2), right = bar_color(c * 2 + 1, columns * 2);
        if (right != bg) set_color(t, 48, bg = right);
        if (left != right && left != fg) set_color(t, 38, fg = left);
        text_puts(t, left == right ? " " : "\xe2\x96\x8c"); // U+258C
    }
}

static void next_row(Text* t, int* n)
{
    if ((*n)++) text_puts(t, C_END "\x1b[K\n");
}

static void draw_lines(Text* t, const char* p, int columns, int* n)
{
    while (p)
    {
        next_row(t, n);
        p = text_line(t, p, columns);
    }
}

// with the lock. everything that is to be written, so that it can be done without it
static void draw(Text* t)
{
    int columns = 80, lines = 24, n = 0;
    term_size(&columns, &lines);
    t->size = 0;
    if (forgetRows) { forgetRows = 0; rows = 0; }
    const int below = count_lines(status) + (bar != NULL);
    const int high = block && count_lines(block) + ROOM + MAX(below, 3) > lines - 1;
    if (high && !blockLive)
    {
        print_lines(block);
        free(block);
        block = NULL;
    }
    text_puts(t, "\r");
    if (rows > 1) { char s[16]; snprintf(s, sizeof(s), "\x1b[%dA", rows - 1); text_puts(t, s); }
    if (printed.size)
    {
        text_puts(t, "\x1b[J");
        text_add(t, printed.data, printed.size);
        printed.size = 0;
    }
    text_puts(t, "\x1b[?25l\x1b[?7l"); // no cursor, and nothing goes on in the next line: the lines have to be where they are expected
    int room = lines - 1 - below - count_lines(block), first = numNotes;
    while (first > 0) // the newest ones that fit
    {
        room -= count_lines(notes[first - 1].text);
        if (room < 0) break;
        first--;
    }
    int fits = lines - 1 - below; // of a live block, which stays even when it is too high
    for (const char* p = block; p && (!blockLive || fits-- > 0);)
    {
        next_row(t, &n);
        p = text_line(t, p, columns);
    }
    for (int i = first; i < numNotes; i++)
    {
        const char* p = notes[i].text;
        for (int k = 0; p; k++)
        {
            next_row(t, &n);
            text_line(t, k ? "  " : notes[i].warning ? C_YELLOW "! " C_END : C_CYAN "> " C_END, 2);
            p = text_line(t, p, columns - 2);
        }
    }
    draw_lines(t, status, columns, &n);
    if (bar) { next_row(t, &n); draw_bar(t, columns); }
    text_puts(t, colors ? C_END "\x1b[J\x1b[?7h" : "\x1b[J\x1b[?7h");
    rows = n;
}

static void* console_thread(void* arg)
{
    (void)arg;
    Text out = {0};
    double drawn = 0.0;
    pthread_mutex_lock(&lock);
    while (!quit)
    {
        const double t = seconds();
        double next = 1e18; // when there is something to do
        for (int i = 0; i < numNotes; i++)
        {
            if (notes[i].until > t) { if (notes[i].until < next) next = notes[i].until; continue; }
            free(notes[i].text);
            memmove(notes + i, notes + i + 1, (size_t)(--numNotes - i) * sizeof(Note));
            i--;
            dirty = 1;
        }
        if (dirty && t - drawn >= FRAME_SEC)
        {
            dirty = 0;
            draw(&out);
            pthread_mutex_unlock(&lock);
            term_write(out.data, out.size);
            pthread_mutex_lock(&lock);
            drawn = t;
            continue;
        }
        if (dirty) next = drawn + FRAME_SEC;
        if (next > 1e17) { pthread_cond_wait(&changed, &lock); continue; }
        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        const double wait = next - t + 0.0005;
        until.tv_sec += (time_t)wait;
        until.tv_nsec += (long)((wait - (double)(time_t)wait) * 1e9);
        if (until.tv_nsec >= 1000000000L) { until.tv_nsec -= 1000000000L; until.tv_sec++; }
        pthread_cond_timedwait(&changed, &lock, &until);
    }
    pthread_mutex_unlock(&lock);
    free(out.data);
    return NULL;
}

void Console_Init(void)
{
    if (live) return;
    const char* none = getenv("NO_COLOR");
    if (!term_setup()) return;
    colors = !(none && *none);
    fflush(stdout);
    if (pthread_create(&thread, NULL, console_thread, NULL) != 0) { term_restore(); return; }
    live = 1;
    atexit(Console_Close);
}

void Console_Close(void)
{
    pthread_mutex_lock(&lock);
    if (!live || quit) { pthread_mutex_unlock(&lock); return; }
    quit = 1;
    pthread_cond_signal(&changed);
    pthread_mutex_unlock(&lock);
    pthread_join(thread, NULL);
    pthread_mutex_lock(&lock);
    print_lines(block);
    for (int i = 0; i < numNotes; i++) // what went wrong may be why it ends
        if (notes[i].warning) print_lines(notes[i].text);
    numNotes = 0;
    free(block);
    block = NULL;
    free(status);
    status = NULL;
    bar = NULL;
    Text out = {0};
    draw(&out);
    live = 0;
    pthread_mutex_unlock(&lock);
    term_write(out.data, out.size);
    free(out.data);
    term_restore();
}

// ---- what is said -------------------------------------------------------------------------------------------------------
// no terminal: right into the output, with `between` the lines and `end` after them
static void print_plain(const char* text, const char* between, const char* end)
{
    Text t = {0};
    while (text)
    {
        text = text_line(&t, text, 1 << 30);
        if (text) text_puts(&t, between);
    }
    text_puts(&t, end);
    fwrite(t.data, 1, t.size, stdout);
    fflush(stdout);
    free(t.data);
}

static void wake(void)
{
    if (!dirty) pthread_cond_signal(&changed);
    dirty = 1;
}

static void add_note(const char* tag, int warning, char* text)
{
    if (!text) return;
    pthread_mutex_lock(&lock);
    if (!live)
    {
        print_plain(text, "\n", "\n");
        pthread_mutex_unlock(&lock);
        free(text);
        return;
    }
    int i = 0; // the one that goes: with the same tag or the same text, or the oldest if there are too many
    while (i < numNotes && !(tag && notes[i].tag && !strcmp(tag, notes[i].tag)) && strcmp(text, notes[i].text)) i++;
    if (i == numNotes && numNotes == MAX_NOTES) i = 0;
    if (i < numNotes)
    {
        free(notes[i].text);
        memmove(notes + i, notes + i + 1, (size_t)(--numNotes - i) * sizeof(Note));
    }
    notes[numNotes++] = (Note){tag, text, seconds() + (warning ? WARN_SEC : NOTE_SEC), warning};
    wake();
    pthread_mutex_unlock(&lock);
}

#define FORMAT(to) char* to; do { va_list args_; va_start(args_, fmt); to = format(fmt, args_); va_end(args_); } while (0)

void Console_Note(const char* fmt, ...) { FORMAT(text); add_note(NULL, 0, text); }
void Console_NoteAs(const char* tag, const char* fmt, ...) { FORMAT(text); add_note(tag, 0, text); }
void Console_Warn(const char* fmt, ...) { FORMAT(text); add_note(NULL, 1, text); }

void Console_Block(const char* fmt, ...)
{
    FORMAT(text);
    if (!text) return;
    pthread_mutex_lock(&lock);
    if (live)
    {
        free(block);
        block = text;
        blockLive = 0;
        wake();
    }
    else
    {
        print_plain(text, "\n", "\n");
        free(text);
    }
    pthread_mutex_unlock(&lock);
}

void Console_BlockLive(const char* fmt, ...)
{
    FORMAT(text);
    if (!text) return;
    pthread_mutex_lock(&lock);
    if (live)
    {
        free(block);
        block = text;
        blockLive = 1;
        wake();
    }
    else free(text);
    pthread_mutex_unlock(&lock);
}

int Console_IsLive(void)
{
    pthread_mutex_lock(&lock);
    const int is = live;
    pthread_mutex_unlock(&lock);
    return is;
}

void Console_Fatal(const char* fmt, ...)
{
    FORMAT(text);
    Console_Close();
    fprintf(stderr, "%s\n", text ? text : "out of memory");
    exit(1);
}

void Console_Status(const char* fmt, ...)
{
    FORMAT(text);
    pthread_mutex_lock(&lock);
    if (live)
    {
        char* old = status;
        status = text && *text ? text : NULL;
        if (!status) free(text);
        if (old || status) wake();
        free(old);
    }
    else
    {
        if (text && *text) print_plain(text, " | ", "    \r"); // each one is written over the last, that only works with one line
        free(text);
    }
    pthread_mutex_unlock(&lock);
}

void Console_Bar(const uint16_t* pieces, int count, const uint8_t (*rgb)[3])
{
    pthread_mutex_lock(&lock);
    bar = live && count > 0 ? pieces : NULL;
    barCount = count;
    barColors = rgb;
    if (live) wake();
    pthread_mutex_unlock(&lock);
}
