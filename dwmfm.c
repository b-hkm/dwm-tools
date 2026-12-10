/*
 * dwmfm - a tiny file manager for dwm
 *
 * One C file, no dependencies beyond libc.  Fullscreen TUI (drawn on
 * stderr) that lives happily inside a tiled st window.  At exit the
 * final working directory is printed on stdout, so the shell can follow
 * along with:
 *
 *     cd -- "$(dwmfm)"
 *
 * Keys:  j/k, arrows   move          h/l, arrows   up / in
 *        Enter         open/edit     v             view (see below)
 *        .             toggle hidden
 *        /             filter        s             sort: name/size/date
 *        g/G           top/bottom    Home/End      top/bottom
 *        PgUp/PgDn     page          ^U/^D        page
 *        D             delete        r             rename
 *        m             mkdir         n             new file
 *        !             shell         q             quit
 *        In prompts: arrows/Home/End move, Backspace/Delete edit, ESC cancels.
 *
 * Enter opens text files in $VISUAL/$EDITOR and everything else with
 * xdg-open.  Directories with content are deleted after two confirms.
 *
 * v previews in the terminal, reusing tools that already exist:
 *   text    less (or more)
 *   images  kitten icat in kitty (real pixels through kitty's graphics
 *           protocol), else chafa / viu / timg / img2txt / jp2a
 *   video   mpv --vo=kitty-unicode or --vo=kitty in kitty (real
 *           pixels), mpv --vo=tct elsewhere; audio: plain mpv
 *   PDF     built-in pager around pdftoppm: pages are rendered and
 *           shown one at a time (j/k page, +/- zoom, q quits)
 * After raster viewers dwmfm waits for a key before redrawing, and all
 * viewer output is routed to the terminal instead of stdout, so
 * previews work even when dwmfm's stdout is captured by the wrapper.
 *
 * Released into the public domain (Unlicense); see LICENSE.
 */

#define _GNU_SOURCE

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <locale.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <wchar.h>

#define PATHMAX 4096
#define NAMEMAX 256
#define PBUFSZ (PATHMAX + NAMEMAX)   /* cwd + '/' + name */
#define HISTMAX 64

#define C_DIR  "\033[1;34m"
#define C_EXEC "\033[1;32m"
#define C_LINK "\033[36m"
#define C_DIM  "\033[2m"
#define C_ERR  "\033[31m"
#define C_INV  "\033[7m"
#define C_RST  "\033[0m"

#define HINTS_FULL "j/k move  h/l dir  Enter open  v view  / find  s sort  . hid  D del  r ren  m mk  n new  ! sh  q quit"
#define HINTS_MIN  "j/k h/l Enter  v view  / find  s sort  . hid  D del  ! sh  q quit"

#define APPNAME "dwmfm"
#define CHIPW   ((int)sizeof(APPNAME) + 2)   /* " name " plus trailing space */

enum {
        KEY_UP = 0x101, KEY_DOWN, KEY_LEFT, KEY_RIGHT,
        KEY_HOME, KEY_END, KEY_DELETE, KEY_PGUP, KEY_PGDN,
        KEY_EOF, KEY_RESIZE
};

typedef struct {
        char name[NAMEMAX];
        mode_t mode;
        off_t size;
        time_t mtime;
} Entry;

struct hist {
        char path[PATHMAX];
        int cur;
};

static Entry *ents;
static int nents, nents_total, ecap;
static int cur, top;
static int showhidden;
static int sortmode;               /* 0 name, 1 size, 2 date */
static char filter[128];
static char cwd[PATHMAX];
static char errmsg[256];
static struct hist hist[HISTMAX];
static int nhist;

static int rawfd;                  /* terminal session active */
static int altscreen;               /* alternate screen buffer shown */
static struct termios savedtio, rawtio;

static void die(const char *msg)
{
        fprintf(stderr, "dwmfm: %s\n", msg);
        exit(1);
}

static void seterr(const char *fmt, ...)
{
        va_list ap;

        va_start(ap, fmt);
        vsnprintf(errmsg, sizeof(errmsg), fmt, ap);
        va_end(ap);
}

static void printsp(int n)
{
        static char sp[512];
        static int init;

        if (n <= 0)
                return;
        if (!init) {
                memset(sp, ' ', sizeof(sp));
                init = 1;
        }
        while (n > 0) {
                int c = n > (int)sizeof(sp) ? (int)sizeof(sp) : n;
                fwrite(sp, 1, (size_t)c, stderr);
                n -= c;
        }
}

/* Append formatted text to a fixed buffer without ever overflowing;
 * returns the new offset (clamped to n-1). */
static int appr(char *b, size_t n, int off, const char *fmt, ...)
{
        va_list ap;
        int w;

        if (off >= (int)n - 1)
                return off;
        va_start(ap, fmt);
        w = vsnprintf(b + off, n - (size_t)off, fmt, ap);
        va_end(ap);
        if (w < 0 || off + w >= (int)n)
                return (int)n - 1;
        return off + w;
}

/* Copy src into dst clipped to maxw display columns; "..." on cut.
 * Returns the display width of the result (for column alignment). */
static int clipname(char *dst, size_t dstn, const char *src, int maxw)
{
        char tmp[640];
        mbstate_t ps;
        wchar_t wc;
        size_t rn;
        int i, j, w, cw, n, cut;

        if (maxw < 6)
                maxw = 6;
        i = j = w = 0;
        cut = 0;
        memset(&ps, 0, sizeof(ps));
        while (src[i]) {
                rn = mbrtowc(&wc, src + i, 6, &ps);
                if (rn == 0 || rn == (size_t)-1 || rn == (size_t)-2) {
                        memset(&ps, 0, sizeof(ps));
                        n = 1;
                        wc = (wchar_t)(unsigned char)src[i];
                } else {
                        n = (int)rn;
                }
                cw = wcwidth(wc);
                if (cw < 0)
                        cw = 1;
                if (w + cw > maxw - 3) {
                        cut = 1;
                        break;
                }
                if (j + n + 4 < (int)sizeof(tmp)) {
                        memcpy(tmp + j, src + i, (size_t)n);
                        j += n;
                }
                w += cw;
                i += n;
        }
        if (cut && j + 3 < (int)sizeof(tmp)) {
                memcpy(tmp + j, "...", 3);
                j += 3;
        }
        tmp[j] = '\0';
        snprintf(dst, dstn, "%s", tmp);
        return w + (cut ? 3 : 0);
}

/* Display width of the first len bytes of s. */
static int dispwidth(const char *s, int len)
{
        mbstate_t ps;
        wchar_t wc;
        size_t rn;
        int i = 0, w = 0, cw;

        memset(&ps, 0, sizeof(ps));
        while (i < len) {
                rn = mbrtowc(&wc, s + i, (size_t)(len - i), &ps);
                if (rn == 0 || rn == (size_t)-1 || rn == (size_t)-2) {
                        memset(&ps, 0, sizeof(ps));
                        rn = 1;
                        wc = L'?';
                }
                cw = wcwidth(wc);
                if (cw < 0)
                        cw = 1;
                w += cw;
                i += (int)rn;
        }
        return w;
}

static void fmtsize(off_t s, char *b, size_t n)
{
        if (s < 0)
                snprintf(b, n, "?");
        else if (s < 1024)
                snprintf(b, n, "%lldB", (long long)s);
        else if (s < 1024 * 1024)
                snprintf(b, n, "%.1fK", (double)s / 1024.0);
        else if (s < 1024LL * 1024 * 1024)
                snprintf(b, n, "%.1fM", (double)s / 1048576.0);
        else
                snprintf(b, n, "%.1fG", (double)s / 1073741824.0);
}

/* "Nov 24 12:34" for recent files, "Nov 24  2026" for old ones. */
static void fmtdate(time_t t, char *b, size_t n)
{
        struct tm tm;
        time_t now = time(NULL);

        if (t <= 0) {
                snprintf(b, n, "-");
                return;
        }
        localtime_r(&t, &tm);
        if (now - t > 182 * 24 * 60 * 60 || t - now > 60 * 60)
                strftime(b, n, "%b %d  %Y", &tm);
        else
                strftime(b, n, "%b %d %H:%M", &tm);
}

static int termrows(void)
{
        struct winsize ws;

        if (ioctl(STDERR_FILENO, TIOCGWINSZ, &ws) < 0 || ws.ws_row < 3)
                return 24;
        return ws.ws_row;
}

static int termcols(void)
{
        struct winsize ws;

        if (ioctl(STDERR_FILENO, TIOCGWINSZ, &ws) < 0 || ws.ws_col < 20)
                return 80;
        return ws.ws_col;
}

/* Read one byte with a 0.1s timeout; -1 if none. Used for CSI tails. */
static int pollextra(void)
{
        unsigned char c;
        struct termios t;
        ssize_t r;

        if (tcgetattr(STDIN_FILENO, &t) != 0)
                return -1;
        t.c_cc[VMIN] = 0;
        t.c_cc[VTIME] = 1;
        if (tcsetattr(STDIN_FILENO, TCSANOW, &t) != 0)
                return -1;
        r = read(STDIN_FILENO, &c, 1);
        tcsetattr(STDIN_FILENO, TCSANOW, &rawtio);
        return (r == 1) ? c : -1;
}

static int readkey(void)
{
        unsigned char c;
        ssize_t r;

        for (;;) {
                r = read(STDIN_FILENO, &c, 1);
                if (r == 1)
                        break;
                if (r == 0)
                        return KEY_EOF;
                if (errno == EINTR)
                        return KEY_RESIZE;
                if (errno == EIO || errno == EBADF)
                        return KEY_EOF;
                die("read() failed");
        }
        if (c == 0x1b) {
                int c2 = pollextra();
                if (c2 == '[' || c2 == 'O') {
                        switch (pollextra()) {
                        case 'A': return KEY_UP;
                        case 'B': return KEY_DOWN;
                        case 'C': return KEY_RIGHT;
                        case 'D': return KEY_LEFT;
                        case 'H': return KEY_HOME;
                        case 'F': return KEY_END;
                        case '1': return pollextra() == '~' ? KEY_HOME : 0x1b;
                        case '3': return pollextra() == '~' ? KEY_DELETE : 0x1b;
                        case '4': return pollextra() == '~' ? KEY_END : 0x1b;
                        case '5': return pollextra() == '~' ? KEY_PGUP : 0x1b;
                        case '6': return pollextra() == '~' ? KEY_PGDN : 0x1b;
                        default: return 0x1b;
                        }
                }
                return c2 < 0 ? 0x1b : c2;   /* lone ESC or M-x */
        }
        return c;
}

static void onwinch(int sig)
{
        (void)sig;                       /* just interrupt read() */
}

static void onfatal(int sig)
{
        (void)sig;
        fputs("\033[?25h\033[7h\033[?1049l", stderr);
        tcsetattr(STDIN_FILENO, TCSANOW, &savedtio);
        _exit(128 + sig);
}

static void cleanup(void)
{
        if (!rawfd)
                return;
        rawfd = 0;
        tcsetattr(STDIN_FILENO, TCSANOW, &savedtio);
        fputs("\033[7h\033[?25h\033[?1049l", stderr);
}

static void termsetup(void)
{
        struct sigaction sa;

        if (!isatty(STDIN_FILENO) || !isatty(STDERR_FILENO))
                die("stdin/stderr must be a tty");
        tcgetattr(STDIN_FILENO, &savedtio);
        rawtio = savedtio;
        rawtio.c_lflag &= ~(ECHO | ICANON | ISIG | IEXTEN);
        rawtio.c_cc[VMIN] = 1;
        rawtio.c_cc[VTIME] = 0;
        tcsetattr(STDIN_FILENO, TCSANOW, &rawtio);
        rawfd = 1;
        atexit(cleanup);
        fputs("\033[?1049h\033[?25l\033[7l\033[2J", stderr);
        altscreen = 1;

        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = onwinch;
        sigaction(SIGWINCH, &sa, NULL);
        sa.sa_handler = onfatal;
        sigaction(SIGINT, &sa, NULL);
        sigaction(SIGTERM, &sa, NULL);
        sigaction(SIGHUP, &sa, NULL);
}

static void setcooked(void)
{
        if (rawfd)
                tcsetattr(STDIN_FILENO, TCSANOW, &savedtio);
}

static void setrawmode(void)
{
        if (rawfd)
                tcsetattr(STDIN_FILENO, TCSANOW, &rawtio);
}

/* Single-quote a string for safe use in sh -c "..." */
static void sq(const char *s, char *out, size_t n)
{
        size_t j = 0;

        out[j++] = '\'';
        for (; *s && j + 5 < n; s++) {
                if (*s == '\'') {
                        out[j++] = '\'';
                        out[j++] = '\\';
                        out[j++] = '\'';
                        out[j++] = '\'';
                } else {
                        out[j++] = *s;
                }
        }
        out[j++] = '\'';
        out[j] = '\0';
}

/* Run cmd via /bin/sh in the current directory, waiting for it.
 * The child's stdout is redirected onto stderr so that output still
 * reaches the real terminal when dwmfm's stdout is captured by the cd
 * wrapper.  Returns the exit status, or -1 on failure. */
static int runwait(const char *cmd)
{
        pid_t pid;
        int st = -1, ok = 0;

        fflush(NULL);
        setcooked();
        pid = fork();
        if (pid < 0) {
                seterr("fork: %s", strerror(errno));
                setrawmode();
                return -1;
        }
        if (pid == 0) {
                dup2(STDERR_FILENO, STDOUT_FILENO);
                execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
                _exit(127);
        }
        while (!ok) {
                if (waitpid(pid, &st, 0) == pid)
                        ok = 1;
                else if (errno != EINTR)
                        break;
        }
        setrawmode();
        return ok && WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

/* Double-fork: run argv detached (used for xdg-open). */
static void runbg(char *const argv[])
{
        pid_t pid;

        fflush(NULL);
        pid = fork();
        if (pid < 0) {
                seterr("fork: %s", strerror(errno));
                return;
        }
        if (pid == 0) {
                pid = fork();
                if (pid < 0)
                        _exit(1);
                if (pid == 0) {
                        dup2(STDERR_FILENO, STDOUT_FILENO);
                        execvp(argv[0], argv);
                        _exit(127);
                }
                _exit(0);
        }
        waitpid(pid, NULL, 0);
}

/* Is cmd present in PATH and executable? */
static int hascmd(const char *name)
{
        char pbuf[PBUFSZ];
        char *paths, *p;

        paths = getenv("PATH");
        if (!paths || !(paths = strdup(paths)))
                return 0;
        for (p = strtok(paths, ":"); p; p = strtok(NULL, ":")) {
                snprintf(pbuf, sizeof(pbuf), "%s/%s", p, name);
                if (access(pbuf, X_OK) == 0) {
                        free(paths);
                        return 1;
                }
        }
        free(paths);
        return 0;
}

/* Run "prog 'quoted-arg'" via /bin/sh, waiting for it. */
static void runcmd1(const char *prog, const char *arg)
{
        char q[PATHMAX * 4];
        char cmd[PATHMAX * 4 + 64];

        sq(arg, q, sizeof(q));
        snprintf(cmd, sizeof(cmd), "%s %s", prog, q);
        runwait(cmd);
}

static void editfile(const char *path)
{
        const char *ed;

        ed = getenv("VISUAL");
        if (!ed || !*ed)
                ed = getenv("EDITOR");
        if (!ed || !*ed)
                ed = "vi";
        runcmd1(ed, path);
}

/* Does name end with one of the extensions (or equal one)? */
static int extmatch(const char *name, const char *const exts[])
{
        const char *e = strrchr(name, '.');
        int i;

        for (i = 0; exts[i]; i++)
                if ((e && !strcasecmp(e + 1, exts[i])) ||
                    !strcasecmp(name, exts[i]))
                        return 1;
        return 0;
}

static int istext(const char *path, const char *name)
{
        static const char *exts[] = {
                "txt", "md", "markdown", "c", "h", "cc", "cpp", "cxx", "hpp",
                "py", "rb", "pl", "go", "rs", "js", "ts", "jsx", "tsx",
                "sh", "bash", "zsh", "fish", "awk", "sed", "conf", "cfg",
                "ini", "toml", "yaml", "yml", "json", "xml", "html", "htm",
                "css", "scss", "csv", "tsv", "log", "diff", "patch", "mk",
                "tex", "bib", "org", "nix", "lua", "vim", "sql", "r", "m",
                "ps1", "bat", "service", "desktop", "gitignore",
                "gitattributes", "dockerfile", "env", "properties",
                "Makefile", "makefile", "LICENSE", "README", "CHANGELOG",
                "NEWS", "AUTHORS", NULL
        };
        char buf[2];
        int fd;

        if (extmatch(name, exts))
                return 1;
        fd = open(path, O_RDONLY);
        if (fd >= 0) {
                if (read(fd, buf, 2) == 2 && buf[0] == '#' && buf[1] == '!') {
                        close(fd);
                        return 1;
                }
                close(fd);
        }
        return 0;
}

static int isimage(const char *name)
{
        static const char *exts[] = {
                "png", "jpg", "jpeg", "gif", "bmp", "webp", "svg",
                "ico", "tiff", "tif", "ppm", "pgm", "pnm", "xbm",
                "xpm", "heic", "avif", "qoi", "psd", NULL
        };
        return extmatch(name, exts);
}

static int isvideo(const char *name)
{
        static const char *exts[] = {
                "mp4", "mkv", "webm", "avi", "mov", "flv", "ogv",
                "m4v", "wmv", "mpg", "mpeg", "3gp", "ts", "vob",
                NULL
        };
        return extmatch(name, exts);
}

static int isaudio(const char *name)
{
        static const char *exts[] = {
                "mp3", "flac", "ogg", "oga", "opus", "wav", "m4a",
                "aac", "aiff", "wv", "mid", NULL
        };
        return extmatch(name, exts);
}

static int ispdf(const char *name)
{
        static const char *exts[] = { "pdf", NULL };

        return extmatch(name, exts);
}

static int entcmp(const void *pa, const void *pb)
{
        const Entry *a = pa, *b = pb;
        int ad = S_ISDIR(a->mode), bd = S_ISDIR(b->mode);
        int ah = a->name[0] == '.', bh = b->name[0] == '.';

        if (ad != bd)
                return bd - ad;              /* directories first */
        if (sortmode == 1 && a->size != b->size)
                return (a->size < b->size) ? 1 : -1;
        if (sortmode == 2 && a->mtime != b->mtime)
                return (a->mtime < b->mtime) ? 1 : -1;
        if (ah != bh)
                return bh - ah;              /* hidden after visible */
        return strcoll(a->name, b->name);
}

static void fullpath(char *out, size_t n, const char *name)
{
        snprintf(out, n, "%s/%s", cwd, name);
}

static void reload(void)
{
        DIR *d;
        struct dirent *de;
        struct stat st;
        char path[PBUFSZ];
        Entry e;

        if (getcwd(cwd, sizeof(cwd)) == NULL)
                die("getcwd() failed");
        d = opendir(".");
        if (!d) {
                seterr("opendir: %s", strerror(errno));
                nents = nents_total = 0;
                return;
        }
        nents = nents_total = 0;
        while ((de = readdir(d))) {
                if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
                        continue;
                if (!showhidden && de->d_name[0] == '.')
                        continue;
                nents_total++;
                if (filter[0] && !strcasestr(de->d_name, filter))
                        continue;
                if (nents == ecap) {
                        ecap = ecap ? ecap * 2 : 256;
                        ents = realloc(ents, (size_t)ecap * sizeof(*ents));
                        if (!ents)
                                die("out of memory");
                }
                snprintf(e.name, sizeof(e.name), "%s", de->d_name);
                snprintf(path, sizeof(path), "%s/%s", cwd, e.name);
                e.mode = 0;
                e.size = -1;
                e.mtime = 0;
                if (lstat(path, &st) == 0) {
                        e.mode = st.st_mode;
                        e.size = st.st_size;
                        e.mtime = st.st_mtime;
                }
                ents[nents++] = e;
        }
        closedir(d);
        qsort(ents, (size_t)nents, sizeof(*ents), entcmp);
}

static const char *hints(void)
{
        return termcols() >= 102 ? HINTS_FULL : HINTS_MIN;
}

static void draw(void)
{
        char hb[PATHMAX], db[PATHMAX], rb[192], rt[192];
        const char *home, *disp;
        int nr = termrows() - 2;
        int nc = termcols();
        int namew = nc - 24;             /* name + 1 + size(8) + 1 + date(12) */
        int i, shown, y, hw, rw;

        if (namew < 12)
                namew = 12;

        /* clamp cursor and scroll window */
        if (nents > 0) {
                if (cur >= nents)
                        cur = nents - 1;
                if (cur < 0)
                        cur = 0;
        } else {
                cur = 0;
        }
        if (top > nents - 1)
                top = nents - 1;
        if (top < 0)
                top = 0;
        if (cur < top)
                top = cur;
        if (cur >= top + nr)
                top = cur - nr + 1;
        if (top < 0)
                top = 0;
        if (nents <= nr)
                top = 0;

        fputs("\033[H\033[2J", stderr);

        /* header: chip + path + dim state info on the right */
        disp = cwd;
        home = getenv("HOME");
        if (home && *home) {
                size_t hl = strlen(home);
                if (!strncmp(cwd, home, hl) && (cwd[hl] == '/' || cwd[hl] == '\0')) {
                        snprintf(db, sizeof(db), "~%s", cwd + hl);
                        disp = db;
                }
        }
        hw = clipname(hb, sizeof(hb), disp, nc - CHIPW - 2);
        {
                int off = 0;

                if (filter[0])
                        off = appr(rt, sizeof(rt), off, "%d/%d items",
                                   nents, nents_total);
                else
                        off = appr(rt, sizeof(rt), off, "%d item%s",
                                   nents, nents == 1 ? "" : "s");
                if (showhidden)
                        off = appr(rt, sizeof(rt), off, "  hidden");
                off = appr(rt, sizeof(rt), off, "  sort:%s",
                           sortmode == 1 ? "size" : sortmode == 2 ? "date" : "name");
                if (filter[0]) {
                        char fbuf[48];
                        clipname(fbuf, sizeof(fbuf), filter, 24);
                        off = appr(rt, sizeof(rt), off, "  /%s", fbuf);
                }
        }
        fputs(C_INV " " APPNAME " " C_RST " ", stderr);
        fputs(hb, stderr);
        rw = 0;
        if (nc - CHIPW - 1 - hw >= 6) {
                fputs(" ", stderr);
                rw = clipname(rb, sizeof(rb), rt, nc - CHIPW - 1 - hw);
                fputs(C_DIM, stderr);
                fputs(rb, stderr);
                fputs(C_RST, stderr);
        }
        printsp(nc - CHIPW - 1 - hw - rw);
        fputs("\r\n", stderr);

        /* entries */
        shown = nents - top;
        if (shown > nr)
                shown = nr;
        if (shown < 0)
                shown = 0;
        for (i = 0; i < shown; i++) {
                Entry *e = &ents[top + i];
                char nb[NAMEMAX + 8], sb[16], dbuf[24];
                const char *clr, *suf;
                int sel = (top + i == cur);
                int w;

                if (S_ISDIR(e->mode)) {
                        clr = C_DIR;
                        suf = "/";
                } else if (S_ISLNK(e->mode)) {
                        clr = C_LINK;
                        suf = "@";
                } else if (e->mode & S_IXUSR) {
                        clr = C_EXEC;
                        suf = "*";
                } else {
                        clr = "";
                        suf = "";
                }
                w = clipname(nb, sizeof(nb), e->name, namew - 1);
                if (strlen(nb) + strlen(suf) < sizeof(nb))
                        strcat(nb, suf);
                w += (int)strlen(suf);
                if (S_ISDIR(e->mode))
                        strcpy(sb, "-");
                else
                        fmtsize(e->size, sb, sizeof(sb));
                fmtdate(e->mtime, dbuf, sizeof(dbuf));
                if (sel)
                        fputs(C_INV, stderr);
                fputs(sel ? "> " : "  ", stderr);
                if (*clr)
                        fputs(clr, stderr);
                fputs(nb, stderr);
                fputs(C_RST, stderr);
                if (sel)
                        fputs(C_INV, stderr);
                printsp(namew - w);
                fprintf(stderr, "%8s %12s", sb, dbuf);
                fputs(C_RST, stderr);
                fputs("\r\n", stderr);
        }
        if (nents == 0) {
                fputs(filter[0] ? C_DIM " (no matches)" C_RST "\r\n"
                                : C_DIM " (empty)" C_RST "\r\n", stderr);
        }
        y = nents ? shown : 1;
        for (; y < nr; y++)
                fputs("\r\n", stderr);

        /* status line */
        fputs("\033[2K", stderr);
        if (errmsg[0])
                fprintf(stderr, C_ERR " %s" C_RST, errmsg);
        else
                fprintf(stderr, " %s", hints());
}

/* --- one-line prompt with cursor editing ----------------------------- */

static int prevchar(const char *b, int ci)
{
        int p = ci - 1;

        while (p > 0 && ((unsigned char)b[p] & 0xC0) == 0x80)
                p--;
        return p;
}

static int nextchar(const char *b, int ci)
{
        int n = ci + 1;

        while (b[n] && ((unsigned char)b[n] & 0xC0) == 0x80)
                n++;
        return n;
}

static void promptdraw(const char *label, const char *b, int ci)
{
        int w, cw;

        fprintf(stderr, "\033[%d;1H\033[2K %s%s", termrows(), label, b);
        fputs("\033[K", stderr);
        w = dispwidth(b, (int)strlen(b));
        cw = dispwidth(b, ci);
        while (cw < w) {
                fputs("\b", stderr);
                w--;
        }
}

/* Read a line on the status row.  Returns 0 on cancel (ESC/Ctrl-C) or
 * empty input.  Supports arrows, Home/End, Backspace and Delete. */
static int prompt(const char *label, char *out, size_t outn, const char *init)
{
        char b[256];
        int len = 0, ci = 0, c;

        if (init && *init) {
                len = (int)strlen(init);
                if (len >= (int)sizeof(b))
                        len = (int)sizeof(b) - 1;
                memcpy(b, init, (size_t)len);
        }
        b[len] = '\0';
        ci = len;

        for (;;) {
                promptdraw(label, b, ci);
                fputs("\033[?25h", stderr);
                c = readkey();
                if (c == '\r' || c == '\n')
                        break;
                if (c == 0x1b || c == 0x03 || c == KEY_EOF) {
                        fputs("\033[?25l", stderr);
                        return 0;
                }
                if (c == KEY_RESIZE)
                        continue;
                if (c == KEY_LEFT) {
                        if (ci > 0)
                                ci = prevchar(b, ci);
                        continue;
                }
                if (c == KEY_RIGHT) {
                        if (ci < len)
                                ci = nextchar(b, ci);
                        continue;
                }
                if (c == KEY_HOME) {
                        ci = 0;
                        continue;
                }
                if (c == KEY_END) {
                        ci = len;
                        continue;
                }
                if (c == 127 || c == 8) {          /* Backspace */
                        if (ci > 0) {
                                int p = prevchar(b, ci);
                                memmove(b + p, b + ci, (size_t)(len - ci));
                                len -= ci - p;
                                ci = p;
                                b[len] = '\0';
                        }
                        continue;
                }
                if (c == KEY_DELETE) {
                        if (ci < len) {
                                int nx = nextchar(b, ci);
                                memmove(b + ci, b + nx, (size_t)(len - nx));
                                len -= nx - ci;
                                b[len] = '\0';
                        }
                        continue;
                }
                if (c >= 32 && c < 256 && c != 127 && len < (int)sizeof(b) - 8) {
                        memmove(b + ci + 1, b + ci, (size_t)(len - ci));
                        b[ci++] = (char)c;
                        len++;
                        b[len] = '\0';
                }
        }
        fputs("\033[?25l", stderr);
        if (len == 0)
                return 0;
        snprintf(out, outn, "%s", b);
        return 1;
}

static int confirm(const char *q)
{
        int c;

        fprintf(stderr, "\033[%d;1H\033[2K" C_ERR " %s [y/N]" C_RST,
                termrows(), q);
        c = readkey();
        return c == 'y' || c == 'Y';
}

/* --- actions ---------------------------------------------------------- */

static void parent(void)
{
        if (!strcmp(cwd, "/"))
                return;
        if (chdir("..") == 0) {
                cur = 0;
                top = 0;
                filter[0] = '\0';
                reload();
                if (nhist > 0 && !strcmp(hist[nhist - 1].path, cwd)) {
                        nhist--;
                        cur = hist[nhist].cur;
                } else {
                        nhist = 0;
                }
        } else {
                seterr("chdir ..: %s", strerror(errno));
        }
}

static void openentry(int i)
{
        char path[PBUFSZ];

        fullpath(path, sizeof(path), ents[i].name);
        if (S_ISDIR(ents[i].mode)) {
                if (chdir(path) == 0) {
                        if (nhist >= HISTMAX) {
                                memmove(hist, hist + 1,
                                        sizeof(hist[0]) * (HISTMAX - 1));
                                nhist = HISTMAX - 1;
                        }
                        snprintf(hist[nhist].path, sizeof(hist[nhist].path),
                                 "%s", cwd);
                        hist[nhist].cur = cur;
                        nhist++;
                        filter[0] = '\0';
                        cur = 0;
                        top = 0;
                        reload();
                } else {
                        seterr("%s: %s", ents[i].name, strerror(errno));
                }
        } else if (istext(path, ents[i].name)) {
                editfile(path);
                reload();
        } else {
                char *const av[] = { "xdg-open", path, NULL };
                runbg(av);
        }
}

/* --- terminal viewers ---------------------------------------------------
 *
 * Everything below reuses programs that already exist instead of
 * drawing previews itself.  Raster output (images, video, PDF pages)
 * is shown on the primary screen; dwmfm waits for a key and only then
 * switches back to its TUI, so the preview actually stays visible.
 */

/* Inside kitty we can show real pixels through its graphics protocol. */
static int inkitty(void)
{
        const char *t = getenv("TERM");

        return (t && !strcmp(t, "xterm-kitty")) ||
               getenv("KITTY_WINDOW_ID") != NULL;
}

/* Drop every image placed via the kitty graphics protocol. */
static void delgraphics(void)
{
        if (inkitty())
                fputs("\033_Ga=d\033\\", stderr);
}

/* Hand the terminal to an external viewer: cooked mode, primary
 * screen, visible cursor, stdout redirected onto stderr so the output
 * always reaches the terminal (dwmfm's stdout may be captured by the
 * cd wrapper).  Returns the child's exit status, or -1. */
static int runterm(const char *cmd)
{
        pid_t pid;
        int st = -1, ok = 0;

        fflush(NULL);
        setcooked();
        if (altscreen) {
                fputs("\033[?1049l\033[?25h", stderr);
                altscreen = 0;
        }
        pid = fork();
        if (pid < 0) {
                seterr("fork: %s", strerror(errno));
                return -1;
        }
        if (pid == 0) {
                dup2(STDERR_FILENO, STDOUT_FILENO);
                execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
                _exit(127);
        }
        while (!ok) {
                if (waitpid(pid, &st, 0) == pid)
                        ok = 1;
                else if (errno != EINTR)
                        break;
        }
        return ok && WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

/* Back to dwmfm's alternate-screen TUI after a viewer ran. */
static void screenback(void)
{
        setrawmode();
        if (!altscreen) {
                fputs("\033[?1049h\033[?25l\033[2J", stderr);
                altscreen = 1;
        }
        fflush(stderr);
}

/* Wait for one key after a viewer has drawn its output; without this
 * the TUI would immediately draw over the picture. */
static void pausehint(const char *what)
{
        int c;

        setrawmode();
        fprintf(stderr, "\r\n" C_DIM "[dwmfm] %s - press any key to return" C_RST,
                what);
        fflush(stderr);
        do {
                c = readkey();
        } while (c == KEY_RESIZE);
}

/* Best mpv video output for this terminal: kitty's graphics protocol
 * gives real pixels (needs mpv >= 0.38 for kitty-unicode, >= 0.35 for
 * kitty), anything else gets character blocks.  NULL if none. */
static const char *mpvvo(void)
{
        static char vo[20];
        static int checked;
        FILE *f;
        char line[256];
        int un = 0, kt = 0;

        if (!inkitty())
                return NULL;
        if (!checked) {
                checked = 1;
                f = popen("mpv --vo=help 2>/dev/null", "r");
                if (f) {
                        while (fgets(line, sizeof(line), f)) {
                                if (strstr(line, "kitty-unicode"))
                                        un = 1;
                                else if (strstr(line, "kitty"))
                                        kt = 1;
                        }
                        pclose(f);
                }
                snprintf(vo, sizeof(vo), "%s",
                         un ? "kitty-unicode" : kt ? "kitty" : "");
        }
        return vo[0] ? vo : NULL;
}

/* Run "cmd <quoted path>" if bin exists; 1 when it showed the image. */
static int tryimg(const char *cmd, const char *bin, const char *q)
{
        char full[PBUFSZ * 4 + 64];

        if (!hascmd(bin))
                return 0;
        snprintf(full, sizeof(full), "%s %s", cmd, q);
        return runterm(full) == 0;
}

/* Show path with the first image viewer that works: real pixels in
 * kitty, character art anywhere else. */
static int runimg(const char *path)
{
        char q[PBUFSZ * 4];

        sq(path, q, sizeof(q));
        if (inkitty())
                if (tryimg("kitten icat", "kitten", q) ||
                    tryimg("kitty +kitten icat", "kitty", q))
                        return 1;
        return tryimg("chafa", "chafa", q) || tryimg("viu", "viu", q) ||
               tryimg("timg", "timg", q) || tryimg("img2txt", "img2txt", q) ||
               tryimg("jp2a", "jp2a", q);
}

static void imgview(const char *path)
{
        if (!runimg(path)) {
                seterr("no image viewer (install chafa)");
                screenback();
                return;
        }
        pausehint("image");
        delgraphics();
        screenback();
}

/* Play media with mpv (or mplayer).  Video picks the best terminal
 * video output; audio plays in the console. */
static void mediaview(const char *path, int audio)
{
        char q[PBUFSZ * 4], cmd[PBUFSZ * 4 + 64];

        if (hascmd("mpv")) {
                sq(path, q, sizeof(q));
                if (audio) {
                        snprintf(cmd, sizeof(cmd), "mpv %s", q);
                } else {
                        const char *vo = mpvvo();

                        if (!vo)
                                vo = "tct";
                        snprintf(cmd, sizeof(cmd), "mpv --vo=%s %s", vo, q);
                }
                runterm(cmd);
                delgraphics();
        } else if (hascmd("mplayer")) {
                sq(path, q, sizeof(q));
                snprintf(cmd, sizeof(cmd), "mplayer %s%s",
                         audio ? "" : "-vo caca ", q);
                runterm(cmd);
        } else {
                seterr("no player (install mpv)");
        }
        screenback();
}

/* Number of pages in a PDF, 0 if unknown. */
static int pdfpages(const char *path)
{
        char q[PBUFSZ * 4], cmd[PBUFSZ * 4 + 32];
        FILE *f;
        char line[128];
        int n = 0;

        sq(path, q, sizeof(q));
        snprintf(cmd, sizeof(cmd), "pdfinfo %s 2>/dev/null", q);
        f = popen(cmd, "r");
        if (!f)
                return 0;
        while (fgets(line, sizeof(line), f))
                if (sscanf(line, "Pages: %d", &n) == 1)
                        break;
        pclose(f);
        return n > 0 ? n : 0;
}

/* PDF pager built on pdftoppm: render one page to PNG and show it
 * with the normal image chain.  j/k (or arrows) page, +/- zoom,
 * g/G first/last, q or ESC quits.  Without pdfinfo the page count is
 * discovered by walking off the end. */
static void pdfview(const char *path)
{
        char q[PBUFSZ * 4], pq[128], cmd[PBUFSZ * 4 + 256];
        char tmpdir[] = "/tmp/dwmfm-pdf-XXXXXX";
        char pref[PATHMAX], png[PATHMAX + 8], sb[64];
        int p = 1, pages = 0, dpi = 150, k, lastp = -1, lastdpi = -1;

        if (!hascmd("pdftoppm")) {
                char *const av[] = { "xdg-open", (char *)path, NULL };

                seterr("pdftoppm not found (install poppler-utils)");
                runbg(av);
                return;
        }
        if (hascmd("pdfinfo"))
                pages = pdfpages(path);
        if (!mkdtemp(tmpdir)) {
                seterr("mkdtemp: %s", strerror(errno));
                return;
        }
        snprintf(pref, sizeof(pref), "%s/p", tmpdir);
        snprintf(png, sizeof(png), "%s.png", pref);

        for (;;) {
                if (p != lastp || dpi != lastdpi) {
                        sq(path, q, sizeof(q));
                        sq(pref, pq, sizeof(pq));
                        snprintf(cmd, sizeof(cmd),
                                 "pdftoppm -singlefile -f %d -l %d -r %d "
                                 "-png %s %s >/dev/null 2>&1",
                                 p, p, dpi, q, pq);
                        if (runwait(cmd) == 0) {
                                lastp = p;
                                lastdpi = dpi;
                                if (!runimg(png)) {   /* nothing to show with */
                                        char *const av[] = {
                                                "xdg-open", (char *)path,
                                                NULL };

                                        runbg(av);
                                        break;
                                }
                        } else if (p > 1) {
                                if (!pages)
                                        pages = p - 1;  /* off the end */
                                p = pages;
                        } else {
                                seterr("pdftoppm failed (is it a PDF?)");
                                break;
                        }
                }
                setrawmode();
                if (pages)
                        snprintf(sb, sizeof(sb), "page %d/%d", p, pages);
                else
                        snprintf(sb, sizeof(sb), "page %d", p);
                fprintf(stderr, "\r\n" C_DIM
                        "[dwmfm] pdf %s  j/k page  +/- zoom  q quit" C_RST, sb);
                fflush(stderr);
                k = readkey();
                if (k == 'q' || k == 0x1b || k == 0x03 || k == KEY_EOF)
                        break;
                if (k == 'j' || k == ' ' || k == 'l' || k == KEY_DOWN ||
                    k == KEY_RIGHT || k == KEY_PGDN)
                        p++;
                else if (k == 'k' || k == 'h' || k == KEY_UP ||
                         k == KEY_LEFT || k == KEY_PGUP)
                        p--;
                else if (k == 'g' || k == KEY_HOME)
                        p = 1;
                else if (k == 'G' || k == KEY_END)
                        p = pages ? pages : p + 100;
                else if (k == '+' || k == '=')
                        dpi = dpi < 375 ? dpi + 25 : 400;
                else if (k == '-' || k == '_')
                        dpi = dpi > 75 ? dpi - 25 : 50;
                if (p < 1)
                        p = 1;
                if (pages && p > pages)
                        p = pages;
        }
        unlink(png);
        rmdir(tmpdir);
        delgraphics();
        screenback();
}

/* View a file full-screen with whatever is installed: text in less,
 * images through the kitty graphics protocol or chafa, video/audio
 * with mpv, PDFs in the pdftoppm pager.  Unknown types: pager. */
static void viewpath(const char *path, const char *name)
{
        char q[PBUFSZ * 4], cmd[PBUFSZ * 4 + 64];

        if (ispdf(name)) {
                pdfview(path);
                return;
        }
        if (isimage(name)) {
                imgview(path);
                return;
        }
        /* text is checked before media: .ts is TypeScript here */
        if (!istext(path, name) && (isvideo(name) || isaudio(name))) {
                mediaview(path, isaudio(name));
                return;
        }
        if (hascmd("less")) {
                sq(path, q, sizeof(q));
                snprintf(cmd, sizeof(cmd), "less -R %s", q);
                runterm(cmd);
        } else if (hascmd("more")) {
                sq(path, q, sizeof(q));
                snprintf(cmd, sizeof(cmd), "more %s", q);
                runterm(cmd);
        } else {
                seterr("no pager (install less)");
        }
        screenback();
}

static void viewfile(int i)
{
        char path[PBUFSZ];

        if (S_ISDIR(ents[i].mode)) {
                openentry(i);          /* v on a directory: same as enter */
                return;
        }
        fullpath(path, sizeof(path), ents[i].name);
        viewpath(path, ents[i].name);
}

static void delfile(int i)
{
        char path[PBUFSZ], msg[NAMEMAX + 32];
        char q[PATHMAX * 4], cmd[PATHMAX * 4 + 64];

        fullpath(path, sizeof(path), ents[i].name);
        snprintf(msg, sizeof(msg), "delete %s?", ents[i].name);
        if (!confirm(msg))
                return;
        if (S_ISDIR(ents[i].mode)) {
                if (rmdir(path) == 0) {
                        reload();
                        return;
                }
                if (errno == ENOTEMPTY || errno == EEXIST) {
                        if (!confirm("directory not empty - delete recursively?"))
                                return;
                        sq(path, q, sizeof(q));
                        snprintf(cmd, sizeof(cmd), "rm -rf -- %s", q);
                        runwait(cmd);
                } else {
                        seterr("rmdir: %s", strerror(errno));
                        return;
                }
        } else if (unlink(path) != 0) {
                seterr("unlink: %s", strerror(errno));
                return;
        }
        reload();
}

static void renentry(int i)
{
        char nb[NAMEMAX], op[PBUFSZ], np[PBUFSZ];
        char lab[NAMEMAX + 32], nm[NAMEMAX + 8];

        clipname(nm, sizeof(nm), ents[i].name, 60);
        snprintf(lab, sizeof(lab), "rename %s to: ", nm);
        if (!prompt(lab, nb, sizeof(nb), ""))
                return;
        fullpath(op, sizeof(op), ents[i].name);
        snprintf(np, sizeof(np), "%s/%s", cwd, nb);
        if (rename(op, np) != 0)
                seterr("rename: %s", strerror(errno));
        reload();
}

static void mkdirent(void)
{
        char nb[NAMEMAX], path[PBUFSZ];

        if (!prompt("mkdir: ", nb, sizeof(nb), ""))
                return;
        fullpath(path, sizeof(path), nb);
        if (mkdir(path, 0777) != 0)
                seterr("mkdir: %s", strerror(errno));
        reload();
}

static void newfile(void)
{
        char nb[NAMEMAX], path[PBUFSZ];
        int fd;

        if (!prompt("new file: ", nb, sizeof(nb), ""))
                return;
        fullpath(path, sizeof(path), nb);
        fd = open(path, O_CREAT | O_WRONLY, 0666);
        if (fd >= 0)
                close(fd);
        editfile(path);
        reload();
}

static void shellout(void)
{
        char b[512];

        if (!prompt("sh: ", b, sizeof(b), ""))
                return;
        runwait(b);
        reload();
}

int main(int argc, char *argv[])
{
        if (argc > 2) {
                fputs("usage: dwmfm [path]\n", stderr);
                return 1;
        }
        setlocale(LC_ALL, "");

        if (argc == 2) {
                struct stat st;

                if (stat(argv[1], &st) != 0) {
                        fprintf(stderr, "dwmfm: %s: %s\n", argv[1], strerror(errno));
                        return 1;
                }
                if (!S_ISDIR(st.st_mode)) {
                        const char *nm = strrchr(argv[1], '/');
                        nm = nm ? nm + 1 : argv[1];
                        if (istext(argv[1], nm))
                                editfile(argv[1]);
                        else {
                                char *const av[] = { "xdg-open", argv[1], NULL };
                                runbg(av);
                        }
                        return 0;
                }
                if (chdir(argv[1]) != 0) {
                        fprintf(stderr, "dwmfm: %s: %s\n", argv[1], strerror(errno));
                        return 1;
                }
        }

        termsetup();
        reload();
        draw();

        for (;;) {
                int k = readkey();

                errmsg[0] = '\0';
                switch (k) {
                case 'q':
                case 0x03:                    /* Ctrl-C */
                case KEY_EOF:
                        puts(cwd);
                        return 0;
                case 'j':
                case KEY_DOWN:
                        if (cur < nents - 1)
                                cur++;
                        break;
                case 'k':
                case KEY_UP:
                        if (cur > 0)
                                cur--;
                        break;
                case 'g':
                case KEY_HOME:
                        cur = 0;
                        break;
                case 'G':
                case KEY_END:
                        cur = nents ? nents - 1 : 0;
                        break;
                case KEY_PGUP:
                case 0x15:                    /* ^U */
                        cur -= termrows() - 2;
                        break;
                case KEY_PGDN:
                case 0x04:                    /* ^D */
                        cur += termrows() - 2;
                        break;
                case 'h':
                case KEY_LEFT:
                case 127:
                case 8:
                        parent();
                        break;
                case 'l':
                case KEY_RIGHT:
                case '\n':
                case '\r':
                        if (nents)
                                openentry(cur);
                        break;
                case 'v':
                        if (nents)
                                viewfile(cur);
                        break;
                case '.':
                        showhidden = !showhidden;
                        reload();
                        break;
                case '/': {
                        char f[128];
                        if (prompt("filter: ", f, sizeof(f), filter))
                                snprintf(filter, sizeof(filter), "%s", f);
                        else
                                filter[0] = '\0';
                        cur = 0;
                        top = 0;
                        reload();
                        break;
                }
                case 's':
                        sortmode = (sortmode + 1) % 3;
                        reload();
                        break;
                case 'D':
                        if (nents)
                                delfile(cur);
                        break;
                case 'r':
                        if (nents)
                                renentry(cur);
                        break;
                case 'm':
                        mkdirent();
                        break;
                case 'n':
                        newfile();
                        break;
                case '!':
                        shellout();
                        break;
                case 12:                       /* ^L */
                case KEY_RESIZE:
                        break;
                default:
                        break;
                }
                draw();
        }
}
