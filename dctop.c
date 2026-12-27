/*
 * dctop - a colorful process viewer that remembers
 * SPDX-License-Identifier: MIT
 *
 * Every program has a color of its own. The river on top shows which programs
 * used the machine over time, the map shows how they share it, and the whole
 * process table can be rewound to any sample of the last minutes.
 *
 * Only libc and /proc are used. Single thread; the process sleeps in ppoll()
 * until a key is pressed or the next sample is due, and only the cells that
 * changed are sent to the terminal.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <langinfo.h>
#include <limits.h>
#include <locale.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <wchar.h>

#define DCKIT_IMPLEMENTATION
#include "dckit.h"

#define VERSION      "1.2.0"
#define MAX_SNAPS    900           /* samples that are remembered at most */
#define MAX_HISTORY  (24u << 20)   /* bytes of samples kept at most */
#define MIN_SNAPS    30            /* kept even when they need more */
#define MAX_ROWS     300
#define MAX_COLS     600
#define MAX_CMD      512           /* bytes of a command line that are kept */
#define MAX_BANDS    15            /* programs with a band of their own */
#define MAX_TILES    8             /* on the map, "others" included */
#define MAX_SPARK    30
#define GHOSTS       4             /* samples an exited process stays listed */
#define SMOOTH       10            /* samples averaged for the map */
#define MAP_HOLD     5000          /* ms the tiles stay put at least */
#define MAP_HURRY    1500          /* the same when the map is badly wrong */
#define MAP_DRIFT    .15           /* share that must move before they do */
#define MAP_NEW      .10           /* share that earns a new program a tile */
#define SLOTS        20            /* colors in a palette */
#define NOTICE_TIME  4000
#define KTHREAD      0x00200000u   /* PF_KTHREAD */

/* ------------------------------------------------------------------ types */

struct app { /* all processes of one program */
	char name[40];
	int refs, slot;    /* slot: index in the palette, -1 = none yet */
	int kernel;
	/* scratch space of the function that is running */
	double w;
	int count, band, mark;
	int order;         /* place on the map, kept so that tiles stay put */
};

struct proc { /* what does not change from sample to sample */
	int pid;
	uid_t uid;
	unsigned long long start; /* clock ticks since boot */
	long first, last;  /* samples it was seen in */
	struct app *app;
	char comm[64];
	char *cmd;         /* cleaned command line, may be empty */
	int args;          /* where the arguments begin in it */
	int kernel;
};

struct ent { /* one process in one sample */
	struct proc *p;
	int ppid;
	float cpu;         /* percent of one core */
	unsigned rss;      /* KiB */
	unsigned ticks;    /* processor time used */
	unsigned short threads;
	signed char nice;
	char state;
};

struct snap {
	long seq;
	int64_t mono, wall; /* ms */
	struct ent *e;     /* sorted by pid */
	int n, ncore, running, threads;
	unsigned char *core; /* busy, 0-255 */
	double cpu;        /* all cores, percent of one core */
	unsigned long long mem, used, cache, swap, swapped; /* KiB */
	double load[3];
};

struct row { /* one line of the list */
	const struct ent *e; /* of a program: its busiest process */
	struct app *app;
	double cpu, rss;
	unsigned long long ticks;
	int count, ghost, depth;
	unsigned long long bars; /* tree: levels that continue below */
	int last;
};

struct tile { int x, y, w, h; struct app *app; double share; };
struct rect { int x, y, w, h; };
struct target { int pid; unsigned long long start; };

/* --------------------------------------------------------------- settings */

enum { S_CPU, S_MEM, S_PID, S_TIME, S_USER, S_NAME, NSORTS };
static const char *const sort_names[NSORTS] = {
	"cpu", "mem", "pid", "time", "user", "name"
};
enum { L_BOTH, L_LIST, L_MAP, NLAYOUTS };
enum { M_NONE, M_FILTER, M_SIGNAL, M_NICE, M_THEME, M_HELP };

static int interval = 1000;
static int lens_mem;       /* river, map and strips show memory */
static int sort_by = S_CPU, reverse;
static int grouped, tree, layout, details, whole; /* whole: % of machine */
static int show_kernel = 1;
/* With 16 colors, some terminals can show only eight of them. */
static int backgrounds = 16, foregrounds = 16;
static int theme_pick = DK_NO_THEME, depth = -1, unicode = -1, mouse = -1;
static int full_depth;     /* what the terminal can show */
static int paint = 1;      /* 0 = keep the background of the terminal */
static int pick_was;       /* the theme before one is being chosen */
static char own_config[PATH_MAX];
static char filter[64];
static const char *only_user;

/* ------------------------------------------------------------------ state */

static struct snap ring[MAX_SNAPS];
static int ring_head, ring_n;
static size_t ring_bytes;
static long next_seq;
static struct app **apps;
static int napps, apps_cap;
static int ncpu = 1;
static long hz, page_kb;
static long pin = -1;      /* the sample shown, -1 = the newest */
static int sel_pid;        /* selected process, 0 = none */
static unsigned long long sel_start;
static struct app *sel_app;
static struct tile tiles[MAX_TILES]; /* the map, kept between samples */
static int ntiles;
static int sel_row, scroll_row;
static struct row *rows;
static int nrows, rows_cap;
static int mode;
static char input[64];
static struct target *targets;
static int ntargets, signal_no;
static char target_name[96];
static char notice[160];
static int64_t notice_until;
static char hostname[65];
static volatile sig_atomic_t quit, resized = 1, suspend;
static sigset_t wait_mask;

static const struct { int no; const char *name, *what; } sigs[] = {
	{ SIGTERM, "TERM", "ask it to exit" },
	{ SIGKILL, "KILL", "end it at once, nothing is saved" },
	{ SIGINT,  "INT",  "like Ctrl-C" },
	{ SIGHUP,  "HUP",  "hang up, many daemons reload" },
	{ SIGSTOP, "STOP", "pause it" },
	{ SIGCONT, "CONT", "let it continue" },
	{ SIGUSR1, "USR1", "meaning depends on the program" },
	{ SIGUSR2, "USR2", "meaning depends on the program" },
};
#define NSIGS ((int)(sizeof sigs / sizeof *sigs))

/* The colors come from dckit.h and are the same in all dc programs. */
static struct theme {
	const char *name;
	int kind;                       /* DK_* */
	uint32_t bg, panel, line, faint, dim, text, bright;
	uint32_t accent, accent2;
	uint32_t cool, good, warn, hot; /* load, from idle to full */
	uint32_t ink;                   /* text on a colored tile */
	uint32_t pal[SLOTS];
} look;
#define T (&look)

/* dctop needs more colors for programs than the eight of a common theme, and
 * these themes have a palette made for it. */
static const struct palette {
	const char *name;
	uint32_t pal[SLOTS];
} palettes[] = {
	{ "aurora",
	  { 0xe3677c, 0xff8b7a, 0xdf7333, 0xf29a2d, 0xbd8c03,
	    0xc5b316, 0x8aa211, 0x7dc862, 0x1eb06b, 0x0eceaa,
	    0x00aba7, 0x04c7df, 0x0ba3d3, 0x64b8ff, 0x6391f4,
	    0xa5a7fe, 0xa57ce5, 0xda8ff0, 0xcf6cb9, 0xfb84b8 } },
	{ "ember",
	  { 0xfd95dc, 0xc55c97, 0xe876a7, 0xb14168, 0xff9dae,
	    0xd05a67, 0xf17774, 0xb54435, 0xfea387, 0xcd632e,
	    0xe9833d, 0xa35905, 0xfea844, 0xb47807, 0xd09604,
	    0x896a01, 0xdcbc33, 0x968800, 0xa9a815, 0x6b7701 } },
	{ "lagoon",
	  { 0x86db99, 0x33a06d, 0x40bd96, 0x058470, 0x4aded0,
	    0x049d9d, 0x0fbac7, 0x068092, 0x54d6fe, 0x0b95c6,
	    0x50aeeb, 0x2b75b7, 0xa0c6fe, 0x6785d5, 0x909df2,
	    0x6b65b7, 0xc7b8fe, 0x9975c7, 0xbf8ddd, 0x92579d } },
	{ "paper",
	  { 0xe77687, 0xc65b4c, 0xe3814a, 0xb46d06, 0xc79512,
	    0x8f8207, 0x94ab39, 0x53933a, 0x44b879, 0x01967b,
	    0x02b5b2, 0x0b90a2, 0x04aee0, 0x2386ce, 0x719cf5,
	    0x7473d1, 0xac89e8, 0xa262b6, 0xd47abf, 0xbe5886 } },
	{ "neon",
	  { 0x04deae, 0x01b09d, 0x0cd9d6, 0x00acba, 0x01d3f8,
	    0x0da7d6, 0x75c8fe, 0x2e9cfe, 0x9bbeff, 0x798dfe,
	    0xb6b4fe, 0xa679ff, 0xd5a6fe, 0xce64e8, 0xff8ef3,
	    0xea56bb, 0xff99c3, 0xfb4f86, 0xfe9fa3, 0xff5547 } },
	{ "forest",
	  { 0xffa383, 0xbf6e40, 0xda8d52, 0xf3ad66, 0xb17a21,
	    0xc69a3e, 0xdbbb5c, 0x98871c, 0xa9a745, 0xb9c86a,
	    0x76923b, 0x83b262, 0x90d189, 0x499a5f, 0x55b886,
	    0x65d6ae, 0x0c9c83, 0x20b9ab, 0x45d6d3, 0x0a98a0 } },
	{ "fjord",
	  { 0xe19ba3, 0xfab3a7, 0xdea182, 0xeebd8c, 0xcbad71,
	    0xd2ca89, 0xaab97c, 0xadd59f, 0x84c29b, 0x8adac3,
	    0x6bc3bf, 0x82d7e6, 0x74bcdc, 0x99cdfc, 0x96b1e8,
	    0xbec1fe, 0xb9a5e0, 0xdfb6ec, 0xd49dc6, 0xf4b1cb } },
	{ "harvest",
	  { 0xdb7771, 0xf79873, 0xd08441, 0xe2a84f, 0xb3962a,
	    0xb9bb55, 0x83a64c, 0x81c980, 0x41b07f, 0x40ceb4,
	    0x09aeae, 0x2fc9e2, 0x26a6d5, 0x6cbbff, 0x6f97e5,
	    0xa5abff, 0xa187dc, 0xd19cec, 0xc47abc, 0xef92c2 } },
	{ "candy",
	  { 0xfec2c8, 0xfea292, 0xfec6aa, 0xf0ae6a, 0xf8ce78,
	    0xccc064, 0xcae088, 0x99cf86, 0x93ebb5, 0x61d6b8,
	    0x6aece8, 0x50d2e6, 0x9bdffe, 0x82c5ff, 0xbfd5ff,
	    0xb3b6ff, 0xdbcafe, 0xdda6ee, 0xfebced, 0xf89ec3 } },
	{ "green",
	  { 0xfbdf0a, 0x8d8303, 0xb8b40b, 0x989d01, 0xbfd10a,
	    0xcfef46, 0x6e8e03, 0x8ac319, 0x68ab00, 0x88df57,
	    0x95fc7e, 0x0f9b23, 0x3fcd63, 0x01b25b, 0x2ae78e,
	    0x67ffb8, 0x0a976c, 0x0fcb9c, 0x0dae8c, 0x0ee3c0 } },
	{ "contrast",
	  { 0xfeb3bb, 0xfe6652, 0xffb894, 0xdd8809, 0xffbf03,
	    0xb1a103, 0xbbdc0a, 0x4dbb01, 0x0ff091, 0x09b898,
	    0x03e8e3, 0x09b2c7, 0x7ed8ff, 0x29a5fe, 0xb1cbfe,
	    0x908ffe, 0xd3bdfe, 0xd567f5, 0xfeaaea, 0xff53a8 } },
	{ "snow",
	  { 0xd26d8a, 0xf28787, 0xd47453, 0xe89452, 0xc0851f,
	    0xc7a83a, 0x969929, 0x91bb5e, 0x56a761, 0x47c496,
	    0x0ca999, 0x11c2cb, 0x0aa2c3, 0x4bb6f2, 0x5894e0,
	    0x90a4fd, 0x9382db, 0xc393e9, 0xbc74bb, 0xe488be } },
};

/* ---------------------------------------------------------------- helpers */

static void tui_leave(void);

static void die(const char *what)
{
	tui_leave();
	fprintf(stderr, "dctop: %s\n", what);
	exit(1);
}

static void *grow(void *p, size_t n, size_t size)
{
	p = reallocarray(p, n ? n : 1, size);
	if (!p)
		die("out of memory");
	return p;
}

static int64_t clock_ms(clockid_t id)
{
	struct timespec ts;
	clock_gettime(id, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int imin(int a, int b) { return a < b ? a : b; }
static int imax(int a, int b) { return a > b ? a : b; }
static double dmin(double a, double b) { return a < b ? a : b; }
static double dmax(double a, double b) { return a > b ? a : b; }

__attribute__((format(printf, 1, 2)))
static void say(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(notice, sizeof notice, fmt, ap);
	va_end(ap);
	notice_until = clock_ms(CLOCK_MONOTONIC) + NOTICE_TIME;
}

static void copy(char *dst, size_t size, const char *src)
{
	size_t n = strnlen(src, size - 1);
	memcpy(dst, src, n);
	dst[n] = 0;
}

/* Decode one character; bytes that are not valid UTF-8 become '?'. */
static uint32_t decode(const char **s)
{
	const unsigned char *p = (const unsigned char *)*s;
	uint32_t c = *p;
	int more = c >= 0xf0 && c < 0xf5 ? 3 : c >= 0xe0 && c < 0xf0 ? 2 :
	           c >= 0xc2 && c < 0xe0 ? 1 : 0;

	*s += 1;
	if (c < 0x80)
		return c;
	if (!more)
		return '?';
	c &= 0x3f >> more;
	for (int i = 1; i <= more; i++) {
		if ((p[i] & 0xc0) != 0x80)
			return '?';
		c = c << 6 | (p[i] & 0x3f);
	}
	if ((more == 2 && c < 0x800) || (more == 3 && c < 0x10000) ||
	    c > 0x10ffff || (c >= 0xd800 && c < 0xe000))
		return '?';
	*s += more;
	return c;
}

static int encode(char *o, uint32_t c)
{
	if (c < 0x80) {
		o[0] = (char)c;
		return 1;
	}
	if (c < 0x800) {
		o[0] = (char)(0xc0 | c >> 6);
		o[1] = (char)(0x80 | (c & 0x3f));
		return 2;
	}
	if (c < 0x10000) {
		o[0] = (char)(0xe0 | c >> 12);
		o[1] = (char)(0x80 | (c >> 6 & 0x3f));
		o[2] = (char)(0x80 | (c & 0x3f));
		return 3;
	}
	o[0] = (char)(0xf0 | c >> 18);
	o[1] = (char)(0x80 | (c >> 12 & 0x3f));
	o[2] = (char)(0x80 | (c >> 6 & 0x3f));
	o[3] = (char)(0x80 | (c & 0x3f));
	return 4;
}

/*
 * Processes choose their own names, so nothing of them may reach the terminal
 * as a control sequence.
 */
static void clean(char *dst, size_t size, const char *src)
{
	size_t n = 0;

	while (*src && n + 5 < size) {
		uint32_t c = decode(&src);
		if (c < 32 || (c >= 127 && c < 160))
			c = ' ';
		else if (c >= 0x200b && (c <= 0x200f || (c >= 0x2028 && c <= 0x202e) ||
		         (c >= 0x2060 && c <= 0x206f) || c == 0xfeff))
			continue; /* invisible, or changes the text direction */
		n += (size_t)encode(dst + n, c);
	}
	dst[n] = 0;
}

static const char *fmt_kb(char *b, size_t size, double kb)
{
	if (kb < 1000)
		snprintf(b, size, "%.0fK", kb);
	else if (kb < 1000 * 1024.0)
		snprintf(b, size, kb < 99.95 * 1024 ? "%.1fM" : "%.0fM", kb / 1024);
	else if (kb < 1000 * 1048576.0)
		snprintf(b, size, kb < 99.95 * 1048576 ? "%.1fG" : "%.0fG",
		         kb / 1048576);
	else
		snprintf(b, size, "%.1fT", kb / 1073741824);
	return b;
}

static const char *fmt_span(char *b, size_t size, long long s)
{
	if (s < 3600)
		snprintf(b, size, "%lld:%02lld", s / 60, s % 60);
	else if (s < 86400)
		snprintf(b, size, "%lldh%02lldm", s / 3600, s / 60 % 60);
	else
		snprintf(b, size, "%lldd%02lldh", s / 86400, s / 3600 % 24);
	return b;
}

static const char *fmt_cpu(char *b, size_t size, double v)
{
	if (whole)
		v /= ncpu;
	snprintf(b, size, v < 99.95 ? "%.1f" : "%.0f", v);
	return b;
}

static const char *user_name(uid_t uid)
{
	static struct { uid_t uid; char name[24]; } *known;
	static int n;
	struct passwd *pw;

	for (int i = 0; i < n; i++)
		if (known[i].uid == uid)
			return known[i].name;
	known = grow(known, (size_t)n + 1, sizeof *known);
	known[n].uid = uid;
	pw = getpwuid(uid);
	if (pw)
		clean(known[n].name, sizeof known[n].name, pw->pw_name);
	else
		snprintf(known[n].name, sizeof known[n].name, "%u", (unsigned)uid);
	return known[n++].name;
}

/* --------------------------------------------------------------- sampling */

static struct snap *snap_at(long seq)
{
	long back = next_seq - 1 - seq;
	if (back < 0 || back >= ring_n)
		return NULL;
	return &ring[(ring_head - 1 - back + 2 * MAX_SNAPS) % MAX_SNAPS];
}

static long oldest(void) { return next_seq - ring_n; }

static struct snap *shown(void)
{
	return snap_at(pin >= 0 ? pin : next_seq - 1);
}

static const struct ent *find_ent(const struct snap *s, int pid)
{
	int lo = 0, hi = s->n - 1;
	while (lo <= hi) {
		int mid = (lo + hi) / 2, v = s->e[mid].p->pid;
		if (v == pid)
			return &s->e[mid];
		if (v < pid)
			lo = mid + 1;
		else
			hi = mid - 1;
	}
	return NULL;
}

static ssize_t read_at(int dir, const char *path, char *buf, size_t size)
{
	int fd = openat(dir, path, O_RDONLY | O_CLOEXEC);
	size_t n = 0;

	buf[0] = 0;
	if (fd < 0)
		return -1;
	while (n + 1 < size) {
		ssize_t r = read(fd, buf + n, size - 1 - n);
		if (r < 0 && errno == EINTR)
			continue;
		if (r < 0) {
			close(fd);
			return -1;
		}
		if (!r)
			break;
		n += (size_t)r;
	}
	close(fd);
	buf[n] = 0;
	return (ssize_t)n;
}

static struct app *get_app(const char *name, int kernel)
{
	struct app *a;

	for (int i = 0; i < napps; i++)
		if (apps[i]->kernel == kernel && !strcmp(apps[i]->name, name)) {
			apps[i]->refs++;
			return apps[i];
		}
	if (napps == apps_cap) {
		apps_cap = apps_cap ? 2 * apps_cap : 128;
		apps = grow(apps, (size_t)apps_cap, sizeof *apps);
	}
	a = grow(NULL, 1, sizeof *a);
	memset(a, 0, sizeof *a);
	copy(a->name, sizeof a->name, name);
	a->kernel = kernel;
	a->refs = 1;
	a->slot = -1;
	a->order = INT_MAX;
	apps[napps++] = a;
	return a;
}

static void drop_app(struct app *a)
{
	if (--a->refs)
		return;
	for (int i = 0; i < napps; i++)
		if (apps[i] == a) {
			apps[i] = apps[--napps];
			break;
		}
	if (sel_app == a)
		sel_app = NULL;
	for (int i = 0; i < ntiles; i++)
		if (tiles[i].app == a)
			ntiles = 0; /* makes a new map */
	free(a);
}

static const char *base_name(const char *s)
{
	const char *slash = strrchr(s, '/');
	return slash && slash[1] ? slash + 1 : s;
}

/*
 * The name that people know the program by. The kernel's name is cut at 15
 * characters and programs change it (Firefox has "Isolated Web Co"), while
 * the command line of a script begins with its interpreter. Returns 1 when
 * the name is that of a script.
 */
static int app_name(char *out, size_t size, const char *comm, char *argv0,
                    const char *argv1)
{
	int script = 0;
	size_t n = strlen(comm);
	const char *base;
	char *cut;

	if (*argv0 == '-') /* login shell */
		argv0++;
	if ((cut = strchr(argv0, ':')) && (!cut[1] || cut[1] == ' '))
		*cut = 0; /* "nginx: worker process" */
	if ((cut = strstr(argv0, " -")))
		*cut = 0; /* Chromium keeps its arguments in the first one */
	base = base_name(argv0);
	if (n && strncmp(base, comm, n) && argv1 &&
	    !strncmp(base_name(argv1), comm, n)) {
		base = base_name(argv1); /* "/bin/sh /usr/bin/script" */
		script = 1;
	}
	clean(out, size, *base ? base : comm);
	if (!*out)
		copy(out, size, "?");
	return script;
}

static void identify(struct proc *p, int procfd, const char *comm)
{
	char path[32], raw[MAX_CMD], out[2 * MAX_CMD], name[40];
	ssize_t n;
	struct app *app;

	clean(p->comm, sizeof p->comm, comm);
	snprintf(path, sizeof path, "%d/cmdline", p->pid);
	n = p->kernel ? 0 : read_at(procfd, path, raw, sizeof raw);
	free(p->cmd);
	p->cmd = NULL;
	p->args = 0;
	if (n > 0) {
		size_t first = strlen(raw);
		const char *argv1 = (ssize_t)first + 1 < n ? raw + first + 1 : NULL;
		char argv0[MAX_CMD];
		const char *space;

		copy(argv0, sizeof argv0, raw);
		if (app_name(name, sizeof name, p->comm, argv0, argv1))
			first += 1 + strlen(argv1);
		while (n > 0 && !raw[n - 1])
			n--;
		for (ssize_t i = 0; i < n; i++)
			if (!raw[i])
				raw[i] = ' ';
		clean(out, sizeof out, raw);
		p->cmd = strdup(out);
		if (!p->cmd)
			die("out of memory");
		if (argv1)
			p->args = (int)strnlen(out, first);
		else if ((space = strstr(out, " -")) || (space = strstr(out, ": ")))
			p->args = (int)(space - out);
		else
			p->args = (int)strlen(out);
	} else {
		char *slash;
		copy(name, sizeof name, p->comm);
		if (p->kernel && (slash = strchr(name, '/')) && slash != name)
			*slash = 0; /* kworker/3:1 and so on belong together */
		if (!*name)
			copy(name, sizeof name, "?");
	}
	app = get_app(name, p->kernel);
	if (p->app)
		drop_app(p->app);
	p->app = app;
}

static void free_proc(struct proc *p)
{
	drop_app(p->app);
	free(p->cmd);
	free(p);
}

static size_t snap_size(const struct snap *s)
{
	return (size_t)s->n * sizeof *s->e + (size_t)s->ncore;
}

static void forget_oldest(void)
{
	struct snap *s = snap_at(oldest());

	for (int i = 0; i < s->n; i++)
		if (s->e[i].p->last == s->seq)
			free_proc(s->e[i].p);
	ring_bytes -= snap_size(s);
	free(s->e);
	free(s->core);
	s->e = NULL;
	s->core = NULL;
	ring_n--;
}

static void sample_system(struct snap *s)
{
	static char *buf;
	static size_t size = 65536;
	static unsigned long long *old; /* busy and total of each core */
	static int old_n;
	static unsigned long long total0, busy0;
	unsigned long long avail = 0, freemem = 0, buffers = 0, cached = 0;
	unsigned long long swapfree = 0, reclaim = 0, shmem = 0;
	int have_avail = 0;
	ssize_t n;

	if (!buf)
		buf = grow(NULL, size, 1);
	/* The interrupt counters can make this file very long. */
	while ((n = read_at(AT_FDCWD, "/proc/stat", buf, size)) ==
	       (ssize_t)size - 1 && size < (4u << 20)) {
		size *= 2;
		buf = grow(buf, size, 1);
	}
	if (n <= 0)
		die("cannot read /proc/stat, is /proc mounted?");
	for (char *p = buf; p && *p; p = strchr(p, '\n'), p = p ? p + 1 : p) {
		unsigned long long v[8] = { 0 }, busy, total = 0;
		int off = 0;
		if (!strncmp(p, "procs_running ", 14))
			s->running = atoi(p + 14);
		if (strncmp(p, "cpu", 3))
			continue;
		sscanf(p, "%*s%n", &off);
		sscanf(p + off, "%llu %llu %llu %llu %llu %llu %llu %llu",
		       v, v + 1, v + 2, v + 3, v + 4, v + 5, v + 6, v + 7);
		for (int i = 0; i < 8; i++)
			total += v[i];
		busy = v[0] + v[1] + v[2] + v[5] + v[6]; /* no idle, iowait, steal */
		if (p[3] == ' ') {
			if (total0 && total > total0 && busy >= busy0)
				s->cpu = (double)(busy - busy0) / (double)(total - total0);
			total0 = total;
			busy0 = busy;
			continue;
		}
		if (s->ncore == old_n) {
			old = grow(old, 2 * (size_t)++old_n, sizeof *old);
			old[2 * s->ncore] = old[2 * s->ncore + 1] = 0;
		}
		s->core = grow(s->core, (size_t)s->ncore + 1, 1);
		{
			unsigned long long *o = old + 2 * s->ncore;
			double f = 0;
			if (o[1] && total > o[1] && busy >= o[0])
				f = (double)(busy - o[0]) / (double)(total - o[1]);
			s->core[s->ncore++] = (unsigned char)(dmin(f, 1) * 255 + .5);
			o[0] = busy;
			o[1] = total;
		}
	}
	ncpu = imax(s->ncore, 1);
	s->cpu = dmin(s->cpu, 1) * ncpu * 100;

	read_at(AT_FDCWD, "/proc/meminfo", buf, size);
	for (char *p = buf; p && *p; p = strchr(p, '\n'), p = p ? p + 1 : p) {
		char key[32];
		unsigned long long v;
		if (sscanf(p, "%31[^:]: %llu", key, &v) != 2)
			continue;
		if (!strcmp(key, "MemTotal"))          s->mem = v;
		else if (!strcmp(key, "MemFree"))      freemem = v;
		else if (!strcmp(key, "MemAvailable")) { avail = v; have_avail = 1; }
		else if (!strcmp(key, "Buffers"))      buffers = v;
		else if (!strcmp(key, "Cached"))       cached = v;
		else if (!strcmp(key, "SReclaimable")) reclaim = v;
		else if (!strcmp(key, "Shmem"))        shmem = v;
		else if (!strcmp(key, "SwapTotal"))    s->swap = v;
		else if (!strcmp(key, "SwapFree"))     swapfree = v;
	}
	cached += buffers + reclaim;
	cached = cached > shmem ? cached - shmem : 0;
	if (!have_avail) /* before Linux 3.14 */
		avail = freemem + cached;
	s->used = s->mem > avail ? s->mem - avail : 0;
	s->cache = s->mem > s->used + freemem ? s->mem - s->used - freemem : 0;
	s->swapped = s->swap > swapfree ? s->swap - swapfree : 0;

	if (read_at(AT_FDCWD, "/proc/loadavg", buf, size) > 0)
		sscanf(buf, "%lf %lf %lf", s->load, s->load + 1, s->load + 2);
}

struct stat_line {
	char comm[64], state;
	int ppid, nice, threads;
	unsigned flags;
	unsigned long long ticks, start;
	long long rss; /* pages */
};

/* The name can contain spaces and parentheses, so look for the last one. */
static int parse_stat(char *buf, struct stat_line *st)
{
	char *open = strchr(buf, '('), *close = strrchr(buf, ')'), *p;
	long long v[25] = { 0 };

	if (!open || !close || close < open || !close[1] || !close[2])
		return 0;
	*close = 0;
	copy(st->comm, sizeof st->comm, open + 1);
	st->state = close[2];
	p = close + 3;
	for (int i = 4; i <= 24; i++) { /* numbered as in proc(5) */
		char *end;
		v[i] = strtoll(p, &end, 10);
		if (end == p)
			return 0;
		p = end;
	}
	st->ppid = (int)v[4];
	st->flags = (unsigned)v[9];
	st->ticks = (unsigned long long)(v[14] + v[15]);
	st->nice = (int)v[19];
	st->threads = (int)v[20];
	st->start = (unsigned long long)v[22];
	st->rss = v[24];
	return 1;
}

static int read_stat(int procfd, int pid, struct stat_line *st)
{
	char path[32], buf[1024];
	snprintf(path, sizeof path, "%d/stat", pid);
	return read_at(procfd, path, buf, sizeof buf) > 0 && parse_stat(buf, st);
}

static int by_number(const void *a, const void *b)
{
	int x = *(const int *)a, y = *(const int *)b;
	return (x > y) - (x < y);
}

static void take_sample(void)
{
	static DIR *dir;
	static int *pids, pid_cap;
	struct snap s = { 0 };
	const struct snap *prev = snap_at(next_seq - 1);
	struct dirent *d;
	int npid = 0, procfd, old = 0;
	double secs;

	if (!dir && !(dir = opendir("/proc")))
		die("cannot read /proc");
	procfd = dirfd(dir);
	s.seq = next_seq;
	s.mono = clock_ms(CLOCK_BOOTTIME);
	s.wall = clock_ms(CLOCK_REALTIME);
	sample_system(&s);
	secs = prev ? dmax((double)(s.mono - prev->mono) / 1000, .001) : 1;

	rewinddir(dir);
	while ((d = readdir(dir))) {
		if (d->d_name[0] < '1' || d->d_name[0] > '9')
			continue;
		if (npid == pid_cap) {
			pid_cap = pid_cap ? 2 * pid_cap : 512;
			pids = grow(pids, (size_t)pid_cap, sizeof *pids);
		}
		pids[npid++] = atoi(d->d_name);
	}
	qsort(pids, (size_t)npid, sizeof *pids, by_number);
	s.e = grow(NULL, (size_t)npid, sizeof *s.e);

	for (int i = 0; i < npid; i++) {
		struct stat_line st;
		struct ent *e = &s.e[s.n];
		struct proc *p = NULL;
		unsigned long long used = 0;

		if (i && pids[i] == pids[i - 1])
			continue;
		if (!read_stat(procfd, pids[i], &st))
			continue; /* it just exited */
		while (prev && old < prev->n && prev->e[old].p->pid < pids[i])
			old++;
		if (prev && old < prev->n && prev->e[old].p->pid == pids[i] &&
		    prev->e[old].p->start == st.start) {
			p = prev->e[old].p;
			/* The counter is kept in 32 bits: let it wrap around. */
			used = (unsigned)st.ticks - prev->e[old].ticks;
			if (used > UINT_MAX / 2)
				used = 0;
		} else if (prev && (double)st.start / (double)hz * 1000 + 50 >=
		           (double)prev->mono) {
			used = st.ticks; /* started after the last sample */
		}
		if (!p) {
			p = grow(NULL, 1, sizeof *p);
			memset(p, 0, sizeof *p);
			p->pid = pids[i];
			p->start = st.start;
			p->first = s.seq;
			p->kernel = !!(st.flags & KTHREAD);
			identify(p, procfd, st.comm);
		} else {
			char comm[64];
			clean(comm, sizeof comm, st.comm);
			/* fork() comes before exec(), so look again for a while. */
			if (!p->kernel && (s.seq - p->first <= 2 ||
			    strcmp(comm, p->comm) || (s.seq + p->pid) % 64 == 0))
				identify(p, procfd, st.comm);
		}
		if (p->first == s.seq || (s.seq + p->pid) % 16 == 0) {
			struct stat info;
			char path[16];
			snprintf(path, sizeof path, "%d", pids[i]);
			if (!fstatat(procfd, path, &info, 0))
				p->uid = info.st_uid;
		}
		p->last = s.seq;
		e->p = p;
		e->ppid = st.ppid;
		e->cpu = (float)dmin((double)used * 100 / (double)hz / secs,
		                     100.0 * ncpu);
		e->rss = (unsigned)(st.rss > 0 ? st.rss * page_kb : 0);
		e->ticks = (unsigned)st.ticks;
		e->threads = (unsigned short)imin(st.threads, USHRT_MAX);
		e->nice = (signed char)st.nice;
		e->state = isalpha((unsigned char)st.state) ? st.state : '?';
		s.threads += st.threads;
		s.n++;
	}
	if (s.n < npid / 2)
		s.e = grow(s.e, (size_t)s.n, sizeof *s.e);

	while (ring_n && (ring_n == MAX_SNAPS || (ring_n > MIN_SNAPS &&
	       ring_bytes + snap_size(&s) > MAX_HISTORY)))
		forget_oldest();
	ring[ring_head] = s;
	ring_head = (ring_head + 1) % MAX_SNAPS;
	ring_n++;
	ring_bytes += snap_size(&s);
	next_seq++;
	if (pin >= 0 && pin < oldest())
		pin = oldest();
}

/* ----------------------------------------------------------------- screen */

#define BOLD 1
#define REV  2 /* used only without colors */
#define CUT  4 /* for put(): show that the text did not fit */
#define KEEP 0xff000000u /* keep the background that is there */

struct cell { uint32_t ch, fg, bg; int attr; };

static struct cell *front, *back;
static int R, C;
static char *out;
static size_t out_n, out_cap;
static struct termios saved;
static int in_tui;

static void emit(const char *s, size_t n)
{
	if (out_n + n > out_cap) {
		out_cap = 2 * (out_n + n) + 4096;
		out = grow(out, out_cap, 1);
	}
	memcpy(out + out_n, s, n);
	out_n += n;
}

__attribute__((format(printf, 1, 2)))
static void emitf(const char *fmt, ...)
{
	char b[128];
	va_list ap;
	int n;
	va_start(ap, fmt);
	n = vsnprintf(b, sizeof b, fmt, ap);
	va_end(ap);
	emit(b, (size_t)imin(n, sizeof b - 1));
}

static void flush_out(void)
{
	size_t done = 0;
	while (done < out_n) {
		ssize_t r = write(STDOUT_FILENO, out + done, out_n - done);
		if (r < 0) {
			struct pollfd p = { STDOUT_FILENO, POLLOUT, 0 };
			if (errno == EINTR)
				continue;
			if (errno != EAGAIN || poll(&p, 1, 1000) <= 0)
				break;
			continue;
		}
		done += (size_t)r;
	}
	out_n = 0;
}

static uint32_t mix(uint32_t a, uint32_t b, double t)
{
	uint32_t r = 0;
	int k = (int)(dmin(dmax(t, 0), 1) * 256);
	for (int s = 0; s < 24; s += 8) {
		int x = a >> s & 255, y = b >> s & 255;
		r |= (uint32_t)(x + (y - x) * k / 256) << s;
	}
	return r;
}

static int distance(uint32_t a, uint32_t b)
{
	int r = (int)(a >> 16 & 255) - (int)(b >> 16 & 255);
	int g = (int)(a >> 8 & 255) - (int)(b >> 8 & 255);
	int l = (int)(a & 255) - (int)(b & 255);
	return 3 * r * r + 6 * g * g + 2 * l * l;
}

static int to_256(uint32_t c)
{
	static const int step[6] = { 0, 95, 135, 175, 215, 255 };
	uint32_t cube = 0;
	int index = 16, gray, g;

	for (int s = 16; s >= 0; s -= 8) {
		int v = c >> s & 255, best = 0;
		for (int i = 1; i < 6; i++)
			if (abs(v - step[i]) < abs(v - step[best]))
				best = i;
		cube |= (uint32_t)step[best] << s;
		index += best * (s == 16 ? 36 : s == 8 ? 6 : 1);
	}
	gray = (int)((c >> 16 & 255) * 3 + (c >> 8 & 255) * 6 + (c & 255)) / 10;
	g = imin(imax((gray - 3) / 10, 0), 23);
	return distance(c, cube) <= distance(c, (uint32_t)(8 + 10 * g) * 0x10101u)
	       ? index : 232 + g;
}

static const uint32_t ansi[16] = {
	0x000000, 0xaa0000, 0x00aa00, 0xaa5500, 0x0000aa, 0xaa00aa,
	0x00aaaa, 0xaaaaaa, 0x555555, 0xff5555, 0x55ff55, 0xffff55,
	0x5555ff, 0xff55ff, 0x55ffff, 0xffffff
};

static int to_16(uint32_t c, int n)
{
	int r = c >> 16 & 255, g = c >> 8 & 255, b = c & 255, best = -1;
	int vivid = imax(r, imax(g, b)) - imin(r, imin(g, b)) > 60;

	for (int i = 0; i < n; i++) {
		if (vivid && (i % 8 == 0 || i % 8 == 7))
			continue; /* the hue tells programs apart, so no gray */
		if (best < 0 || distance(c, ansi[i]) < distance(c, ansi[best]))
			best = i;
	}
	return best;
}

static void emit_color(uint32_t c, int bg)
{
	int i;
	if (depth && bg && c == T->bg && !paint) {
		emitf("\033[49m");
	} else if (depth && !bg && T->kind == DK_TERMINAL &&
	           (c == T->text || c == T->bright)) {
		emitf("\033[39m"); /* readable on a light terminal, too */
	} else if (depth == 24) {
		emitf("\033[%d;2;%d;%d;%dm", bg ? 48 : 38, (int)(c >> 16 & 255),
		      (int)(c >> 8 & 255), (int)(c & 255));
	} else if (depth == 8) {
		emitf("\033[%d;5;%dm", bg ? 48 : 38, to_256(c));
	} else if (depth == 4) {
		i = to_16(c, bg ? backgrounds : foregrounds);
		if (!bg && !i && foregrounds == 8 && (c >> 8 & 255) >= 0x40)
			i = 7; /* there is no dark gray, and black is not seen */
		emitf("\033[%dm", (bg ? 40 : 30) + (i < 8 ? i : i + 52));
	}
}

/* The same picture without Unicode. */
static void to_ascii(struct cell *c)
{
	uint32_t ch = c->ch;

	if (ch < 128)
		return;
	if (ch >= 0x2581 && ch <= 0x2588) { /* lower blocks */
		int full = ch >= 0x2585;
		if (depth) {
			c->ch = ' ';
			if (full)
				c->bg = c->fg;
		} else {
			c->ch = " .:-=+*#"[ch - 0x2581];
		}
		return;
	}
	if (ch >= 0x2589 && ch <= 0x258f) { /* left blocks */
		c->ch = ch <= 0x258c ? (depth ? ' ' : '#') : ' ';
		if (depth && ch <= 0x258c)
			c->bg = c->fg;
		return;
	}
	switch (ch) {
	case 0x2502: case 0x251c: c->ch = '|'; break;
	case 0x252c: c->ch = '+'; break;
	case 0x2500: c->ch = '-'; break;
	case 0x2594: c->ch = ' '; break;
	case 0x2514: c->ch = '`'; break;
	case 0x2518: c->ch = '+'; break;
	case 0x2590: c->ch = ' '; c->bg = c->fg; break;
	case 0x25be: c->ch = 'v'; break;
	case 0x25b4: c->ch = '^'; break;
	case 0x203a: case 0x25b6: c->ch = '>'; break;
	case 0x25c0: c->ch = '<'; break;
	case 0x2190: c->ch = '<'; break;
	case 0x2192: c->ch = '>'; break;
	case 0x2191: c->ch = '^'; break;
	case 0x2193: c->ch = 'v'; break;
	case 0x25cf: case 0x25a0: c->ch = '*'; break;
	case 0x00b7: c->ch = '.'; break;
	case 0x00d7: c->ch = 'x'; break;
	case 0x2020: c->ch = '+'; break;
	case 0x2026: c->ch = '~'; break;
	default: c->ch = '?';
	}
}

static void set(int y, int x, uint32_t ch, uint32_t fg, uint32_t bg, int attr)
{
	struct cell *c;
	if (y < 0 || y >= R || x < 0 || x >= C)
		return;
	c = &back[y * C + x];
	c->ch = ch;
	c->fg = fg;
	if (bg != KEEP)
		c->bg = bg;
	c->attr = attr;
}

static void fill(int y, int x, int w, uint32_t bg)
{
	for (int i = 0; i < w; i++)
		set(y, x + i, ' ', T->text, bg, 0);
}

/* Write text up to column end; returns the column after it. */
static int put(int y, int x, int end, uint32_t fg, uint32_t bg, int attr,
               const char *s)
{
	end = imin(end, C);
	while (*s && x < end) {
		uint32_t ch = decode(&s);
		int w = ch < 128 ? 1 : wcwidth((wchar_t)ch);

		if (!w)
			continue;
		if (w < 0) {
			/* The C locale does not know our own symbols. */
			w = 1;
			if (ch < 0x2000 || ch > 0x25ff)
				ch = '?';
		}
		if (x + w > end || (x + w == end && *s && attr & CUT)) {
			set(y, x, 0x2026, fg, bg, attr & 3);
			return end;
		}
		set(y, x, ch, fg, bg, attr & 3);
		if (w == 2)
			set(y, x + 1, 0, fg, bg, attr & 3);
		x += w;
	}
	return x;
}

__attribute__((format(printf, 7, 8)))
static int putf(int y, int x, int end, uint32_t fg, uint32_t bg, int attr,
                const char *fmt, ...)
{
	char b[512];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(b, sizeof b, fmt, ap);
	va_end(ap);
	return put(y, x, end, fg, bg, attr, b);
}

static int text_width(const char *s)
{
	int n = 0;
	while (*s) {
		uint32_t ch = decode(&s);
		int w = ch < 128 ? 1 : wcwidth((wchar_t)ch);
		n += w < 0 ? 1 : w;
	}
	return n;
}

static void put_right(int y, int end, uint32_t fg, uint32_t bg, int attr,
                      const char *s)
{
	put(y, end - text_width(s), end, fg, bg, attr, s);
}

static void present(void)
{
	uint32_t fg = 1u << 25, bg = 1u << 25; /* unknown */
	int attr = 0, cy = -1, cx = -1;

	emitf("\033[?2026h");
	for (int y = 0; y < R; y++)
		for (int x = 0; x < C; x++) {
			struct cell c = back[y * C + x], *f = &front[y * C + x];
			char b[4];
			if (!unicode)
				to_ascii(&c);
			if (depth == 4 && c.attr & BOLD && !to_16(c.fg, 16))
				c.attr &= ~BOLD; /* bold black is gray on many terminals */
			if (c.ch == ' ' && !c.attr)
				c.fg = c.bg; /* invisible, do not send it */
			if (!memcmp(&c, f, sizeof c))
				continue;
			*f = c;
			if (!c.ch)
				continue; /* second half of a wide character */
			if (cy != y || cx != x)
				emitf("\033[%d;%dH", y + 1, x + 1);
			if (c.attr != attr) {
				emitf("\033[0%s%sm", c.attr & BOLD ? ";1" : "",
				      c.attr & REV && !depth ? ";7" : "");
				attr = c.attr;
				fg = bg = 1u << 25;
			}
			if (c.fg != fg && (c.ch != ' ' || c.attr))
				emit_color(fg = c.fg, 0);
			if (c.bg != bg)
				emit_color(bg = c.bg, 1);
			emit(b, (size_t)encode(b, c.ch));
			cy = y;
			cx = x + 1;
			if (x + 1 < C && !back[y * C + x + 1].ch) {
				front[y * C + x + 1].ch = 1; /* always compare unequal */
				cx++;
			}
		}
	emitf("\033[0m\033[?2026l");
	flush_out();
}

static void resize(void)
{
	struct winsize ws;

	resized = 0;
	R = 24;
	C = 80;
	if (!ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) && ws.ws_row && ws.ws_col) {
		R = imin(ws.ws_row, MAX_ROWS);
		C = imin(ws.ws_col, MAX_COLS);
	}
	front = grow(front, (size_t)(R * C), sizeof *front);
	back = grow(back, (size_t)(R * C), sizeof *back);
	memset(front, 0xff, (size_t)(R * C) * sizeof *front);
	emitf("\033[0m\033[2J");
}

static void tui_leave(void)
{
	static const char end[] =
		"\033[?1000l\033[?1006l\033[0m\033[?25h\033[?7h\033[?1049l";
	if (!in_tui)
		return;
	in_tui = 0;
	/* Also called from a signal handler: only write() and tcsetattr(). */
	if (write(STDOUT_FILENO, end, sizeof end - 1) < 0)
		return;
	tcsetattr(STDIN_FILENO, TCSAFLUSH, &saved);
}

static void tui_enter(void)
{
	struct termios t;

	if (tcgetattr(STDIN_FILENO, &saved)) {
		fprintf(stderr, "dctop: standard input is not a terminal\n");
		exit(1);
	}
	t = saved;
	t.c_iflag &= ~(tcflag_t)(IXON | ICRNL | INLCR | ISTRIP);
	t.c_lflag &= ~(tcflag_t)(ICANON | ECHO | IEXTEN);
	t.c_cc[VMIN] = 0;
	t.c_cc[VTIME] = 0;
	in_tui = 1;
	tcsetattr(STDIN_FILENO, TCSAFLUSH, &t);
	emitf("\033[?1049h\033[?25l\033[?7l");
	if (mouse)
		emitf("\033[?1000h\033[?1006h");
	resized = 1;
}

/* ----------------------------------------------------------------- colors */

/*
 * A program prefers the same color on every run. If that is taken by another
 * program that has been drawn, it gets the least used one nearby.
 */
static uint32_t app_color(struct app *a)
{
	/* With 16 colors, use those that are colors. Nothing is readable on the
	 * dark blue, which is also the color of the bars. */
	static const int vivid[11] = { 6, 3, 2, 5, 1, 14, 11, 10, 13, 12, 9 };
	int n = depth != 4 ? SLOTS : backgrounds == 8 ? 5 : 11;

	if (a->slot < 0) {
		int used[SLOTS] = { 0 }, best;
		uint32_t h = 2166136261u;
		for (const char *s = a->name; *s; s++)
			h = (h ^ (unsigned char)*s) * 16777619u;
		best = (int)((h ^ h >> 15) % (unsigned)n);
		for (int i = 0; i < napps; i++)
			if (apps[i]->slot >= 0)
				used[apps[i]->slot]++;
		for (int i = 1, s = best; i < n; i++) {
			s = (s + 7) % n;
			if (used[s] < used[best])
				best = s;
		}
		a->slot = best;
	}
	return depth == 4 ? ansi[vivid[a->slot]] : T->pal[a->slot];
}

/* Take a theme into use, or the shared one: DK_SHARED. */
static void use_theme(int pick)
{
	static int keep = -1; /* what the user wants for the background */
	const struct dk_theme *t;
	const uint32_t *c;
	const char *own;

	if (keep < 0)
		keep = paint;
	theme_pick = pick;
	t = dk_theme_get(dk_choice_theme(pick));
	look.name = t->name;
	look.kind = t->kind;
	own = t->kind == DK_DEFAULT ? "aurora" : t->name;
	if (t->kind == DK_DEFAULT)
		t = dk_theme_get(dk_theme_find(own));
	c = t->c;
	look.bg = c[DK_BG];
	look.panel = c[DK_PANEL];
	look.line = c[DK_LINE];
	look.faint = c[DK_FAINT];
	look.dim = c[DK_DIM];
	look.text = c[DK_TEXT];
	look.bright = c[DK_BRIGHT];
	look.accent = c[DK_ACCENT];
	look.accent2 = c[DK_ACCENT2];
	look.cool = c[DK_COOL];
	look.good = c[DK_GOOD];
	look.warn = c[DK_WARN];
	look.hot = c[DK_BAD];
	look.ink = t->kind == DK_LIGHT ? 0x111213 : mix(c[DK_BG], 0, .3);
	/* The eight colors of the theme, then the same lighter and darker. */
	for (int k = 0; k < SLOTS; k++)
		look.pal[k] = mix(c[DK_S1 + k % 8], k < 16 ? c[DK_BRIGHT] : c[DK_BG],
		                 k < 8 ? 0 : k < 16 ? .4 : .3);
	for (size_t k = 0; k < sizeof palettes / sizeof *palettes; k++)
		if (!strcmp(palettes[k].name, own))
			memcpy(look.pal, palettes[k].pal, sizeof look.pal);
	paint = keep && t->kind != DK_TERMINAL;
	if (depth != (t->kind == DK_TERMINAL && full_depth ? 4 : full_depth)) {
		depth = t->kind == DK_TERMINAL && full_depth ? 4 : full_depth;
		for (int k = 0; k < napps; k++)
			apps[k]->slot = -1; /* there are fewer colors, or more */
	}
}

static uint32_t heat(double f)
{
	if (f < .35)
		return mix(T->cool, T->good, f / .35);
	if (f < .7)
		return mix(T->good, T->warn, (f - .35) / .35);
	return mix(T->warn, T->hot, (f - .7) / .3);
}

/* ------------------------------------------------------------------- rows */

static struct snap *cur; /* the sample that is being drawn */

static double value_of(const struct ent *e)
{
	return lens_mem ? (double)e->rss : (double)e->cpu;
}

static int matches(const struct ent *e)
{
	const struct proc *p = e->p;
	char pid[16];

	if (!show_kernel && p->kernel)
		return 0;
	if (only_user && strcmp(user_name(p->uid), only_user))
		return 0;
	if (!*filter)
		return 1;
	snprintf(pid, sizeof pid, "%d", p->pid);
	return strcasestr(p->app->name, filter) || strcasestr(p->comm, filter) ||
	       /* Our own command line may contain the filter. */
	       (p->cmd && p->pid != getpid() && strcasestr(p->cmd, filter)) ||
	       strcasestr(user_name(p->uid), filter) || !strcmp(pid, filter);
}

static struct row *add_row(void)
{
	if (nrows == rows_cap) {
		rows_cap = rows_cap ? 2 * rows_cap : 512;
		rows = grow(rows, (size_t)rows_cap, sizeof *rows);
	}
	memset(&rows[nrows], 0, sizeof *rows);
	return &rows[nrows++];
}

static struct row *add_ent(const struct ent *e)
{
	struct row *r = add_row();
	r->e = e;
	r->app = e->p->app;
	r->cpu = e->cpu;
	r->rss = e->rss;
	r->ticks = e->ticks;
	r->count = 1;
	return r;
}

static int compare(const void *a, const void *b)
{
	const struct row *x = a, *y = b;
	double d = 0;

	switch (sort_by) {
	case S_CPU:  d = y->cpu - x->cpu; break;
	case S_MEM:  d = y->rss - x->rss; break;
	case S_PID:  d = x->e->p->pid - y->e->p->pid; break;
	case S_TIME: d = (double)y->ticks - (double)x->ticks; break;
	case S_USER: d = strcmp(user_name(x->e->p->uid),
	                        user_name(y->e->p->uid)); break;
	case S_NAME: d = strcasecmp(x->app->name, y->app->name); break;
	}
	if (reverse)
		d = -d;
	if (d == 0) /* idle processes: the ones with more memory first */
		d = sort_by == S_CPU ? y->rss - x->rss : y->cpu - x->cpu;
	if (d == 0)
		d = x->e->p->pid - y->e->p->pid;
	return (d > 0) - (d < 0);
}

/* Turn the sorted rows into a tree, keeping the order among siblings. */
static void make_tree(void)
{
	int n = nrows, top = 0, done = 0;
	struct row *sorted, *result;
	struct link { int pid, row; } *index;
	int *child, *next, *stack;

	if (!n)
		return;
	sorted = grow(NULL, (size_t)n, sizeof *sorted);
	result = grow(NULL, (size_t)n, sizeof *result);
	index = grow(NULL, (size_t)n, sizeof *index);
	child = grow(NULL, (size_t)n + 1, sizeof *child);
	next = grow(NULL, (size_t)n, sizeof *next);
	stack = grow(NULL, (size_t)n, sizeof *stack);
	memcpy(sorted, rows, (size_t)n * sizeof *rows);
	for (int i = 0; i < n; i++) {
		index[i] = (struct link){ sorted[i].e->p->pid, i };
		child[i] = -1;
	}
	child[n] = -1; /* the roots */
	qsort(index, (size_t)n, sizeof *index, by_number);
	for (int i = n - 1; i >= 0; i--) {
		int key = sorted[i].e->ppid;
		struct link *l = key ? bsearch(&key, index, (size_t)n,
		                               sizeof *index, by_number) : NULL;
		int parent = l && l->row != i ? l->row : n;
		next[i] = child[parent];
		child[parent] = i;
	}
	for (int root = child[n]; root >= 0; root = next[root]) {
		stack[top++] = root;
		while (top) {
			int i = stack[top - 1];
			struct row *r = &sorted[i];
			if (i != root) {
				/* The parent's children were pushed one at a time. */
				const struct row *p = &sorted[stack[top - 2]];
				r->depth = p->depth + 1;
				r->last = next[i] < 0;
				r->bars = p->bars;
				if (p->depth && !p->last && p->depth < 64)
					r->bars |= 1ull << p->depth;
			}
			result[done++] = *r;
			if (child[i] >= 0) {
				stack[top++] = child[i];
				continue;
			}
			/* Go up until there is a next sibling. */
			while (top && (i = stack[--top]) != root && next[i] < 0)
				;
			if (i != root)
				stack[top++] = next[i];
			else
				top = 0;
		}
	}
	/* A loop of parents cannot happen in one read, but may in several. */
	memcpy(rows, result, (size_t)done * sizeof *rows);
	nrows = done;
	free(sorted);
	free(result);
	free(index);
	free(child);
	free(next);
	free(stack);
}

static int is_selected(const struct row *r)
{
	if (grouped)
		return r->app == sel_app;
	return sel_pid && r->e->p->pid == sel_pid && r->e->p->start == sel_start;
}

static void build_rows(void)
{
	nrows = 0;
	if (grouped) {
		for (int i = 0; i < napps; i++)
			apps[i]->mark = -1;
		for (int i = 0; i < cur->n; i++) {
			const struct ent *e = &cur->e[i];
			struct row *r;
			if (!matches(e))
				continue;
			if (e->p->app->mark < 0) {
				e->p->app->mark = nrows;
				add_ent(e);
				continue;
			}
			r = &rows[e->p->app->mark];
			r->cpu += e->cpu;
			r->rss += e->rss;
			r->ticks += e->ticks;
			r->count++;
			if (e->cpu > r->e->cpu)
				r->e = e;
		}
	} else {
		for (int i = 0; i < cur->n; i++)
			if (matches(&cur->e[i]))
				add_ent(&cur->e[i]);
		for (int k = 1; !tree && k < GHOSTS; k++) {
			const struct snap *s = snap_at(cur->seq - k);
			for (int i = 0; s && i < s->n; i++)
				if (s->e[i].p->last == s->seq && matches(&s->e[i]))
					add_ent(&s->e[i])->ghost = k;
		}
	}
	if (nrows)
		qsort(rows, (size_t)nrows, sizeof *rows, compare);
	if (tree && !grouped)
		make_tree();
	for (int i = 0; i < nrows; i++)
		if (is_selected(&rows[i])) {
			sel_row = i;
			return;
		}
	sel_row = imax(imin(sel_row, nrows - 1), 0);
}

static int has_selection(void) { return grouped ? !!sel_app : !!sel_pid; }

static void select_row(int i)
{
	if (!nrows)
		return;
	sel_row = imax(imin(i, nrows - 1), 0);
	sel_pid = rows[sel_row].e->p->pid;
	sel_start = rows[sel_row].e->p->start;
	sel_app = rows[sel_row].app;
}

static void unselect(void)
{
	sel_pid = 0;
	sel_app = NULL;
	sel_row = scroll_row = 0;
	details = 0;
}

/* The program whose color stays bright, NULL = all. */
static struct app *spotlight(void)
{
	return has_selection() ? sel_app : NULL;
}

/* The first and the last row stand out from the content between them. */
static uint32_t bar_color(void)
{
	return depth == 4 ? ansi[4] : mix(T->line, T->accent, .12);
}

static uint32_t bar_text(void) { return mix(T->dim, T->text, .6); }

/* Lines between the sections. */
static uint32_t rule_color(void) { return mix(T->line, T->faint, .6); }

static void rule(int y, int x)
{
	for (; x < C; x++)
		set(y, x, 0x2500, rule_color(), T->bg, 0);
}

/* ----------------------------------------------------------------- header */

static void draw_title(void)
{
	static const char name[] = "dctop";
	char b[16], ago[24], c[64];
	int x = 1, right = C - 1;
	struct tm tm;
	time_t t = (time_t)(cur->wall / 1000);
	long long up = cur->mono / 1000;

	fill(0, 0, C, bar_color());
	for (int i = 0; name[i]; i++, x++)
		set(0, x, (uint32_t)name[i], mix(T->accent, T->accent2, i / 4.0),
		    KEEP, BOLD);
	localtime_r(&t, &tm);
	strftime(b, sizeof b, "%H:%M:%S", &tm);
	if (pin < 0) {
		put(0, right - 8, right, T->text, KEEP, 0, b);
		put(0, right - 15, right - 9, T->good, KEEP, BOLD, "● live");
		right -= 16;
	} else {
		const struct snap *now = snap_at(next_seq - 1);
		snprintf(c, sizeof c, " ◀ %s  %s ago ", b,
		         fmt_span(ago, sizeof ago, (now->mono - cur->mono) / 1000));
		right -= text_width(c);
		put(0, right, C - 1, T->bg, T->warn, BOLD | REV, c);
		right--;
	}
	x = put(0, x + 2, right, T->bright, KEEP, 0, hostname);
	x = putf(0, x + 2, right, bar_text(), KEEP, 0, "up %s",
	         fmt_span(b, sizeof b, up));
	x = put(0, x + 2, right, bar_text(), KEEP, 0, "load ");
	for (int i = 0; i < 3; i++)
		x = putf(0, x, right, mix(heat(cur->load[i] / ncpu),
		         T->bright, .3), KEEP, 0, "%.2f ",
		         cur->load[i]);
	x++;
	for (int i = 0; i < 3; i++) {
		snprintf(c, sizeof c, i == 0 ? "%d processes" : i == 1 ?
		         " · %d threads" : " · %d running",
		         i == 0 ? cur->n : i == 1 ? cur->threads : cur->running);
		if (x + text_width(c) > right)
			break;
		x = put(0, x, right, bar_text(), KEEP, 0, c);
	}
}

/* A bar with a smooth end. The part up to f2 has another background. */
static void bar(int y, int x, int w, double f, double f2, uint32_t second)
{
	static const uint32_t part[8] = {
		' ', 0x258f, 0x258e, 0x258d, 0x258c, 0x258b, 0x258a, 0x2589
	};
	int a = (int)(dmin(dmax(f, 0), 1) * w * 8 + .5);
	int b = (int)(dmin(dmax(f2, 0), 1) * w * 8 + .5);

	for (int i = 0; i < w; i++) {
		int n = a - 8 * i, m = b - 8 * i;
		uint32_t c = heat((i + .5) / w), under;
		under = m >= 4 ? second : mix(T->bg, T->line, .55);
		if (n >= 8)
			set(y, x + i, 0x2588, c, under, 0);
		else if (n > 0)
			set(y, x + i, part[n], c, under, 0);
		else
			set(y, x + i, !depth ? (m >= 4 ? ':' : '.') : ' ',
			    T->dim, under, 0);
	}
}

static void draw_gauges(void)
{
	char a[16], b[16];
	double f = cur->cpu / (100.0 * ncpu);
	int half = C / 2, x, w, cores = cur->ncore, cells, end;

	fill(1, 0, C, T->bg);
	/* CPU: bar, percentage and one cell for each core. */
	cells = imin(cores, imax(half - 24, 0));
	if (cells < 2)
		cells = 0;
	w = imin(imax(half - 14 - (cells ? cells + 1 : 0), 4), 40);
	x = put(1, 1, C, T->dim, KEEP, 0, "CPU ");
	bar(1, x, w, f, 0, 0);
	x += w;
	x = putf(1, x + 1, C, heat(f), KEEP, BOLD, "%3.0f%%", f * 100) + 1;
	for (int i = 0; i < cells; i++) {
		int from = i * cores / cells, to = (i + 1) * cores / cells, sum = 0;
		double v;
		for (int k = from; k < to; k++)
			sum += cur->core[k];
		v = sum / 255.0 / imax(to - from, 1);
		set(1, x + i, 0x2581 + (uint32_t)(v * 7 + .5), heat(v), T->panel, 0);
	}

	x = put(1, half, C, T->dim, KEEP, 0, "MEM ");
	f = cur->mem ? (double)cur->used / (double)cur->mem : 0;
	end = C - 1;
	if (cur->swap && C >= 100) {
		double s = (double)cur->swapped / (double)cur->swap;
		char t[64];
		snprintf(t, sizeof t, "SWAP %s", fmt_kb(a, sizeof a,
		         (double)cur->swapped));
		put_right(1, end, s > .5 ? heat(s) : T->dim, KEEP, 0, t);
		end -= 12;
	}
	w = imax(end - x - 13, 4);
	bar(1, x, w, f, cur->mem ? (double)(cur->used + cur->cache) /
	    (double)cur->mem : 0, mix(T->line, T->cool, .45));
	putf(1, x + w + 1, end, T->text, KEEP, 0, "%s/%s",
	     fmt_kb(a, sizeof a, (double)cur->used),
	     fmt_kb(b, sizeof b, (double)cur->mem));
}

/* ------------------------------------------------------------------ river */

static struct rect river, list, map; /* for the mouse */
static long river_first;             /* sample in its first column */

static int river_value(const struct snap *s, double *total)
{
	*total = lens_mem ? (double)s->used : s->cpu;
	return s->n;
}

/*
 * The use of the whole machine over time. Each column is one sample, stacked
 * from the programs that used the most in the visible window. What is left
 * is the kernel and processes that lived too short to be seen.
 */
static void draw_river(int y, int h)
{
	static const double nice[] = {
		.01, .02, .05, .1, .2, .3, .4, .5, .6, .8, 1
	};
	struct app *band[MAX_BANDS];
	int nband = 0, left = 5, w = C - left - 1, x;
	int rh = h - 2;
	long end = next_seq - 1, first;
	double top = 0, cap, scale = 1;
	struct app *spot = spotlight();
	uint32_t rest = mix(T->faint, T->bg, .35);
	char b[24];

	if (pin >= 0 && pin < end - w + 1)
		end = imin((int)end, (int)(pin + w / 2));
	first = end - w + 1;
	river = (struct rect){ left, y + 1, w, rh };
	river_first = first;

	for (int i = 0; i < napps; i++) {
		apps[i]->w = 0;
		apps[i]->band = -1;
	}
	for (long q = first; q <= end; q++) {
		const struct snap *s = snap_at(q);
		double total;
		if (!s || !river_value(s, &total))
			continue;
		top = dmax(top, total);
		for (int i = 0; i < s->n; i++)
			s->e[i].p->app->w += value_of(&s->e[i]);
	}
	while (nband < MAX_BANDS) {
		struct app *best = NULL;
		for (int i = 0; i < napps; i++)
			if (apps[i]->band < 0 && apps[i]->w > 0 &&
			    (!best || apps[i]->w > best->w))
				best = apps[i];
		if (!best)
			break;
		best->band = nband;
		band[nband++] = best;
	}
	if (spot && spot->band < 0 && nband == MAX_BANDS) {
		band[nband - 1]->band = -1;
		band[nband - 1] = spot;
		spot->band = nband - 1;
	}
	cap = lens_mem ? (double)cur->mem : 100.0 * ncpu;
	for (size_t i = 0; i < sizeof nice / sizeof *nice; i++) {
		scale = nice[i];
		if (top <= cap * scale * 1.001)
			break;
	}
	cap *= scale;
	if (cap <= 0)
		cap = 1;

	/* Heading with the programs of the shown sample as a legend. */
	fill(y, 0, C, T->bg);
	x = put(y, 1, C, T->bright, KEEP, BOLD, lens_mem ? "Memory" : "CPU");
	x = put(y, x, C, T->dim, KEEP, 0, " by program  ");
	for (int i = 0; i < napps; i++)
		apps[i]->w = 0;
	for (int i = 0; i < cur->n; i++)
		cur->e[i].p->app->w += value_of(&cur->e[i]);
	for (int k = 0; k < nband; k++) {
		struct app *best = NULL;
		int need;
		for (int i = 0; i < nband; i++)
			if (band[i]->w > 0 && (!best || band[i]->w > best->w))
				best = band[i];
		if (!best || (!lens_mem && best->w < .5))
			break;
		if (lens_mem)
			fmt_kb(b, sizeof b, best->w);
		else
			strcat((char *)fmt_cpu(b, sizeof b - 1, best->w), "%");
		need = text_width(best->name) + (int)strlen(b) + 5;
		if (x + need > C)
			break;
		x = put(y, x, C, app_color(best), KEEP, 0, "■ ");
		x = put(y, x, C, best == spot ? T->bright : T->text, KEEP,
		        best == spot ? BOLD : 0, best->name);
		x = putf(y, x, C, T->dim, KEEP, 0, " %s", b) + 2;
		best->w = 0;
	}
	if (y == 2) /* no room for a line of its own above */
		rule(y, x);

	for (int i = 0; i < rh; i++)
		fill(y + 1 + i, 0, C, T->bg);
	snprintf(b, sizeof b, "%.0f%%", scale * 100);
	put_right(y + 1, left - 1, T->faint, KEEP, 0, b);
	if (rh >= 6) {
		snprintf(b, sizeof b, "%g%%", scale * 50);
		put_right(y + 1 + rh / 2, left - 1, T->faint, KEEP, 0, b);
	}

	for (int c = 0; c < w; c++) {
		const struct snap *s = snap_at(first + c);
		double sum[MAX_BANDS + 1] = { 0 }, total, known = 0, at = 0;
		int edge[MAX_BANDS + 1];
		int here = s && s == cur && pin >= 0;

		if (s && river_value(s, &total)) {
			for (int i = 0; i < s->n; i++) {
				double v = value_of(&s->e[i]);
				int k = s->e[i].p->app->band;
				known += v;
				sum[k < 0 ? MAX_BANDS : k] += v;
			}
			if (known > total && known > 0)
				/* Shared memory is counted many times; clock ticks
				 * are coarse. The total is right, so fit to it. */
				for (int k = 0; k <= MAX_BANDS; k++)
					sum[k] *= total / known;
			else
				sum[MAX_BANDS] += total - known;
		}
		for (int k = 0; k <= MAX_BANDS; k++) {
			at += sum[k];
			edge[k] = (int)(dmin(at / cap, 1) * rh * 8 + .5);
		}
		for (int r = 0; r < rh; r++) {
			int lo = 8 * r, amount[MAX_BANDS + 2] = { 0 };
			int bottom = -1, other = -1, prev = lo;
			int cy = y + rh - r;
			uint32_t col[2], empty = T->bg;

			if (here)
				empty = mix(T->line, T->warn, .35);
			for (int k = 0; k <= MAX_BANDS + 1; k++) {
				int e = k <= MAX_BANDS ? imin(imax(edge[k], lo), lo + 8)
				                       : lo + 8;
				amount[k] = e - prev;
				prev = imax(prev, e);
				if (amount[k] <= 0)
					continue;
				if (bottom < 0)
					bottom = k;
				else if (other < 0 || amount[k] > amount[other])
					other = k;
			}
			for (int i = 0; i < 2; i++) {
				int k = i ? other : bottom;
				if (k < 0 || k == MAX_BANDS + 1) {
					col[i] = empty;
					continue;
				}
				col[i] = k == MAX_BANDS ? rest : app_color(band[k]);
				if (spot && (k == MAX_BANDS || band[k] != spot))
					col[i] = mix(col[i], T->bg, .66);
				else if (depth == 24) /* a little light from above */
					col[i] = mix(col[i], T->bg, .22 * (rh - 1 - r) /
					             imax(rh - 1, 1) * (rh > 3));
				if (pin >= 0 && s && s->seq > pin)
					col[i] = mix(col[i], T->bg, .5);
				if (here)
					col[i] = mix(col[i], T->bright, .4);
			}
			if (!depth) {
				uint32_t ch = bottom == MAX_BANDS + 1 ? (here ? '|' : ' ') :
				              bottom == MAX_BANDS ? '.' :
				              (uint32_t)(unsigned char)band[bottom]->name[0];
				set(cy, left + c, amount[bottom] >= 4 ? ch : here ? '|' : ' ',
				    0, 0, spot && bottom < MAX_BANDS &&
				    band[bottom] == spot ? REV : 0);
			} else if (other < 0) {
				/* A thin line in the middle of the scale. */
				int grid = bottom > MAX_BANDS && r + 1 == rh / 2;
				set(cy, left + c, grid && !here ? 0x2594 : ' ', T->line,
				    col[0], 0);
			} else {
				set(cy, left + c, 0x2580 + (uint32_t)amount[bottom],
				    col[0], col[1], 0);
			}
		}
	}

	/* The time axis is the line between the river and the rest. */
	rule(y + h - 1, 0);
	for (int c = w - 1, step = 20; c >= 0; c -= step) {
		const struct snap *s = snap_at(first + c);
		const struct snap *now = snap_at(next_seq - 1);
		long long ago;
		if (!s)
			continue;
		ago = (now->mono - s->mono + 500) / 1000;
		if (!ago)
			snprintf(b, sizeof b, " now ");
		else if (ago < 60)
			snprintf(b, sizeof b, " -%llds ", ago);
		else
			snprintf(b, sizeof b, " -%lld:%02lld ", ago / 60, ago % 60);
		if (pin >= first + c - (int)strlen(b) && pin <= first + c + 2)
			continue; /* the marker goes here */
		if (left + c - (int)strlen(b) >= left)
			put_right(y + h - 1, left + c + 2, T->dim, KEEP, 0, b);
	}
	if (pin >= 0) {
		int c = (int)(pin - first);
		if (c >= 0 && c < w)
			put(y + h - 1, left + c - 1, C, T->warn, T->bg, BOLD, " ▴ ");
	}
}

/* -------------------------------------------------------------------- map */

/* The worst aspect ratio when a row with this sum is laid along a side. */
static double worst(double sum, double big, double small, double side)
{
	double s2 = sum * sum, d2 = side * side;
	return dmax(d2 * big / s2, s2 / (d2 * small));
}

/*
 * A tile is a card with its name in a heading and a gap to its neighbors.
 * Only the selected program gets more than its name and value.
 */
static void draw_tile(const struct tile *t, double value, double share)
{
	struct app *spot = spotlight();
	uint32_t base = t->app ? app_color(t->app) : mix(T->faint, T->bg, .3);
	int chosen = spot && t->app == spot, dimmed = spot && !chosen;
	int light = (T->bg >> 8 & 255) > 128, titled = t->h >= 3 && t->w >= 4;
	int gap_x = t->x + t->w < map.x + map.w && t->w > 1;
	int gap_y = t->y + t->h < map.y + map.h && t->h > 1;
	int x = t->x + 1, end = t->x + t->w - 1, y = t->y;
	const char *name = t->app ? t->app->name : "others";
	uint32_t ink = T->ink, band, title;
	char v[40], n[48];

	if (depth == 4 && !t->app)
		base = ansi[backgrounds == 8 ? 7 : 8];
	if (dimmed && depth != 4)
		base = mix(base, T->bg, .62);
	if ((dimmed && depth != 4) || (!t->app && depth != 4))
		ink = T->text;
	band = mix(base, T->ink, dimmed && light ? .3 : .5);
	title = light ? T->bg : T->bright;
	if (depth == 4 || depth == 8) { /* few or no darker shades */
		band = depth == 4 ? T->bg : T->line;
		title = t->app ? base : T->text;
	}
	if (chosen) {
		band = T->bright;
		title = T->bg;
	}
	for (int r = 0; r < t->h; r++)
		for (int c = 0; c < t->w; c++) {
			int right = gap_x && c == t->w - 1;
			int bottom = gap_y && r == t->h - 1;
			uint32_t bg = titled && !r ? band : base, ch = ' ';
			if (!depth)
				ch = right && bottom ? 0x2518 : right ? 0x2502 :
				     bottom ? 0x2500 : ' ';
			else if (right)
				ch = 0x2590;
			else if (bottom)
				ch = unicode ? 0x2582 : '_';
			set(y + r, t->x + c, ch, T->bg, bg, 0);
		}
	if (t->w < 4)
		return;
	if (lens_mem)
		fmt_kb(v, sizeof v, value);
	else
		strcat((char *)fmt_cpu(v, sizeof v - 1, value), "%");
	if (!titled) {
		x = put(y, x, end, ink, KEEP, BOLD | CUT | (chosen ? REV : 0),
		        name) + 1;
		if (x + (int)strlen(v) <= end)
			put(y, x, end, ink, KEEP, 0, v);
		return;
	}
	put(y, x, end, title, KEEP, BOLD | CUT | (chosen ? REV : 0), name);
	y += t->h >= 5 ? 2 : 1;
	if (x + (int)strlen(v) <= end)
		put(y, x, end, ink, KEEP, BOLD, v);
	if (!chosen)
		return;
	snprintf(n, sizeof n, "%.0f%% of use", share * 100);
	if (y + 1 < t->y + t->h - 1 && x + text_width(n) <= end)
		put(y + 1, x, end, ink, KEEP, 0, n);
	snprintf(n, sizeof n, "%d process%s", t->app->count,
	         t->app->count == 1 ? "" : "es");
	if (y + 2 < t->y + t->h - 1 && x + text_width(n) <= end)
		put(y + 2, x, end, ink, KEEP, 0, n);
}

/*
 * Squarified treemap. Tiles are measured in half rows so that they look
 * square on the screen. The last value belongs to no program if others is set.
 */
static void lay_out(struct app *const *item, const double *value, int n,
                    int others, double total)
{
	double rx = map.x, ry = 0, rw = map.w, rh = 2.0 * map.h;
	double area = rw * rh;

	ntiles = 0;
	for (int i = 0; i < n; ) {
		double side = dmin(rw, rh), sum = 0, big = 0, small = 1e300, at = 0;
		double thick;
		int k = i;
		for (; k < n; k++) {
			double a = value[k] / total * area;
			double nb = dmax(big, a), ns = dmin(small, a);
			if (k > i && worst(sum + a, nb, ns, side) >
			             worst(sum, big, small, side))
				break;
			sum += a;
			big = nb;
			small = ns;
		}
		if (side < .01)
			break;
		thick = sum / side;
		for (; i < k; i++) {
			double len = value[i] / total * area / thick;
			double x0 = rx, y0 = ry, x1, y1;
			struct tile *t = &tiles[ntiles];
			if (rw <= rh) { /* along the top */
				x0 += at;
				x1 = x0 + len;
				y1 = y0 + thick;
			} else {        /* along the left side */
				y0 += at;
				y1 = y0 + len;
				x1 = x0 + thick;
			}
			at += len;
			t->x = (int)(x0 + .5);
			t->w = imin((int)(x1 + .5), map.x + map.w) - t->x;
			t->y = (int)(y0 / 2 + .5);
			t->h = imin((int)(y1 / 2 + .5), map.h) - t->y;
			t->y += map.y;
			t->app = others && i == n - 1 ? NULL : item[i];
			t->share = value[i] / total;
			if (t->w > 0 && t->h > 0)
				ntiles++;
		}
		if (rw <= rh) {
			ry += thick;
			rh -= thick;
		} else {
			rx += thick;
			rw -= thick;
		}
	}
}

/*
 * Has the use changed so much that the tiles give a wrong picture? Returns 2
 * if it is badly wrong.
 */
static int map_is_old(double total)
{
	double moved = 0, rest = 1;

	for (int i = 0; i < napps; i++)
		apps[i]->mark = 0;
	for (int i = 0; i < ntiles; i++)
		if (tiles[i].app) {
			double now = tiles[i].app->w / total;
			tiles[i].app->mark = 1;
			if (tiles[i].share - now > .05 && now < tiles[i].share / 3)
				return 2; /* a large tile for almost nothing */
			moved += dmax(now - tiles[i].share, tiles[i].share - now);
			rest -= now;
		}
	for (int i = 0; i < ntiles; i++)
		if (!tiles[i].app)
			rest -= tiles[i].share;
	moved += dmax(rest, -rest);
	if (moved / 2 > MAP_DRIFT)
		return moved / 2 > 2 * MAP_DRIFT ? 2 : 1;
	for (int i = 0; i < napps && ntiles < MAX_TILES; i++)
		if (!apps[i]->mark && apps[i]->w / total >= MAP_NEW)
			return 1;
	return 0;
}

static void draw_map(int y, int x, int h, int w)
{
	static struct app **item;
	static int cap;
	/* What the present tiles were made for. */
	static struct { struct rect r; int mem, live; long seq; int64_t at; } made;
	double total = 0, rest;
	int n = 0, used = 0, live = pin < 0, old;

	w -= x;
	for (int r = 0; r < h; r++)
		fill(y + r, x, w, T->bg);
	fill(y, x, w, T->panel); /* the same heading as the list has */
	put(y, x + 1, x + w, T->bright, KEEP, BOLD, "Map");
	put(y, x + 5, x + w, T->dim, KEEP, 0, lens_mem ?
	    "who holds the memory" : "who uses the processor");
	map = (struct rect){ x, y + 1, w, h - 1 };

	if (napps > cap) {
		cap = napps + 64;
		item = grow(item, (size_t)cap, sizeof *item);
	}
	for (int i = 0; i < napps; i++) {
		apps[i]->w = 0;
		apps[i]->count = 0;
	}
	for (int k = 0; k < SMOOTH; k++) {
		const struct snap *s = snap_at(cur->seq - k);
		if (s && !s->seq && k)
			break; /* the first sample has nothing to compare with */
		for (int i = 0; s && i < s->n; i++) {
			s->e[i].p->app->w += value_of(&s->e[i]);
			if (!k)
				s->e[i].p->app->count++;
		}
		used += !!s;
	}
	for (int i = 0; i < napps; i++) {
		apps[i]->w /= used;
		total += apps[i]->w;
	}
	if (total < (lens_mem ? 1 : .3) || w < 4 || h < 2) {
		ntiles = 0;
		put(y + 1 + h / 2, x + imax((w - 9) / 2, 0), x + w, T->faint, KEEP,
		    0, "all quiet");
		return;
	}

	/*
	 * Tiles that move at every sample are restless to look at. They stay
	 * until the picture is wrong, and only the numbers are updated. A
	 * rewound view always gets the map of its own moment.
	 */
	old = live && ntiles ? map_is_old(total) : 0;
	if (!ntiles || memcmp(&made.r, &map, sizeof map) || made.mem != lens_mem ||
	    made.live != live || (live ? old && cur->mono - made.at >=
	    (old == 2 ? MAP_HURRY : MAP_HOLD) : cur->seq != made.seq)) {
		double value[MAX_TILES], others = 0;
		int keep = 0;

		for (int i = 0; i < napps; i++)
			if (apps[i]->w > 0) { /* in the order of the last map */
				struct app *a = apps[i];
				int k = n++;
				for (; k && item[k - 1]->order > a->order; k--)
					item[k] = item[k - 1];
				item[k] = a;
			}
		/* Change places only when the difference is clear. */
		for (int i = 1; i < n; i++) {
			struct app *a = item[i];
			int k = i;
			for (; k && a->w > item[k - 1]->w * 1.35; k--)
				item[k] = item[k - 1];
			item[k] = a;
		}
		for (int i = 0; i < napps; i++)
			apps[i]->order = INT_MAX;
		/* What is too small to be read goes into one tile. */
		for (int i = 0; i < n; i++) {
			item[i]->order = i;
			if (keep < MAX_TILES - 1 &&
			    item[i]->w / total * map.w * map.h >= 24) {
				value[keep] = item[i]->w;
				item[keep++] = item[i];
			} else {
				others += item[i]->w;
			}
		}
		if (others > 0)
			value[keep++] = others;
		lay_out(item, value, keep, others > 0, total);
		made.r = map;
		made.mem = lens_mem;
		made.live = live;
		made.seq = cur->seq;
		made.at = cur->mono;
	}

	rest = total;
	for (int i = 0; i < ntiles; i++)
		if (tiles[i].app)
			rest -= tiles[i].app->w;
	for (int i = 0; i < ntiles; i++) {
		double v = tiles[i].app ? tiles[i].app->w : dmax(rest, 0);
		draw_tile(&tiles[i], v, v / total);
	}
}

/* ------------------------------------------------------------------- list */

struct column { int x, w, sort; };
static struct column columns[8];
static int ncolumns;

static int heading(int y, int x, int w, int sort, int right, const char *s)
{
	int on = sort == sort_by, n = (int)strlen(s);
	int at = right ? x + w - n - on : x;
	uint32_t fg = on ? T->accent : T->dim;

	if (sort >= 0)
		columns[ncolumns++] = (struct column){ x, w + 1, sort };
	at = put(y, at, C, fg, KEEP, on ? BOLD : 0, s);
	if (on)
		put(y, at, C, fg, KEEP, BOLD, reverse ? "▴" : "▾");
	return x + w + 1;
}

/* Small loads must be visible as well, so the scale is not linear. */
static int spark_level(double v, double max)
{
	for (int i = 1; i <= 8; i++)
		if (v <= max * i * i / 64)
			return i;
	return 8;
}

static void draw_list(int y, int x, int h, int w)
{
	int pid_w = 6, user_w = w >= 62 ? 9 : 0, time_w = w >= 72 ? 6 : 0;
	int spark_w = w >= 84 ? imin((w - 60) / 2, MAX_SPARK) : w >= 56 ? 10 : 0;
	int cx, spark_x, page = h - 1;
	double biggest = 1;
	static float spark[MAX_ROWS][MAX_SPARK];

	for (int i = 0; i < h; i++)
		fill(y + i, x, w, T->bg);
	fill(y, x, w, T->panel);
	list = (struct rect){ x, y + 1, w, page };
	ncolumns = 0;
	if (nrows)
		pid_w = imax(pid_w, snprintf(NULL, 0, "%d",
		             cur->n ? cur->e[cur->n - 1].p->pid : 0));
	cx = x + 2;
	cx = heading(y, cx, pid_w, S_PID, 1, grouped ? "COUNT" : "PID");
	if (user_w)
		cx = heading(y, cx, user_w - 1, S_USER, 0, "USER");
	cx = heading(y, cx, 1, -1, 0, "S");
	cx = heading(y, cx, 6, S_CPU, 1, "CPU%");
	cx = heading(y, cx, 6, S_MEM, 1, "MEM");
	if (time_w)
		cx = heading(y, cx, time_w, S_TIME, 1, "TIME") + 1;
	spark_x = cx;
	if (spark_w)
		cx = heading(y, cx, spark_w, -1, 0, lens_mem ? "MEM TREND" :
		             spark_w >= 11 ? "CPU HISTORY" : "HISTORY");
	heading(y, cx, imax(x + w - cx - 1, 1), S_NAME, 0, "PROGRAM");

	if (has_selection()) {
		if (sel_row < scroll_row)
			scroll_row = sel_row;
		if (sel_row >= scroll_row + page)
			scroll_row = sel_row - page + 1;
	}
	scroll_row = imax(imin(scroll_row, nrows - page), 0);

	for (int i = 0; i < nrows; i++)
		biggest = dmax(biggest, rows[i].rss);
	/* The history of the visible rows, one sample at a time. */
	for (int c = 0; c < spark_w; c++) {
		const struct snap *s = snap_at(cur->seq - (spark_w - 1 - c));
		if (grouped)
			for (int i = 0; i < napps; i++)
				apps[i]->w = 0;
		for (int i = 0; grouped && s && i < s->n; i++)
			s->e[i].p->app->w += value_of(&s->e[i]);
		for (int i = 0; i < page && scroll_row + i < nrows; i++) {
			const struct row *r = &rows[scroll_row + i];
			const struct ent *e;
			spark[i][c] = -1;
			if (!s)
				continue;
			if (grouped)
				spark[i][c] = (float)r->app->w;
			else if ((e = find_ent(s, r->e->p->pid)) && e->p == r->e->p)
				spark[i][c] = (float)value_of(e);
		}
	}

	for (int i = 0; i < page && scroll_row + i < nrows; i++) {
		const struct row *r = &rows[scroll_row + i];
		const struct proc *p = r->e->p;
		int ry = y + 1 + i, sel = has_selection() && is_selected(r);
		int idle = r->cpu < .05, end = x + w, rev = sel ? REV : 0;
		int fresh = !r->ghost && !grouped && p->first > 0 &&
		            cur->seq - p->first < GHOSTS && p->first <= cur->seq;
		uint32_t bg = !sel ? T->bg : depth == 4 ? ansi[4] : T->line;
		uint32_t color, fg, sub;
		double max = lens_mem ? biggest : 100;
		char b[24];
		char state = r->ghost ? 'x' : r->e->state;

		/* Idle programs do not use up the colors. */
		color = idle && !lens_mem && r->app->slot < 0 ? T->faint :
		        app_color(r->app);
		fg = r->ghost ? T->faint : T->text;
		sub = r->ghost ? T->faint : idle ? T->faint : T->dim;
		if (r->ghost)
			color = mix(color, T->bg, .2 * r->ghost + .1);
		fill(ry, x, w, bg);
		if (rev)
			for (int k = x; k < end; k++)
				set(ry, k, ' ', T->text, bg, REV);
		set(ry, x, idle && !sel ? 0x258f : 0x258c, color, bg, 0);
		cx = x + 2;
		snprintf(b, sizeof b, "%d", grouped ? r->count : p->pid);
		put_right(ry, cx + pid_w, fresh ? T->good : sub, KEEP, rev, b);
		cx += pid_w + 1;
		if (user_w) {
			put(ry, cx, cx + user_w - 1, r->ghost ? T->faint : p->uid ?
			    T->dim : T->faint, KEEP, rev | CUT, user_name(p->uid));
			cx += user_w;
		}
		if (r->ghost)
			put(ry, cx, end, T->hot, KEEP, rev, "†");
		else if (fresh)
			put(ry, cx, end, T->good, KEEP, rev | BOLD, "+");
		else
			set(ry, cx, (uint32_t)(unsigned char)state, state == 'R' ?
			    T->good : state == 'D' || state == 'Z' ? T->hot :
			    state == 'T' || state == 't' ? T->warn : T->faint, KEEP, rev);
		cx += 2;
		put_right(ry, cx + 6, r->ghost || idle ? T->faint :
		          heat(dmin(r->cpu / 100, 1)), KEEP,
		          rev | (idle ? 0 : BOLD), fmt_cpu(b, sizeof b, r->cpu));
		cx += 7;
		put_right(ry, cx + 6, r->ghost ? T->faint : r->rss > .1 *
		          (double)cur->mem ? T->warn : r->rss < 10240 ? T->faint :
		          T->text, KEEP, rev, fmt_kb(b, sizeof b, r->rss));
		cx += 7;
		if (time_w) {
			put_right(ry, cx + time_w, sub, KEEP, rev, fmt_span(b, sizeof b,
			          (long long)(r->ticks / (unsigned long long)hz)));
			cx += time_w + 1;
		}
		cx = spark_x;
		for (int c = 0; grouped && !lens_mem && c < spark_w; c++)
			max = dmax(max, spark[i][c]);
		for (int c = 0; c < spark_w; c++) {
			double v = spark[i][c];
			int l;
			if (v < 0)
				continue;
			if (v <= .05) {
				set(ry, cx + c, 0xb7, T->line == bg ? T->faint : T->line,
				    KEEP, rev);
				continue;
			}
			l = spark_level(v, max);
			set(ry, cx + c, 0x2580 + (uint32_t)l,
			    mix(mix(color, T->bg, .45), color, l / 6.0), KEEP, rev);
		}
		if (spark_w)
			cx += spark_w + 1;
		if (tree && !grouped)
			for (int d = 1; d <= r->depth && cx < end - 8; d++) {
				int more = d < 64 && r->bars >> d & 1;
				const char *s = d < r->depth ? more ? "│ " : "  " :
				                r->last ? "└ " : "├ ";
				cx = put(ry, cx, end, T->faint, KEEP, rev, s);
			}
		if (p->kernel && !grouped)
			cx = putf(ry, cx, end, T->faint, KEEP, rev | CUT, "[%s]", p->comm);
		else
			cx = put(ry, cx, end, idle ? fg : color, KEEP, rev | CUT |
			         (idle ? 0 : BOLD), r->app->name);
		if (grouped || p->kernel)
			continue;
		if (strncmp(p->comm, r->app->name, strlen(p->comm)))
			cx = putf(ry, cx, end, T->dim, KEEP, rev, " (%s)", p->comm);
		if (p->cmd && p->cmd[p->args])
			putf(ry, cx, end, sub, KEEP, rev | CUT, "%s", p->cmd + p->args);
	}
	/* The faintest color would be lost on the selected row. */
	for (int i = 0; has_selection() && nrows && i < w; i++) {
		int ry = y + 1 + sel_row - scroll_row;
		if (ry > y && ry < y + h && is_selected(&rows[sel_row]) &&
		    back[ry * C + x + i].fg == T->faint)
			back[ry * C + x + i].fg = T->dim;
	}
	if (!nrows)
		put(y + 1 + page / 2, x + 2, x + w, T->dim, KEEP, 0,
		    *filter ? "Nothing matches the filter" : "No processes");
}

/* ---------------------------------------------------------------- details */

static int field(int y, int x, int end, const char *key, uint32_t fg,
                 const char *value)
{
	put(y, x, end, T->dim, KEEP, 0, key);
	put(y, x + 9, end, fg, KEEP, CUT, value);
	return y + 1;
}

static void read_link(const char *what, int pid, char *b, size_t size)
{
	char path[48], raw[512];
	ssize_t n;
	snprintf(path, sizeof path, "/proc/%d/%s", pid, what);
	n = readlink(path, raw, sizeof raw - 1);
	raw[n > 0 ? n : 0] = 0;
	clean(b, size, n > 0 ? raw : n < 0 && errno == EACCES ?
	      "not permitted" : "-");
}

/* The last samples of one process as an area. */
static void draw_graph(int y, int x, int h, int w, int mem,
                       const struct proc *p)
{
	double max = 0;
	uint32_t color = app_color(p->app);
	char b[24];

	for (int c = 0; c < w; c++) {
		const struct snap *s = snap_at(cur->seq - (w - 1 - c));
		const struct ent *e = s ? find_ent(s, p->pid) : NULL;
		if (e && e->p == p)
			max = dmax(max, mem ? (double)e->rss : (double)e->cpu);
	}
	if (!mem) {
		static const double steps[] = { 5, 10, 25, 50, 100 };
		double top = 0;
		for (int i = 0; i < 5 && top < max; i++)
			top = steps[i];
		while (top < max)
			top += 100;
		max = dmax(top, 5);
	} else {
		max = dmax(max * 1.1, 1);
	}
	put(y, x, x + w, T->dim, KEEP, 0, mem ? "memory" : "processor");
	if (mem)
		fmt_kb(b, sizeof b, max);
	else
		strcat((char *)fmt_cpu(b, sizeof b - 1, max), "%");
	put_right(y, x + w, T->faint, KEEP, 0, b);
	for (int c = 0; c < w; c++) {
		const struct snap *s = snap_at(cur->seq - (w - 1 - c));
		const struct ent *e = s ? find_ent(s, p->pid) : NULL;
		int v = 0;
		if (e && e->p == p) {
			v = (int)((mem ? (double)e->rss : (double)e->cpu) / max * h * 8 + .5);
			if (!v && (mem || e->cpu > 0))
				v = 1;
		}
		for (int r = 0; r < h; r++) {
			int l = imin(imax(v - 8 * r, 0), 8);
			set(y + h - r, x + c, l ? 0x2580 + (uint32_t)l : ' ',
			    mix(mix(color, T->bg, .5), color, (r + 1.0) / h),
			    T->panel, 0);
		}
	}
}

static void draw_details(int y, int x, int h, int w)
{
	const struct ent *e = NULL;
	const struct proc *p = NULL;
	const struct snap *s = cur, *now = snap_at(next_seq - 1);
	char b[600], a[32], c[32];
	int end = x + w - 1, bottom = y + h, alive;
	struct tm tm;
	time_t t;

	for (int r = 0; r < h; r++)
		fill(y + r, x, w, T->panel);
	map = (struct rect){ 0, 0, 0, 0 };
	/* An exited process is shown as it was last seen. */
	for (long q = cur->seq; q >= oldest() && !p; q--) {
		s = snap_at(q);
		e = find_ent(s, sel_pid);
		if (e && e->p->start == sel_start)
			p = e->p;
	}
	x += 2;
	if (!p) {
		put(y + 1, x, end, T->dim, KEEP, 0, "This process is not known yet");
		return;
	}
	alive = p->last == now->seq;
	put(y, x, end, app_color(p->app), KEEP, BOLD, "■");
	put(y, x + 2, end - 12, T->bright, KEEP, BOLD | CUT, p->app->name);
	snprintf(b, sizeof b, alive ? "pid %d" : "† pid %d", p->pid);
	put_right(y, end, alive ? T->dim : T->hot, KEEP, 0, b);
	y += 2;

	{
		static const struct { char c; const char *s; } states[] = {
			{ 'R', "running" }, { 'S', "sleeping" },
			{ 'D', "waiting for a device" }, { 'Z', "zombie" },
			{ 'T', "stopped" }, { 't', "being traced" },
			{ 'I', "idle" }, { 0, NULL }
		};
		const char *name = "unknown";
		for (int i = 0; states[i].c; i++)
			if (states[i].c == e->state)
				name = states[i].s;
		snprintf(b, sizeof b, "%s, nice %d, %d thread%s",
		         alive ? name : "exited", e->nice, e->threads,
		         e->threads == 1 ? "" : "s");
		y = field(y, x, end, "state", alive ? T->text : T->hot, b);
	}
	y = field(y, x, end, "user", T->text, user_name(p->uid));
	t = (time_t)((now->wall - now->mono) / 1000 +
	             (long long)(p->start / (unsigned long long)hz));
	localtime_r(&t, &tm);
	strftime(a, sizeof a, "%Y-%m-%d %H:%M:%S", &tm);
	snprintf(b, sizeof b, "%s, %s ago", a, fmt_span(c, sizeof c,
	         imax((int)(s->mono / 1000 - (long long)(p->start /
	         (unsigned long long)hz)), 0)));
	y = field(y, x, end, "started", T->text, b);
	snprintf(b, sizeof b, "%s of processor time", fmt_span(a, sizeof a,
	         e->ticks / hz));
	y = field(y, x, end, "used", T->text, b);

	{ /* Who started it, the oldest first. */
		int chain[12], n = 0, pid = e->ppid;
		size_t len = 0;
		const struct ent *up;
		while (pid && n < 12 && (up = find_ent(s, pid))) {
			chain[n++] = pid;
			pid = up->ppid;
		}
		b[0] = 0;
		while (n-- && len < sizeof b - 60)
			len += (size_t)snprintf(b + len, sizeof b - len, "%s%s",
			       len ? " › " : "", find_ent(s, chain[n])->p->app->name);
		y = field(y, x, end, "parents", T->text, *b ? b : "none");
	}
	if (alive && !p->kernel) {
		char path[48], buf[1024];
		unsigned long long rd, wr;
		const char *q;
		read_link("exe", p->pid, b, sizeof b);
		y = field(y, x, end, "file", T->text, b);
		read_link("cwd", p->pid, b, sizeof b);
		y = field(y, x, end, "folder", T->text, b);
		snprintf(path, sizeof path, "/proc/%d/io", p->pid);
		if (read_at(AT_FDCWD, path, buf, sizeof buf) > 0 &&
		    (q = strstr(buf, "\nread_bytes: ")) &&
		    sscanf(q, " read_bytes: %llu write_bytes: %llu", &rd, &wr) == 2) {
			snprintf(b, sizeof b, "%s read, %s written",
			         fmt_kb(a, sizeof a, (double)rd / 1024),
			         fmt_kb(c, sizeof c, (double)wr / 1024));
			y = field(y, x, end, "disk", T->text, b);
		}
	}
	y++;
	if (p->cmd && *p->cmd) { /* wrapped, but the graphs need room as well */
		const char *q = p->cmd;
		int lines = imin(imax(bottom - y - 9, 1), 6);
		for (int i = 0; i < lines && *q && y < bottom; i++, y++) {
			char piece[600];
			size_t n = 0;
			int width = 0;
			while (*q && n + 5 < sizeof piece) {
				const char *next = q;
				uint32_t ch = decode(&next);
				int cw = ch < 128 ? 1 : imax(wcwidth((wchar_t)ch), 0);
				if (width + cw > end - x)
					break;
				width += cw;
				memcpy(piece + n, q, (size_t)(next - q));
				n += (size_t)(next - q);
				q = next;
			}
			if (!n)
				break;
			piece[n] = 0;
			put(y, x, end, T->text, KEEP, 0, piece);
			if (i == lines - 1 && *q)
				set(y, end - 1, 0x2026, T->dim, KEEP, 0);
		}
		y++;
	}
	h = (bottom - y - 3) / 2;
	h = imin(h, 8);
	if (h >= 1) {
		draw_graph(y, x, h, end - x, 0, p);
		draw_graph(y + h + 2, x, h, end - x, 1, p);
	} else if (bottom - y >= 3) {
		draw_graph(y, x, bottom - y - 1, end - x, lens_mem, p);
	}
}

/* ----------------------------------------------------------- footer, help */

static int hint(int x, const char *key, const char *what)
{
	int w = text_width(key) + text_width(what) + 4;
	if (x + w > C)
		return C;
	x = put(R - 1, x, C, T->accent, KEEP, BOLD, key);
	return put(R - 1, x + 1, C, bar_text(), KEEP, 0, what) + 2;
}

static void draw_footer(void)
{
	int x = 1, y = R - 1;

	fill(y, 0, C, bar_color());
	if (mode == M_FILTER) {
		x = put(y, x, C, T->accent, KEEP, BOLD, "Filter ");
		x = put(y, x, C - 2, T->bright, KEEP, 0, filter);
		set(y, x, ' ', T->bg, T->accent, REV);
		put(y, x + 3, C, bar_text(), KEEP, 0, "Enter keep  Esc clear");
		return;
	}
	if (mode == M_NICE) {
		x = putf(y, x, C, T->accent, KEEP, BOLD, "Nice value for %s ",
		         target_name);
		x = put(y, x, C - 2, T->bright, KEEP, 0, input);
		set(y, x, ' ', T->bg, T->accent, REV);
		put(y, x + 3, C, bar_text(), KEEP, 0,
		    "-20 first … 19 last   Enter set  Esc cancel");
		return;
	}
	if (mode == M_SIGNAL) {
		x = putf(y, x, C, T->hot, KEEP, BOLD, "Signal %s ", target_name) + 1;
		for (int i = 0; i < NSIGS; i++) {
			int on = i == signal_no;
			x = putf(y, x, C, on ? T->bg : bar_text(), on ? T->hot : KEEP,
			         on ? BOLD | REV : 0, " %s ", sigs[i].name);
		}
		putf(y, x + 1, C, bar_text(), KEEP, 0, "%s   Enter send  Esc cancel",
		     sigs[signal_no].what);
		return;
	}
	if (mode == M_THEME) {
		char name[80];
		x = put(y, x, C, T->accent, KEEP, BOLD, "Theme ");
		x = put(y, x, C, T->bright, KEEP, BOLD, dk_choice_name(theme_pick, name, sizeof name));
		x = putf(y, x + 1, C, bar_text(), KEEP, 0, "%d/%d", theme_pick + 2,
		         dk_theme_count() + 1) + 2;
		x = hint(x, "↑↓", "next");
		x = hint(x, "Enter", theme_pick < 0 ? "keep" : "only here");
		if (theme_pick >= 0)
			x = hint(x, "s", "for all");
		hint(x, "Esc", "cancel");
		return;
	}
	if (*notice) {
		put(y, x, C, T->warn, KEEP, BOLD, notice);
		return;
	}
	if (pin >= 0) {
		x = hint(x, "Esc", "back to live");
		x = hint(x, "←→", "one step");
		x = hint(x, "[ ]", "ten steps");
		x = hint(x, "x", "busiest moment");
	} else {
		x = hint(x, "↑↓", "select");
		x = hint(x, "←→", "rewind");
	}
	x = hint(x, "Enter", "details");
	x = hint(x, "/", *filter ? filter : "filter");
	x = hint(x, "k", "signal");
	x = hint(x, "v", lens_mem ? "processor" : "memory");
	x = hint(x, "g", grouped ? "processes" : "programs");
	x = hint(x, "f", tree ? "list" : "tree");
	x = hint(x, "t", "theme");
	x = hint(x, "Tab", "layout");
	x = hint(x, "?", "help");
	hint(x, "q", "quit");
}

static void draw_help(void)
{
	static const char *const text[][2] = {
		{ "↑ ↓ PgUp PgDn", "select; the program is highlighted" },
		{ "← →", "rewind one sample, or go forward" },
		{ "[ ]", "ten samples at a time" },
		{ "x", "go to the busiest moment remembered" },
		{ "Space", "freeze the view, or return to live" },
		{ "Enter", "details of the process" },
		{ "Esc", "step back, in the end to live" },
		{ "v", "processor or memory" },
		{ "g  f", "one row per program, process tree" },
		{ "Tab", "list and map, only list, only map" },
		{ "/", "filter by name, command, user or pid" },
		{ "P M T N U I", "sort by CPU, memory, time, pid, user, name" },
		{ "R", "reverse the order" },
		{ "k", "send a signal" },
		{ "n", "change the nice value" },
		{ "w", "100 % is one core, or the whole machine" },
		{ "K", "show or hide kernel threads" },
		{ "+ -", "sample more or less often" },
		{ "t", "choose a color theme" },
		{ "q", "quit" },
		{ "", "" },
		{ "Mouse", "click the river, a tile, a row or a heading" },
		{ "+  †", "just started, just exited" },
	};
	int n = (int)(sizeof text / sizeof *text), w = imin(64, C), h = n + 4;
	int x = (C - w) / 2, y = imax((R - h) / 2, 0);

	h = imin(h, R);
	for (int i = 0; i < h; i++)
		fill(y + i, x, w, T->panel);
	put(y, x + 3, x + w, T->bright, KEEP, BOLD, "dctop " VERSION);
	put_right(y, x + w - 3, T->dim, KEEP, 0, T->name);
	for (int i = 0; i < n && i + 2 < h; i++) {
		put(y + 2 + i, x + 3, x + 18, T->accent, KEEP, BOLD, text[i][0]);
		put(y + 2 + i, x + 18, x + w - 1, T->text, KEEP, 0, text[i][1]);
	}
}

static int side_by_side(void) { return C >= 104; }

static void render(void)
{
	int y = 2, rh, body, side = details || layout != L_LIST;

	if (resized)
		resize();
	cur = shown();
	for (int i = 0; i < R * C; i++)
		back[i] = (struct cell){ ' ', T->text, T->bg, 0 };
	river = list = map = (struct rect){ 0, 0, 0, 0 };
	ncolumns = 0;
	build_rows();
	if (R < 10 || C < 40) {
		put(0, 0, C, T->text, KEEP, 0, "dctop needs 40x10");
		present();
		return;
	}
	draw_title();
	draw_gauges();
	rh = imin(imax((R - 4) * 3 / 10, 5), 18);
	rh += rh & 1; /* the middle line is drawn between two rows */
	if (R < 16)
		rh = 0;
	if (rh && R >= 28)
		rule(y++, 0);
	if (rh)
		draw_river(y, rh);
	y += rh;
	body = R - 1 - y;
	if (details && !has_selection())
		details = 0;
	if (layout == L_MAP && !details) {
		draw_map(y, 0, body, C);
	} else if (side && side_by_side()) {
		int lw = C * 58 / 100;
		draw_list(y, 0, body, lw);
		if (details)
			draw_details(y, lw + 1, body, C - lw - 1);
		else
			draw_map(y, lw + 1, body, C);
		if (rh && back[(y - 1) * C + lw].ch == 0x2500) /* not over a time */
			set(y - 1, lw, 0x252c, rule_color(), KEEP, 0);
		for (int i = 0; i < body; i++)
			set(y + i, lw, 0x2502, rule_color(), T->bg, 0);
	} else if (details) {
		draw_details(y, 0, body, C);
	} else {
		draw_list(y, 0, body, C);
	}
	draw_footer();
	if (mode == M_HELP)
		draw_help();
	present();
}

/* ---------------------------------------------------------------- actions */

static void go_to(long seq)
{
	long newest = next_seq - 1;
	if (seq >= newest) {
		pin = -1;
		return;
	}
	pin = seq < oldest() ? oldest() : seq;
}

static void go_to_peak(void)
{
	long best = next_seq - 1;
	double most = -1;
	for (long q = oldest(); q < next_seq; q++) {
		const struct snap *s = snap_at(q);
		double v = lens_mem ? (double)s->used : s->cpu;
		if (v > most) {
			most = v;
			best = q;
		}
	}
	pin = best; /* stay there even if it is the newest */
}

/* Remember now what was chosen: the list may change before Enter. */
static int choose_targets(void)
{
	const struct snap *now = snap_at(next_seq - 1);

	ntargets = 0;
	if (!has_selection()) {
		say("Select a process first with the arrow keys");
		return 0;
	}
	targets = grow(targets, (size_t)now->n + 1, sizeof *targets);
	for (int i = 0; i < now->n; i++) {
		const struct proc *p = now->e[i].p;
		if (grouped ? p->app == sel_app && p->pid != getpid() &&
		              matches(&now->e[i])
		            : p->pid == sel_pid && p->start == sel_start)
			targets[ntargets++] = (struct target){ p->pid, p->start };
	}
	if (!ntargets) {
		say("It is not running any more");
		return 0;
	}
	if (grouped)
		snprintf(target_name, sizeof target_name, "%s (%d process%s)",
		         sel_app->name, ntargets, ntargets == 1 ? "" : "es");
	else
		snprintf(target_name, sizeof target_name, "%s (%d)",
		         find_ent(now, sel_pid)->p->app->name, sel_pid);
	return 1;
}

static int same_process(const struct target *t)
{
	struct stat_line st;
	int fd = open("/proc", O_RDONLY | O_DIRECTORY | O_CLOEXEC), ok;
	ok = fd >= 0 && read_stat(fd, t->pid, &st) && st.start == t->start;
	if (fd >= 0)
		close(fd);
	return ok;
}

/* The pid may belong to another process by now, never hit that one. */
static int send_signal(const struct target *t, int sig)
{
	int r = -1;
#if defined SYS_pidfd_open && defined SYS_pidfd_send_signal
	int fd = (int)syscall(SYS_pidfd_open, t->pid, 0);
	if (fd >= 0) {
		if (same_process(t))
			r = (int)syscall(SYS_pidfd_send_signal, fd, sig, NULL, 0);
		else
			errno = ESRCH;
		if (r < 0) {
			int e = errno;
			close(fd);
			errno = e;
		} else {
			close(fd);
		}
		return r;
	}
	if (errno != ENOSYS && errno != EPERM)
		return -1;
#endif
	if (!same_process(t)) {
		errno = ESRCH;
		return -1;
	}
	return kill(t->pid, sig);
}

static void apply(int nice_value, int is_nice)
{
	int done = 0, error = 0;

	for (int i = 0; i < ntargets; i++) {
		int r;
		if (is_nice) {
			r = -1;
			errno = ESRCH;
			if (same_process(&targets[i]))
				r = setpriority(PRIO_PROCESS, (id_t)targets[i].pid,
				                nice_value);
		} else {
			r = send_signal(&targets[i], sigs[signal_no].no);
		}
		if (r)
			error = errno;
		else
			done++;
	}
	if (!done)
		say("%s: %s", target_name, error == ESRCH ? "already exited" :
		    error == EPERM || error == EACCES ? "not permitted, try sudo" :
		    strerror(error));
	else if (is_nice)
		say("%s has the nice value %d now", target_name, nice_value);
	else if (error)
		say("%s sent to %d of %d processes", sigs[signal_no].name, done,
		    ntargets);
	else
		say("%s sent to %s", sigs[signal_no].name, target_name);
}

/* A tile was clicked: select its program or the busiest process in it. */
static void select_app(struct app *a)
{
	int best = -1;
	for (int i = 0; i < nrows; i++)
		if (rows[i].app == a && !rows[i].ghost && (best < 0 ||
		    (lens_mem ? rows[i].rss > rows[best].rss
		              : rows[i].cpu > rows[best].cpu)))
			best = i;
	if (best >= 0)
		select_row(best);
	else
		say("%s is not in the list", a->name);
}

static void set_sort(int s)
{
	reverse = s == sort_by ? !reverse : 0;
	sort_by = s;
	tree = 0;
}

/* ------------------------------------------------------------------ input */

enum {
	K_UP = 256, K_DOWN, K_LEFT, K_RIGHT, K_PGUP, K_PGDN, K_HOME, K_END,
	K_ESC, K_IGNORE
};

static int inside(const struct rect *r, int x, int y)
{
	return x >= r->x && x < r->x + r->w && y >= r->y && y < r->y + r->h;
}

static void on_mouse(int b, int x, int y, int press)
{
	if (!press || mode == M_SIGNAL || mode == M_NICE || mode == M_THEME)
		return;
	if (mode == M_HELP) {
		mode = M_NONE;
		return;
	}
	if (b == 64 || b == 65) {
		int d = b == 64 ? -3 : 3;
		if (inside(&river, x, y))
			go_to(cur->seq + d);
		else if (has_selection())
			select_row(sel_row + d);
		else
			scroll_row = imax(scroll_row + d, 0);
		return;
	}
	if (b != 0)
		return;
	if (inside(&river, x, y)) {
		long q = river_first + (x - river.x);
		if (snap_at(q))
			go_to(q);
		return;
	}
	if (inside(&list, x, y)) {
		int i = scroll_row + y - list.y;
		if (i >= nrows)
			return;
		if (has_selection() && is_selected(&rows[i]) && !grouped)
			details = !details;
		else
			select_row(i);
		return;
	}
	if (list.h && y == list.y - 1)
		for (int i = 0; i < ncolumns; i++)
			if (x >= columns[i].x && x < columns[i].x + columns[i].w) {
				set_sort(columns[i].sort);
				return;
			}
	for (int i = 0; map.h && i < ntiles; i++) {
		struct rect r = { tiles[i].x, tiles[i].y, tiles[i].w, tiles[i].h };
		if (tiles[i].app && inside(&r, x, y)) {
			if (tiles[i].app == spotlight())
				unselect();
			else
				select_app(tiles[i].app);
			return;
		}
	}
}

static void edit(char *s, size_t size, int k, const char *allowed)
{
	size_t n = strlen(s);
	if ((k == 127 || k == 8) && n) {
		do
			s[--n] = 0;
		while (n && ((unsigned char)s[n - 1] & 0xc0) == 0x80 &&
		       (unsigned char)s[n - 1] >= 0x80);
		if (n && (unsigned char)s[n - 1] >= 0xc0)
			s[n - 1] = 0;
	} else if (k == 21) {
		*s = 0;
	} else if (k >= 32 && k < 256 && k != 127 && n + 1 < size &&
	           (!allowed || strchr(allowed, k))) {
		s[n] = (char)k;
		s[n + 1] = 0;
	}
}

static void on_key(int k)
{
	int page = imax(list.h - 1, 1);

	if (k == K_IGNORE)
		return;
	*notice = 0;
	switch (mode) {
	case M_HELP:
		mode = M_NONE;
		return;
	case M_FILTER:
		if (k == K_ESC)
			*filter = 0;
		if (k == K_ESC || k == '\r' || k == '\n')
			mode = M_NONE;
		else
			edit(filter, sizeof filter, k, NULL);
		scroll_row = 0;
		return;
	case M_NICE:
		if (k == '\r' || k == '\n') {
			char *end;
			long v = strtol(input, &end, 10);
			if (!*input || *end || v < -20 || v > 19)
				say("The nice value is a number from -20 to 19");
			else
				apply((int)v, 1);
			mode = M_NONE;
		} else if (k == K_ESC) {
			mode = M_NONE;
		} else {
			edit(input, 4, k, "-0123456789");
		}
		return;
	case M_THEME:
		if (k == K_DOWN || k == K_RIGHT || k == 'j' || k == 't') {
			use_theme(dk_choice_next(theme_pick, 1));
		} else if (k == K_UP || k == K_LEFT || k == 'k' || k == 'T') {
			use_theme(dk_choice_next(theme_pick, -1));
		} else if (k == '\r' || k == '\n' || k == 's') {
			char how[80], name[80];
			int now = dk_choice_save(own_config, theme_pick, k == 's', how, sizeof how);
			if (now != DK_NO_THEME)
				use_theme(now);
			say("Theme %s, %s", dk_choice_name(theme_pick, name, sizeof name), how);
			mode = M_NONE;
		} else if (k == K_ESC || k == 'q') {
			use_theme(pick_was);
			mode = M_NONE;
		}
		return;
	case M_SIGNAL:
		if (k == K_LEFT || k == K_RIGHT || k == '\t')
			signal_no = (signal_no + (k == K_LEFT ? NSIGS - 1 : 1)) % NSIGS;
		else if (k == '\r' || k == '\n')
			apply(0, 0);
		if (k == '\r' || k == '\n' || k == K_ESC || k == 'q')
			mode = M_NONE;
		return;
	}
	switch (k) {
	case 'q': quit = 1; break;
	case K_UP: select_row(has_selection() ? sel_row - 1 : scroll_row); break;
	case K_DOWN: select_row(has_selection() ? sel_row + 1 : scroll_row); break;
	case K_PGUP: select_row(sel_row - page); break;
	case K_PGDN: select_row(sel_row + page); break;
	case K_HOME: select_row(0); break;
	case K_END: select_row(nrows - 1); break;
	case K_LEFT: go_to(cur->seq - 1); break;
	case K_RIGHT: go_to(cur->seq + 1); break;
	case '[': go_to(cur->seq - 10); break;
	case ']': go_to(cur->seq + 10); break;
	case 'x': go_to_peak(); break;
	case ' ': pin = pin < 0 ? next_seq - 1 : -1; break;
	case '\r': case '\n':
		if (!has_selection())
			select_row(scroll_row);
		if (grouped && sel_app && nrows) {
			/* Look inside the program. */
			snprintf(filter, sizeof filter, "%s", sel_app->name);
			grouped = 0;
			sel_pid = 0;
			scroll_row = 0;
		} else if (has_selection()) {
			details = !details;
		}
		break;
	case K_ESC:
		if (details)
			details = 0;
		else if (*filter)
			*filter = 0;
		else if (has_selection())
			unselect();
		else
			pin = -1;
		break;
	case 'v':
		lens_mem = !lens_mem;
		if (sort_by == S_CPU || sort_by == S_MEM)
			sort_by = lens_mem ? S_MEM : S_CPU;
		break;
	case 'g':
		grouped = !grouped;
		details = 0;
		scroll_row = 0;
		if (!grouped)
			sel_pid = 0;
		break;
	case 'f':
		tree = !tree;
		if (tree)
			grouped = 0;
		break;
	case '\t':
		if (side_by_side())
			layout = (layout + 1) % NLAYOUTS;
		else
			layout = layout == L_MAP ? L_BOTH : L_MAP;
		break;
	case '/': mode = M_FILTER; break;
	case 'P': set_sort(S_CPU); break;
	case 'M': set_sort(S_MEM); break;
	case 'T': set_sort(S_TIME); break;
	case 'N': set_sort(S_PID); break;
	case 'U': set_sort(S_USER); break;
	case 'I': set_sort(S_NAME); break;
	case 'R': reverse = !reverse; break;
	case 'k':
		if (choose_targets()) {
			signal_no = 0;
			mode = M_SIGNAL;
		}
		break;
	case 'n':
		if (choose_targets()) {
			*input = 0;
			mode = M_NICE;
		}
		break;
	case 'w':
		whole = !whole;
		say(whole ? "100 %% is the whole machine" : "100 %% is one core");
		break;
	case 'K': show_kernel = !show_kernel; break;
	case 't':
		if (!depth) {
			say("Colors are off");
			break;
		}
		pick_was = theme_pick;
		use_theme(theme_pick); /* the shared one may have changed */
		mode = M_THEME;
		break;
	case '+': case '-': {
		static const int steps[] = { 250, 500, 1000, 2000, 3000, 5000, 10000 };
		int i = 0;
		while (i < 6 && steps[i] < interval)
			i++;
		if (k == '+' && i > 0)
			i--;
		else if (k == '-' && i < 6 && steps[i] == interval)
			i++;
		interval = steps[i];
		say("A sample every %g s", interval / 1000.0);
		break;
	}
	case '?': case 'h': mode = M_HELP; break;
	}
}

/* Take one key from the buffer. Returns its length, 0 = incomplete. */
static int parse_key(const char *b, int n, int *key)
{
	int i = 2, num = 0, m[3], len = 0;

	*key = (unsigned char)b[0];
	if (b[0] != 27)
		return 1;
	*key = K_ESC;
	if (n == 1)
		return 0;
	if (b[1] != '[' && b[1] != 'O')
		return 1;
	while (i < n && ((b[i] >= '0' && b[i] <= '?')))
		i++;
	if (i >= n)
		return 0;
	*key = K_IGNORE;
	num = atoi(b + 2);
	switch (b[i]) {
	case 'A': *key = K_UP; break;
	case 'B': *key = K_DOWN; break;
	case 'C': *key = strchr(b + 2, ';') && i > 3 ? ']' : K_RIGHT; break;
	case 'D': *key = strchr(b + 2, ';') && i > 3 ? '[' : K_LEFT; break;
	case 'H': *key = K_HOME; break;
	case 'F': *key = K_END; break;
	case 'P': *key = '?'; break; /* F1 */
	case '~':
		*key = num == 11 ? '?' : num == 5 ? K_PGUP : num == 6 ? K_PGDN : num == 1 || num == 7 ?
		       K_HOME : num == 4 || num == 8 ? K_END : K_IGNORE;
		break;
	case 'M': case 'm':
		if (b[2] == '<' && sscanf(b + 3, "%d;%d;%d%n", m, m + 1, m + 2,
		                          &len) == 3)
			on_mouse(m[0], m[1] - 1, m[2] - 1, b[i] == 'M');
		break;
	}
	return i + 1;
}

static void read_keys(void)
{
	static char b[1024];
	int n = 0;

	for (;;) {
		struct pollfd p = { STDIN_FILENO, POLLIN, 0 };
		ssize_t r = read(STDIN_FILENO, b + n, sizeof b - 1 - (size_t)n);
		int at = 0, key, len;

		if (r <= 0) {
			/* Readable but nothing to read: the terminal is gone. */
			if (!r || (errno != EINTR && errno != EAGAIN))
				quit = 1;
			return;
		}
		n += (int)r;
		b[n] = 0;
		while (at < n && (len = parse_key(b + at, n - at, &key))) {
			on_key(key);
			at += len;
			cur = shown();
			build_rows(); /* the next key may refer to the new rows */
		}
		memmove(b, b + at, (size_t)(n - at));
		n -= at;
		if (!n)
			return;
		/* A lone Esc, or the rest of a sequence is still on its way. */
		if (poll(&p, 1, 30) <= 0) {
			if (n == 1)
				on_key(K_ESC);
			return;
		}
	}
}

/* ------------------------------------------------------------------- main */

static void on_signal(int sig)
{
	if (sig == SIGWINCH)
		resized = 1;
	else if (sig == SIGTSTP)
		suspend = 1;
	else
		quit = 1;
}

static void on_crash(int sig)
{
	tui_leave();
	signal(sig, SIG_DFL);
	raise(sig);
}

static void setup_signals(void)
{
	static const int handled[] = {
		SIGWINCH, SIGTSTP, SIGINT, SIGTERM, SIGHUP, SIGQUIT
	};
	static const int crash[] = { SIGSEGV, SIGBUS, SIGABRT, SIGFPE };
	struct sigaction sa;
	sigset_t block;

	memset(&sa, 0, sizeof sa);
	sigemptyset(&sa.sa_mask);
	sigemptyset(&block);
	sa.sa_handler = on_signal;
	for (size_t i = 0; i < sizeof handled / sizeof *handled; i++) {
		sigaction(handled[i], &sa, NULL);
		sigaddset(&block, handled[i]);
	}
	sa.sa_handler = on_crash;
	for (size_t i = 0; i < sizeof crash / sizeof *crash; i++)
		sigaction(crash[i], &sa, NULL);
	signal(SIGPIPE, SIG_IGN);
	/* They are delivered only while ppoll() sleeps, so none is missed. */
	sigprocmask(SIG_BLOCK, &block, &wait_mask);
	for (size_t i = 0; i < sizeof handled / sizeof *handled; i++)
		sigdelset(&wait_mask, handled[i]);
}

static void do_suspend(void)
{
	suspend = 0;
	tui_leave();
	raise(SIGSTOP);
	tui_enter();
}

static void pause_ms(int64_t ms)
{
	struct timespec ts = { ms / 1000, ms % 1000 * 1000000 };
	while (nanosleep(&ts, &ts) && errno == EINTR)
		;
}

static void run(void)
{
	int64_t due;

	setup_signals();
	tui_enter();
	take_sample();
	pause_ms(200); /* the first numbers soon, not after a whole interval */
	take_sample();
	due = clock_ms(CLOCK_MONOTONIC) + interval;
	render();
	while (!quit) {
		struct pollfd p = { STDIN_FILENO, POLLIN, 0 };
		int64_t now = clock_ms(CLOCK_MONOTONIC), wake = due;
		struct timespec ts;
		int r, shares = theme_pick == DK_SHARED && mode != M_THEME, fresh;

		if (*notice && notice_until < wake)
			wake = notice_until;
		if (shares && now + 500 < wake)
			wake = now + 500;
		wake = wake > now ? wake - now : 0;
		ts.tv_sec = wake / 1000;
		ts.tv_nsec = wake % 1000 * 1000000;
		r = ppoll(&p, 1, &ts, &wait_mask);
		if (quit)
			break;
		if (suspend)
			do_suspend();
		/* Another dc program may have saved a theme for all. */
		fresh = shares && dk_changed();
		if (fresh)
			use_theme(theme_pick);
		now = clock_ms(CLOCK_MONOTONIC);
		if (!r && !fresh && now < due && (!*notice || now < notice_until))
			continue;
		if (r > 0) {
			int before = interval;
			if (p.revents & (POLLERR | POLLNVAL))
				break;
			cur = shown();
			build_rows();
			read_keys();
			if (interval != before)
				due = clock_ms(CLOCK_MONOTONIC) + interval;
		}
		now = clock_ms(CLOCK_MONOTONIC);
		if (*notice && now >= notice_until)
			*notice = 0;
		if (now >= due) {
			take_sample();
			due += interval;
			if (due <= now) /* the machine slept or is very busy */
				due = now + interval;
		}
		if (!quit)
			render();
	}
	tui_leave();
}

/* One plain table for scripts and pipes. */
static void run_once(int limit)
{
	char a[16], b[16], c[16], line[2 * MAX_CMD + 200];

	take_sample();
	pause_ms(interval);
	take_sample();
	cur = shown();
	build_rows();
	printf("%s  up %s  load %.2f %.2f %.2f  %d processes\n", hostname,
	       fmt_span(a, sizeof a, cur->mono / 1000), cur->load[0],
	       cur->load[1], cur->load[2], cur->n);
	printf("CPU %.1f%% of %d core%s  memory %s of %s  swap %s\n\n",
	       cur->cpu / ncpu, ncpu, ncpu == 1 ? "" : "s",
	       fmt_kb(a, sizeof a, (double)cur->used),
	       fmt_kb(b, sizeof b, (double)cur->mem),
	       fmt_kb(c, sizeof c, (double)cur->swapped));
	printf("%7s %-10s %c %6s %6s %6s  %s\n", grouped ? "COUNT" : "PID",
	       "USER", 'S', "CPU%", "MEM", "TIME", "PROGRAM");
	for (int i = 0, n = 0; i < nrows && n < limit; i++) {
		const struct row *r = &rows[i];
		const struct proc *p = r->e->p;
		if (r->ghost)
			continue;
		n++;
		snprintf(line, sizeof line, p->kernel && !grouped ? "[%s]" : "%s%s",
		         p->kernel && !grouped ? p->comm : r->app->name,
		         !grouped && p->cmd ? p->cmd + p->args : "");
		printf("%7d %-10.10s %c %6s %6s %6s  %s\n",
		       grouped ? r->count : p->pid, user_name(p->uid), r->e->state,
		       fmt_cpu(a, sizeof a, r->cpu), fmt_kb(b, sizeof b, r->rss),
		       fmt_span(c, sizeof c, (long long)(r->ticks /
		                (unsigned long long)hz)), line);
	}
}

static void usage(FILE *f)
{
	fputs(
"Usage: dctop [options]\n"
"A colorful process viewer that remembers: rewind to see what was busy.\n\n"
"  -d, --delay SEC       seconds between samples, 0.1-60 (default 1)\n"
"  -s, --sort KEY        cpu, mem, pid, time, user or name\n"
"  -f, --filter TEXT     show only matching processes\n"
"  -u, --user NAME       show only processes of this user\n"
"  -m, --memory          begin with memory instead of the processor\n"
"  -g, --group           one row per program\n"
"  -T, --tree            process tree\n"
"  -w, --whole           100 % is the whole machine, not one core\n"
"  -t, --theme NAME      shared, or default, midnight, nord, gruvbox, dracula, solarized,\n"
"                        ember, green, amber, contrast, colorblind, mono,\n"
"                        terminal, aurora, forest, candy, lagoon, neon, fjord,\n"
"                        harvest, tokyo-night, catppuccin, rose-pine, slate,\n"
"                        teletext, or the light paper, snow\n"
"  -1, --once            print a table and exit; default without a terminal\n"
"  -n, --lines N         rows in that table (default 20)\n"
"      --colors N        0, 16, 256 or 24bit; normally detected\n"
"      --ascii           draw without Unicode\n"
"      --unicode         draw with Unicode whatever the locale\n"
"      --no-mouse        leave the mouse to the terminal\n"
"  -h, --help            show this help\n"
"  -V, --version         show the version\n\n"
"Press ? in the program for the keys. NO_COLOR is honored.\n"
"The theme is the one that the dc programs share, in ~/.config/dc/config. One\n"
"for dctop only is kept in ~/.config/dctop/config. The key t changes both.\n", f);
}

static void bad(const char *what, const char *value)
{
	fprintf(stderr, "dctop: %s: %s\nTry 'dctop --help'.\n", what, value);
	exit(2);
}

static double number(const char *s, double lo, double hi, const char *what)
{
	char *end;
	double v = strtod(s, &end);
	if (end == s || *end || !(v >= lo && v <= hi))
		bad(what, s);
	return v;
}

/*
 * tmux takes all colors, but converts them to what it believes the terminal
 * outside can show, and that looks bad if we do not know about it. TERM and
 * COLORTERM say nothing here, so look at the codes that tmux is going to send:
 * setrgbf is missing without 24-bit colors, and setaf tells about 256 colors.
 */
static int tmux_depth(void)
{
	char line[512];
	int colors = 0, known = 0;
	FILE *f = popen("tmux info 2>/dev/null", "r");

	while (f && fgets(line, sizeof line, f)) {
		if (strstr(line, " setrgbf: (string)"))
			colors = 24;
		else if (strstr(line, " setaf: (string)")) {
			known = 1;
			if (strstr(line, "38;5;"))
				colors = imax(colors, 8);
		}
	}
	if (f)
		pclose(f);
	if (!known)
		return 8; /* no answer: every tmux understands these */
	if (!colors) {
		backgrounds = foregrounds = 8;
		return 4;
	}
	return colors;
}

static int detect_depth(void)
{
	const char *ct = getenv("COLORTERM"), *term = getenv("TERM");
	static const char *const full[] = {
		"direct", "truecolor", "kitty", "alacritty", "foot", "ghostty",
		"wezterm", "contour"
	};

	if (getenv("NO_COLOR") && *getenv("NO_COLOR"))
		return 0;
	if (getenv("TMUX") && term && strcmp(term, "dumb"))
		return tmux_depth();
	if (!term || !strcmp(term, "dumb") || !strncmp(term, "vt", 2))
		return 0;
	if (ct && (!strcmp(ct, "truecolor") || !strcmp(ct, "24bit")))
		return 24;
	for (size_t i = 0; i < sizeof full / sizeof *full; i++)
		if (strstr(term, full[i]))
			return 24;
	/* Windows Terminal; inside tmux the variable says nothing. */
	if (getenv("WT_SESSION") && !strncmp(term, "xterm", 5))
		return 24;
	return strstr(term, "256") ? 8 : 4;
}

int main(int argc, char **argv)
{
	enum { O_COLORS = 1000, O_ASCII, O_UNICODE, O_NOMOUSE };
	static const struct option options[] = {
		{ "delay", 1, 0, 'd' }, { "sort", 1, 0, 's' },
		{ "filter", 1, 0, 'f' }, { "user", 1, 0, 'u' },
		{ "memory", 0, 0, 'm' }, { "group", 0, 0, 'g' },
		{ "tree", 0, 0, 'T' }, { "whole", 0, 0, 'w' },
		{ "theme", 1, 0, 't' }, { "once", 0, 0, '1' },
		{ "lines", 1, 0, 'n' }, { "colors", 1, 0, O_COLORS },
		{ "ascii", 0, 0, O_ASCII }, { "unicode", 0, 0, O_UNICODE },
		{ "no-mouse", 0, 0, O_NOMOUSE }, { "help", 0, 0, 'h' },
		{ "version", 0, 0, 'V' }, { 0, 0, 0, 0 }
	};
	int once = 0, limit = 20, o, sorted = 0;
	struct dk_config shared;
	int colors_given = 0;

	dk_load(&shared); /* first, because -t may name a theme of the user */
	dk_own_path(own_config, sizeof own_config, "dctop");
	while ((o = getopt_long(argc, argv, "d:s:f:u:mgTwt:1n:hV", options,
	                        NULL)) != -1) {
		int i;
		switch (o) {
		case 'd':
			interval = (int)(number(optarg, .1, 60, "bad delay") * 1000 + .5);
			break;
		case 's':
			for (i = 0; i < NSORTS && strcmp(optarg, sort_names[i]); i++)
				;
			if (i == NSORTS)
				bad("unknown sort key", optarg);
			sort_by = i;
			sorted = 1;
			break;
		case 'f': clean(filter, sizeof filter, optarg); break;
		case 'u': only_user = optarg; break;
		case 'm': lens_mem = 1; break;
		case 'g': grouped = 1; break;
		case 'T': tree = 1; break;
		case 'w': whole = 1; break;
		case 't':
			theme_pick = dk_choice_find(optarg);
			if (theme_pick == DK_NO_THEME)
				bad("unknown theme", optarg);
			break;
		case '1': once = 1; break;
		case 'n':
			limit = (int)number(optarg, 1, 1e6, "bad number of lines");
			break;
		case O_COLORS:
			depth = !strcmp(optarg, "0") ? 0 : !strcmp(optarg, "16") ? 4 :
			        !strcmp(optarg, "256") ? 8 :
			        !strcmp(optarg, "24bit") ? 24 : -1;
			if (depth < 0)
				bad("unknown number of colors", optarg);
			colors_given = 1;
			break;
		case O_ASCII: unicode = 0; break;
		case O_UNICODE: unicode = 1; break;
		case O_NOMOUSE: mouse = 0; break;
		case 'h': usage(stdout); return 0;
		case 'V': puts("dctop " VERSION); return 0;
		default: usage(stderr); return 2;
		}
	}
	if (optind < argc)
		bad("unexpected argument", argv[optind]);
	if (lens_mem && !sorted)
		sort_by = S_MEM;
	if (theme_pick == DK_NO_THEME)
		theme_pick = dk_choice_own(own_config);
	paint = shared.background != 0;
	if (mouse < 0)
		mouse = shared.mouse != 0;
	setlocale(LC_CTYPE, "");
	if (unicode < 0 && shared.ascii == 1)
		unicode = 0;
	if (unicode < 0) {
		const char *term = getenv("TERM");
		unicode = !strcasecmp(nl_langinfo(CODESET), "UTF-8") &&
		          (!term || strcmp(term, "linux"));
	}
	if (getenv("TERM") && !strcmp(getenv("TERM"), "linux"))
		backgrounds = 8;
	if (depth < 0)
		depth = once || !isatty(STDOUT_FILENO) ? 0 : detect_depth();
	if (depth && !colors_given && shared.color >= 0)
		depth = shared.color;
	full_depth = depth;
	use_theme(theme_pick);
	hz = sysconf(_SC_CLK_TCK);
	if (hz <= 0)
		hz = 100;
	page_kb = imax((int)(sysconf(_SC_PAGESIZE) / 1024), 1);
	gethostname(hostname, sizeof hostname - 1);
	if (once || !isatty(STDOUT_FILENO))
		run_once(limit);
	else
		run();
	return 0;
}
