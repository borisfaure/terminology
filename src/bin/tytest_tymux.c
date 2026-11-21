#include "private.h"
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <poll.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <Elementary.h>
#include "config.h"
#include "tytest_tymux.h"
#include "backlog.h"
#include "backlog_store.h"
#include "backlog_window.h"
#include "utf8.h"

#define LIVE_TIMEOUT_SECONDS 100
/* Under a sanitizer the exit-time leak report walks the daemon's whole
 * heap; a loaded runner needs more than 5 s for that. */
#define DAEMON_EXIT_TIMEOUT_SECONDS 30.0
#define DAEMON_SCROLLBACK 10000

#define RUNTIME_DIR_TEMPLATE "/tmp/tytest-tymux-XXXXXX"
static char _runtime_dir[] = RUNTIME_DIR_TEMPLATE;
static char _page_queue_log[sizeof(_runtime_dir) + sizeof("/page-queue.log")];
static Config *_config = NULL;

static double
_now(void)
{
   struct timespec ts;

   clock_gettime(CLOCK_MONOTONIC, &ts);
   return ts.tv_sec + ts.tv_nsec / 1e9;
}

static Eina_Bool
_pid_gone(pid_t pid)
{
   char path[64], buf[512], *end, state;
   FILE *f;
   size_t len;

   if (kill(pid, 0) < 0 && errno == ESRCH)
     return EINA_TRUE;
   /* kill(pid, 0) also succeeds on a zombie: the process exited but its
    * parent has not reaped it yet. Containers whose PID 1 does not reap
    * children leave the daemon as a zombie forever; read /proc/<pid>/stat
    * to tell a zombie from a live process. The state byte sits after the
    * last ')' of the (comm) field, which may contain spaces. */
   snprintf(path, sizeof(path), "/proc/%d/stat", pid);
   f = fopen(path, "r");
   if (!f)
     return errno == ENOENT;
   len = fread(buf, 1, sizeof(buf) - 1, f);
   fclose(f);
   buf[len] = '\0';
   end = strrchr(buf, ')');
   if (!end || end[1] != ' ')
     return EINA_FALSE;
   state = end[2];
   return state == 'Z' || state == 'X';
}

static void
_rc_file_write(void)
{
   char path[sizeof(_runtime_dir) + sizeof("/shellrc")];
   FILE *f;

   snprintf(path, sizeof(path), "%s/shellrc", _runtime_dir);
   f = fopen(path, "w");
   assert(f);
   /* interactive POSIX shells read $ENV: switch line editing off so that
    * readline does not eat the control characters typed in the tests */
   fputs("set +o emacs 2>/dev/null; set +o vi 2>/dev/null\n", f);
   fclose(f);
   setenv("ENV", path, 1);
}

static void
_environment_setup(void)
{
   /* mkdtemp() overwrites the template, restore it for each run */
   memcpy(_runtime_dir, RUNTIME_DIR_TEMPLATE, sizeof(RUNTIME_DIR_TEMPLATE));
   assert(mkdtemp(_runtime_dir));
   unsetenv("DISPLAY");
   unsetenv("WAYLAND_DISPLAY");
   unsetenv("TYMUX_NAME");
   unsetenv("TERMINOLOGY");
   unsetenv("TMUX");
   unsetenv("STY");
   unsetenv("TYMUX_NO_NATIVE");
   setenv("XDG_RUNTIME_DIR", _runtime_dir, 1);
   setenv("XDG_CONFIG_HOME", _runtime_dir, 1);
   setenv("SHELL", "/bin/sh", 1);
   setenv("PS1", "$ ", 1);
   setenv("TERM", "xterm-256color", 1);
   snprintf(_page_queue_log, sizeof(_page_queue_log), "%s/page-queue.log",
            _runtime_dir);
   setenv("TYMUXD_PAGE_QUEUE_LOG", _page_queue_log, 1);
   _rc_file_write();
}

/* What tymuxd reads, as it starts, for the scrollback of its session. */
static void
_daemon_scrollback_set(int scrollback)
{
   Config *config;

   config_init();
   config = config_new();
   assert(config);
   config->scrollback = scrollback;
   config_save(config);
   config_del(config);
   config_shutdown();
}

/* The tymuxd processes that have our XDG_RUNTIME_DIR in their environment,
 * whatever session they were started for. */
static void
_daemons_end(void)
{
   char needle[sizeof("XDG_RUNTIME_DIR=") + sizeof(_runtime_dir)];
   size_t needle_len;
   DIR *proc = opendir("/proc");
   struct dirent *entry;
   int pass;

   snprintf(needle, sizeof(needle), "XDG_RUNTIME_DIR=%s", _runtime_dir);
   needle_len = strlen(needle) + 1;
   if (!proc) return;
   for (pass = 0; pass < 2; pass++)
     {
        rewinddir(proc);
        while ((entry = readdir(proc)))
          {
             char path[64], comm[32], *environ_buf, *p;
             size_t len, got;
             FILE *f;
             pid_t pid = atoi(entry->d_name);

             if (pid <= 1) continue;
             snprintf(path, sizeof(path), "/proc/%d/comm", pid);
             f = fopen(path, "r");
             if (!f) continue;
             got = fread(comm, 1, sizeof(comm) - 1, f);
             fclose(f);
             comm[got] = '\0';
             if (strncmp(comm, "tymuxd", strlen("tymuxd"))) continue;

             snprintf(path, sizeof(path), "/proc/%d/environ", pid);
             f = fopen(path, "r");
             if (!f) continue;
             environ_buf = malloc(1 << 20);
             if (!environ_buf)
               {
                  fclose(f);
                  continue;
               }
             len = fread(environ_buf, 1, 1 << 20, f);
             fclose(f);
             for (p = environ_buf; p < environ_buf + len;
                  p += strlen(p) + 1)
               {
                  if ((size_t)(environ_buf + len - p) >= needle_len &&
                      !memcmp(p, needle, needle_len))
                    {
                       kill(pid, pass == 0 ? SIGTERM : SIGKILL);
                       break;
                    }
               }
             free(environ_buf);
          }
        if (pass == 0) usleep(300 * 1000);
     }
   closedir(proc);
}

static void
_dir_remove(const char *dir)
{
   DIR *d = opendir(dir);
   struct dirent *entry;

   if (!d) return;
   while ((entry = readdir(d)))
     {
        char path[4096];
        struct stat st;

        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, ".."))
          continue;
        snprintf(path, sizeof(path), "%s/%s", dir, entry->d_name);
        if (lstat(path, &st) < 0) continue;
        if (S_ISDIR(st.st_mode)) _dir_remove(path);
        else unlink(path);
     }
   closedir(d);
   rmdir(dir);
}

int
tytest_tymux_live_run(int (*body)(void))
{
   int status = 0, res = -1;
   pid_t child;

   _environment_setup();
   /* Asserts abort(), which runs no cleanup: the parent, which never
    * touches a session, is the one that cleans up after the child. */
   child = fork();
   assert(child >= 0);
   if (child == 0)
     {
        int ret;

        alarm(LIVE_TIMEOUT_SECONDS);
        ecore_init();
        _daemon_scrollback_set(DAEMON_SCROLLBACK);
        ret = body();
        if (_config) config_del(_config);
        ecore_shutdown();
        _exit(ret);
     }
   if (waitpid(child, &status, 0) == child && WIFEXITED(status))
     res = WEXITSTATUS(status);
   _daemons_end();
   _dir_remove(_runtime_dir);
   return res;
}

/* The client of a shadow pty: the data of its write hook */
static TermTymux *
_client_find(Termpty *ty)
{
   return ty->write_hook.data;
}

/* A client of a terminal without the focus */
static Eina_Bool
_tymux_attach(const char *name, int cols, int rows,
              TermTymux **ts, Termpty **ty)
{
   if (!_config)
     {
        _config = config_new();
        assert(_config);
        _config->scrollback = DAEMON_SCROLLBACK;
     }
   *ts = termtymux_new(name, cols, rows, _config, TSRV_ATTACH_HIJACK, ty);
   return *ts != NULL;
}

Eina_Bool
tytest_tymux_start(const char *name, int cols, int rows,
                   TermTymux **ts, Termpty **ty)
{
   if (!_tymux_attach(name, cols, rows, ts, ty))
     return EINA_FALSE;
   /* the terminal the user works in, whose view holds the head */
   termpty_backlog_focus_set(*ty, EINA_TRUE);
   return EINA_TRUE;
}

static Eina_Bool
_loop_quit_cb(void *data EINA_UNUSED)
{
   ecore_main_loop_quit();
   return ECORE_CALLBACK_CANCEL;
}

Eina_Bool
tytest_tymux_wait(Eina_Bool (*done)(void *data), void *data, double timeout)
{
   double end = _now() + timeout;

   do
     {
        /* a whole loop run, not ecore_main_loop_iterate(), which does not
         * call the idlers */
        ecore_timer_add(0.001, _loop_quit_cb, NULL);
        ecore_main_loop_begin();
        if (done(data)) return EINA_TRUE;
     }
   while (_now() < end);
   return EINA_FALSE;
}

Eina_Bool
tytest_tymux_type(TermTymux *ts, Termpty *ty, const char *text)
{
   if (!ts || !ty) return EINA_FALSE;
   termpty_write(ty, text, strlen(text));
   return EINA_TRUE;
}

/* BACKLOG_ROW_GET() does not parenthesize its arguments */
static const Termsave *
_backlog_row(Termpty *ty, int backlog_y)
{
   return BACKLOG_ROW_GET(ty, backlog_y);
}

typedef struct
{
   TermTymux *ts;
   uint32_t page_id;
} Page_Wait;

static Eina_Bool
_page_mapped_done(void *data)
{
   Page_Wait *wait = data;
   TermTymux *ts = wait->ts;

   if (!ts->view->pages_count || wait->page_id < ts->view->pages[0].id ||
       wait->page_id - ts->view->pages[0].id >= ts->view->pages_count)
     return EINA_TRUE;
   return ts->view->pages[wait->page_id - ts->view->pages[0].id].mapped != NULL;
}

/* Scrolls the client of ty, as termio would, until the page that holds
 * entry backlog_y is mapped, so that its cells can be read. */
static void
_backlog_entry_show(Termpty *ty, int backlog_y)
{
   TermTymux *ts = _client_find(ty);
   Page_Wait wait;
   uint32_t newer = 0;
   int i, y, scroll = 0;

   if (!ts || !ts->view->pages_count) return;
   for (i = (int)ts->view->pages_count - 1; i >= 0; i--)
     {
        newer += ts->view->pages[i].pushed;
        if ((uint32_t)backlog_y <= newer) break;
     }
   if (i < 0 || ts->view->pages[i].mapped) return;
   for (y = 1; y <= backlog_y; y++)
     {
        unsigned int w = _backlog_row(ty, y)->w;

        scroll += (w == 0) ? 1 : DIV_ROUND_UP(w, ty->w);
     }
   termpty_backscroll_adjust(ty, &scroll);
   termpty_backlog_viewport_set(ts->shadow_pty, scroll);
   wait.ts = ts;
   wait.page_id = ts->view->pages[i].id;
   tytest_tymux_wait(_page_mapped_done, &wait, 5.0);
}

char *
tytest_tymux_backlog_line(Termpty *ty, int backlog_y)
{
   const Termsave *save;
   char *text;
   size_t len = 0;
   unsigned int i;

   if (backlog_y < 1 || (size_t)backlog_y >= ty->backsize) return NULL;
   _backlog_entry_show(ty, backlog_y);
   save = _backlog_row(ty, backlog_y);
   if (!save->cells) return NULL;

   text = malloc((size_t)save->w * 4 + 1);
   if (!text) return NULL;
   for (i = 0; i < save->w; i++)
     {
        Eina_Unicode codepoint = save->cells[i].codepoint;

        /* a cell that stands for a block or a link has no text */
        if (codepoint == 0 || (codepoint & 0x80000000)) codepoint = ' ';
        len += codepoint_to_utf8(codepoint, text + len);
     }
   while (len > 0 && text[len - 1] == ' ') len--;
   text[len] = '\0';
   return text;
}

void
tytest_tymux_stop(TermTymux *ts)
{
   pid_t pid;

   if (!ts) return;
   pid = termsrv_daemon_pid(ts->sock_fd);
   /* termsrv_daemon_kill() can fail when a seccomp filter blocks
    * pidfd_send_signal(); kill() directly so the daemon does not outlive
    * the wait below. */
   if (pid > 1 && termsrv_daemon_kill(ts->sock_fd) < 0)
     kill(pid, SIGTERM);
   termtymux_free(ts);
   if (pid > 1)
     {
        double end = _now() + DAEMON_EXIT_TIMEOUT_SECONDS;

        while (!_pid_gone(pid) && _now() < end) usleep(5000);
        assert(_pid_gone(pid));
     }
}

int
tytest_tymux_daemon_memfds(TermTymux *ts, const char *prefix)
{
   char dir[64], want[256];
   DIR *fds;
   struct dirent *entry;
   int count = 0;
   pid_t pid = termsrv_daemon_pid(ts->sock_fd);

   if (pid <= 1) return -1;
   snprintf(dir, sizeof(dir), "/proc/%d/fd", pid);
   snprintf(want, sizeof(want), "/memfd:%s", prefix);
   fds = opendir(dir);
   if (!fds) return -1;
   while ((entry = readdir(fds)))
     {
        char path[320], target[256];
        ssize_t n;

        snprintf(path, sizeof(path), "%s/%s", dir, entry->d_name);
        n = readlink(path, target, sizeof(target) - 1);
        if (n < 0) continue;
        target[n] = '\0';
        if (!strncmp(target, want, strlen(want))) count++;
     }
   closedir(fds);
   return count;
}

#define SESSION "ty-live"
#define SEQ_CHECKED 2990
/* lines long enough for a page to be worth compressing */
#define COMPRESS_PAD "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
#define REATTACH_RUN_MIN 1900
#define WIDE_MIN 5000
#define SCREEN_ROWS 10

static int
_backlog_entries(Termpty *ty)
{
   int n = 0;

   while ((size_t)(n + 1) < ty->backsize && _backlog_row(ty, n + 1)->cells)
     n++;
   return n;
}

static int
_backlog_find(Termpty *ty, const char *text)
{
   int y, n = _backlog_entries(ty);

   for (y = 1; y <= n; y++)
     {
        char *line = tytest_tymux_backlog_line(ty, y);
        Eina_Bool found = line && !strcmp(line, text);

        free(line);
        if (found) return y;
     }
   return 0;
}

/* The number of entries from the entry reading last_value, going towards
 * the oldest, that read last_value, last_value - 1, ...; 0 if there is no
 * entry reading last_value. */
static int
_backlog_run_padded(Termpty *ty, int last_value, const char *pad)
{
   char last_text[256];
   int y, run = 0, value = last_value, n = _backlog_entries(ty);

   snprintf(last_text, sizeof(last_text), "%d%s", last_value, pad);
   y = _backlog_find(ty, last_text);
   if (y == 0) return 0;
   for (; y <= n && value >= 1; y++, value--)
     {
        char expected[256], *line = tytest_tymux_backlog_line(ty, y);
        Eina_Bool match;

        snprintf(expected, sizeof(expected), "%d%s", value, pad);
        match = line && !strcmp(line, expected);
        free(line);
        if (!match) break;
        run++;
     }
   return run;
}

static int
_backlog_run(Termpty *ty, int last_value)
{
   return _backlog_run_padded(ty, last_value, "");
}

static int
_backlog_wide_find(Termpty *ty)
{
   int y, n = _backlog_entries(ty);

   for (y = 1; y <= n; y++)
     {
        if (_backlog_row(ty, y)->w >= WIDE_MIN) return y;
     }
   return 0;
}

static Eina_Bool
_screen_rows_done(void *data)
{
   Termpty *ty = data;

   return ty->h == SCREEN_ROWS;
}

/* The shell waits at its prompt, the cursor right after it: what is typed
 * now cannot race its echo with the prompt */
static Eina_Bool
_prompt_done(void *data)
{
   Termpty *ty = data;
   const Termcell *cells;
   ssize_t w = 0;

   cells = termpty_cellrow_get(ty, ty->cursor_state.cy, &w);
   return cells && ty->cursor_state.cx == 2 && w <= 2 &&
      cells[0].codepoint == '$';
}

static Eina_Bool
_seq_done(void *data)
{
   return _backlog_run(data, SEQ_CHECKED) == SEQ_CHECKED;
}

static Eina_Bool
_wide_done(void *data)
{
   return _backlog_wide_find(data) != 0;
}

static Eina_Bool
_reattach_done(void *data)
{
   return _backlog_wide_find(data) != 0 &&
      _backlog_run(data, SEQ_CHECKED) >= REATTACH_RUN_MIN;
}

static ssize_t
_backlog_rows_expected(Termpty *ty)
{
   ssize_t rows = 0;
   int y, n = _backlog_entries(ty);

   for (y = 1; y <= n; y++)
     {
        unsigned int w = _backlog_row(ty, y)->w;

        rows += (w == 0) ? 1 : DIV_ROUND_UP(w, ty->w);
     }
   return rows;
}

static int
_live_backlog_body(void)
{
   TermTymux *ts, *ts2;
   Termpty *ty, *ty2;
   int y;

   assert(tytest_tymux_start(SESSION, 80, 24, &ts, &ty));
   assert(ty->w == 80);
   /* a short screen, so that the lines checked below have scrolled into
    * the backlog by the time the shell is done */
   termtymux_resize(ts, 80, SCREEN_ROWS);
   assert(tytest_tymux_wait(_screen_rows_done, ty, 5.0));
   assert(tytest_tymux_wait(_prompt_done, ty, 5.0));

   assert(tytest_tymux_type(ts, ty, "seq 1 3000\n"));
   assert(tytest_tymux_wait(_seq_done, ty, 20.0));

   assert(tytest_tymux_type(ts, ty, "printf '%5000s\\n' x\n"));
   assert(tytest_tymux_type(ts, ty, "seq 1 30\n"));
   assert(tytest_tymux_wait(_wide_done, ty, 20.0));
   y = _backlog_wide_find(ty);
   assert(y > 0);
   assert(termpty_backlog_length(ty) == _backlog_rows_expected(ty));
   assert(_backlog_row(ty, y)->w >= WIDE_MIN);

   termtymux_free(ts);

   assert(tytest_tymux_start(SESSION, 80, 24, &ts2, &ty2));
   assert(tytest_tymux_wait(_reattach_done, ty2, 20.0));
   assert(_backlog_run(ty2, SEQ_CHECKED) >= REATTACH_RUN_MIN);
   assert(_backlog_wide_find(ty2) > 0);
   assert(termpty_backlog_length(ty2) == _backlog_rows_expected(ty2));

   tytest_tymux_stop(ts2);
   return 0;
}

int
tytest_tymux_live_backlog(void)
{
   return tytest_tymux_live_run(_live_backlog_body);
}

/* Next message from fd within timeout_ms: its type, or 0 if none came, -1
 * on error. *payload and *pass_fd are the caller's to free and close. */
static int
_pages_recv(TermSrvReader *reader, int fd, int timeout_ms,
            void **payload, uint32_t *size, int *pass_fd)
{
   struct pollfd pfd = { .fd = fd, .events = POLLIN };
   int ignored_fd = -1, type;

   if (!pass_fd)
     pass_fd = &ignored_fd;
   type = termsrv_reader_next_fd(reader, payload, size, pass_fd);
   while (type == 0)
     {
        if (poll(&pfd, 1, timeout_ms) <= 0)
          return 0;
        if (termsrv_reader_fill(reader, fd) < 0 && !reader->eof)
          return -1;
        type = termsrv_reader_next_fd(reader, payload, size, pass_fd);
        if (type == 0 && reader->eof)
          return -1;
     }
   if (pass_fd == &ignored_fd && ignored_fd >= 0)
     close(ignored_fd);
   return type;
}

/* The number a backlog entry spells, -1 if it is not just digits. */
static long
_pages_entry_number(const TermSrvCell *cells, uint32_t w)
{
   long value = 0;
   uint32_t i;

   for (i = 0; i < w && cells[i].codepoint != ' ' && cells[i].codepoint != 0; i++)
     {
        if (cells[i].codepoint < '0' || cells[i].codepoint > '9')
          return -1;
        value = value * 10 + (cells[i].codepoint - '0');
     }
   return (i == 0) ? -1 : value;
}

static Eina_Bool
_pages_map_entries(int fd, TermSrvReader *reader, uint32_t first,
                   uint32_t count, uint32_t *oldest_entries, uint32_t *total)
{
   uint32_t next = first;

   *total = 0;
   while (next - first < count)
     {
        TermSrvMsgBacklogMapReq req = { next, first + count - next };
        TermSrvMsgBacklogMapReq *echo;
        void *payload;
        uint32_t size, off = sizeof(req), page_id, num;
        const uint32_t *widths;
        int type;

        if (termsrv_msg_send(fd, TSRV_MSG_BACKLOG_MAP_REQ, &req, sizeof(req)) < 0)
          return EINA_FALSE;
        for (;;)
          {
             type = _pages_recv(reader, fd, 5000, &payload, &size, NULL);
             if (type <= 0 || type == TSRV_MSG_BACKLOG_MAP)
               break;
             free(payload);
          }
        if (type != TSRV_MSG_BACKLOG_MAP || size < sizeof(req))
          return EINA_FALSE;
        echo = payload;
        if (echo->first_page_id != next || echo->count == 0)
          {
             free(payload);
             return EINA_FALSE;
          }
        while (termsrv_backlog_map_page_next(payload, size, &off, &page_id,
                                             &num, &widths) > 0)
          {
             if (next == first && page_id == first)
               *oldest_entries = num;
             *total += num;
          }
        next += echo->count;
        free(payload);
     }
   return EINA_TRUE;
}

static Eina_Bool
_pages_check_oldest(int fd, TermSrvReader *reader, uint32_t first,
                    uint32_t num_entries)
{
   TermSrvMsgBacklogPageId req = { first };
   const TermSrvBacklogPage *page;
   const TermSrvCell *cells;
   TermSrvMsgBacklogPageId *reply;
   void *payload;
   uint32_t size, i;
   int type, page_fd = -1;
   long expected = -1;
   const uint32_t *off;
   const _Atomic uint32_t *w;
   Eina_Bool ok = EINA_TRUE;
   size_t map_size;
   struct stat st;

   if (termsrv_msg_send(fd, TSRV_MSG_BACKLOG_PAGE_REQ, &req, sizeof(req)) < 0)
     return EINA_FALSE;
   do
     {
        type = _pages_recv(reader, fd, 5000, &payload, &size, &page_fd);
        if (type > 0 && type != TSRV_MSG_BACKLOG_PAGE)
          {
             free(payload);
             if (page_fd >= 0) close(page_fd);
             page_fd = -1;
          }
     }
   while (type > 0 && type != TSRV_MSG_BACKLOG_PAGE);
   if (type != TSRV_MSG_BACKLOG_PAGE || page_fd < 0 ||
       size != sizeof(*reply))
     return EINA_FALSE;
   reply = payload;
   ok = reply->page_id == first;
   free(payload);
   if (fstat(page_fd, &st) < 0)
     {
        close(page_fd);
        return EINA_FALSE;
     }
   map_size = st.st_size;
   page = mmap(NULL, map_size, PROT_READ, MAP_SHARED, page_fd, 0);
   close(page_fd);
   if (page == MAP_FAILED)
     return EINA_FALSE;
   cells = (const TermSrvCell *)((const unsigned char *)page +
                                 page->header_size);
   ok = ok && page->magic == TERMSRV_BACKLOG_MAGIC &&
      page->page_id == first && page->num_entries == num_entries;
   off = termsrv_backlog_entry_off((TermSrvBacklogPage *)page);
   w = termsrv_backlog_entry_w((TermSrvBacklogPage *)page,
                               page->entries_per_page);
   for (i = 0; ok && i < num_entries; i++)
     {
        long n = _pages_entry_number(cells + off[i], w[i]);

        if (expected < 0)
          expected = (n >= 0) ? n + 1 : -1;
        else
          {
             ok = (n == expected);
             expected++;
          }
     }
   /* the oldest page must have held a run of numbers, not only prompts */
   ok = ok && expected > 0;
   munmap((void *)page, map_size);
   return ok;
}

static int
_live_pages_body(void)
{
   TermTymux *ts;
   Termpty *ty;
   TermSrvReader reader = { 0 };
   TermSrvMsgAttached attached;
   TermSrvMsgBacklogPageId unknown;
   TermSrvMsgBacklogMapReq req;
   void *payload;
   uint32_t size, total = 0, oldest_entries = 0;
   int fd, shm_fd, type, pass_fd = -1;
   uint8_t mode = TSRV_ATTACH_READONLY;

   assert(tytest_tymux_start(SESSION, 80, 24, &ts, &ty));
   termtymux_resize(ts, 80, SCREEN_ROWS);
   assert(tytest_tymux_wait(_screen_rows_done, ty, 5.0));
   assert(tytest_tymux_wait(_prompt_done, ty, 5.0));
   assert(tytest_tymux_type(ts, ty, "seq 1 3000\n"));
   assert(tytest_tymux_wait(_seq_done, ty, 20.0));

   fd = termsrv_connect(SESSION);
   assert(fd >= 0);
   assert(termsrv_msg_send(fd, TSRV_MSG_ATTACH, &mode, sizeof(mode)) == 0);
   assert(termsrv_recv_attached(fd, &shm_fd, &attached) == 0);
   close(shm_fd);
   assert(attached.page_count >= 2);

   assert(_pages_map_entries(fd, &reader, attached.first_page_id,
                             attached.page_count, &oldest_entries, &total));
   assert(total >= SEQ_CHECKED);
   assert(_pages_check_oldest(fd, &reader, attached.first_page_id,
                              oldest_entries));

   unknown.page_id = attached.first_page_id - 1;
   assert(termsrv_msg_send(fd, TSRV_MSG_BACKLOG_PAGE_REQ, &unknown,
                           sizeof(unknown)) == 0);
   do
     {
        type = _pages_recv(&reader, fd, 1000, &payload, &size, &pass_fd);
        assert(type >= 0);
        if (type > 0)
          {
             assert(type != TSRV_MSG_BACKLOG_PAGE);
             free(payload);
             if (pass_fd >= 0)
               {
                  close(pass_fd);
                  pass_fd = -1;
               }
          }
     }
   while (type > 0);
   req.first_page_id = attached.first_page_id;
   req.count = 1;
   assert(termsrv_msg_send(fd, TSRV_MSG_BACKLOG_MAP_REQ, &req,
                           sizeof(req)) == 0);
   do
     {
        type = _pages_recv(&reader, fd, 5000, &payload, &size, NULL);
        if (type > 0 && type != TSRV_MSG_BACKLOG_MAP)
          free(payload);
     }
   while (type > 0 && type != TSRV_MSG_BACKLOG_MAP);
   assert(type == TSRV_MSG_BACKLOG_MAP);
   free(payload);

   termsrv_reader_clear(&reader);
   close(fd);
   tytest_tymux_stop(ts);
   return 0;
}

int
tytest_tymux_live_pages(void)
{
   return tytest_tymux_live_run(_live_pages_body);
}

static Eina_Bool
_never_done(void *data EINA_UNUSED)
{
   return EINA_FALSE;
}

/* The shell sets a title of 4000 characters COUNT times, each one a message
 * to every client. */
#define TITLE_FLOOD(COUNT) \
   "T=$(printf '%04000d' 0); for i in $(seq 1 " #COUNT "); do " \
   "printf '\\033]0;%s\\007' \"$T\"; done\n"

#define PAGE_QUEUED_BEHIND_MIN (64 * 1024)
#define FLOOD_SECONDS_MAX 15.0

/* The most output a PAGE reply waited behind in the daemon's queue, as the
 * daemon logged it, or -1 if it logged nothing. */
static long
_page_queue_log_max(void)
{
   FILE *f = fopen(_page_queue_log, "r");
   long ahead, max = -1;

   if (!f)
     return -1;
   while (fscanf(f, "page queued behind %ld\n", &ahead) == 1)
     if (ahead > max)
       max = ahead;
   fclose(f);
   return max;
}

static void
_page_queue_log_check(long ahead)
{
   if (ahead < 0)
     fprintf(stderr, "no page queue log '%s': is tymuxd older than the "
             "tests, without TYMUXD_PAGE_QUEUE_LOG?\n", _page_queue_log);
   else if (ahead < PAGE_QUEUED_BEHIND_MIN)
     fprintf(stderr, "the page reply queued behind only %ld bytes, "
             "%d wanted\n", ahead, PAGE_QUEUED_BEHIND_MIN);
   assert(ahead >= PAGE_QUEUED_BEHIND_MIN);
}

/* A client that does not read while a flood goes by has a full socket and
 * a growing queue in the daemon: a page it asks for then must wait in that
 * queue, with its memfd, and still arrive when the client reads again. */
static int
_live_pages_busy_body(void)
{
   TermTymux *ts;
   Termpty *ty;
   TermSrvReader reader = { 0 };
   TermSrvMsgAttached attached;
   TermSrvMsgBacklogPageId req;
   const TermSrvBacklogPage *page;
   void *payload;
   uint32_t size;
   int fd, shm_fd, type, page_fd = -1;
   struct stat st;
   uint8_t mode = TSRV_ATTACH_READONLY;
   size_t after_page = 0;
   double end;

   assert(tytest_tymux_start(SESSION, 80, 24, &ts, &ty));
   termtymux_resize(ts, 80, SCREEN_ROWS);
   assert(tytest_tymux_wait(_screen_rows_done, ty, 5.0));
   assert(tytest_tymux_wait(_prompt_done, ty, 5.0));

   fd = termsrv_connect(SESSION);
   assert(fd >= 0);
   assert(termsrv_msg_send(fd, TSRV_MSG_ATTACH, &mode, sizeof(mode)) == 0);
   assert(termsrv_recv_attached(fd, &shm_fd, &attached) == 0);
   close(shm_fd);

   unlink(_page_queue_log);
   /* fd is not read from now on, until the flood is over */
   assert(tytest_tymux_type(ts, ty, "seq 1 4000\n"));
   /* flood, then ask, until the daemon says the reply queued: how much the
    * kernel takes of the flood depends on the host socket buffers. A round
    * adds less than the daemon queue limit, 1 MiB, and the whole loop is
    * bounded to stay well within the alarm of the test. */
   req.page_id = attached.first_page_id;
   end = _now() + FLOOD_SECONDS_MAX;
   do
     {
        assert(tytest_tymux_type(ts, ty, TITLE_FLOOD(150)));
        tytest_tymux_wait(_never_done, NULL, 0.3);
        assert(termsrv_msg_send(fd, TSRV_MSG_BACKLOG_PAGE_REQ, &req,
                                sizeof(req)) == 0);
        tytest_tymux_wait(_never_done, NULL, 0.3);
     }
   while (_page_queue_log_max() < PAGE_QUEUED_BEHIND_MIN && _now() < end);
   /* more messages, which queue behind the page in the daemon: more than
    * the 4096 bytes a read takes, so that a read that picks up the page
    * memfd ends well after the page message */
   assert(tytest_tymux_type(ts, ty, TITLE_FLOOD(10)));
   tytest_tymux_wait(_never_done, NULL, 1.0);
   _page_queue_log_check(_page_queue_log_max());

   for (;;)
     {
        int msg_fd = -1;

        type = _pages_recv(&reader, fd, 1000, &payload, &size, &msg_fd);
        assert(type >= 0);
        if (type == 0)
          break;
        free(payload);
        if (type == TSRV_MSG_BACKLOG_PAGE)
          {
             /* one reply per round that asked */
             assert(msg_fd >= 0);
             if (page_fd < 0)
               page_fd = msg_fd;
             else
               close(msg_fd);
             continue;
          }
        /* no other message has a memfd */
        assert(msg_fd < 0);
        if (page_fd >= 0)
          after_page += sizeof(TermSrvMsgHdr) + size;
     }
   assert(after_page > 4096);
   assert(page_fd >= 0);
   assert(fstat(page_fd, &st) == 0);
   page = mmap(NULL, st.st_size, PROT_READ, MAP_SHARED, page_fd, 0);
   assert(page != MAP_FAILED);
   assert(page->magic == TERMSRV_BACKLOG_MAGIC);
   assert(page->page_id == attached.first_page_id);
   assert(page->header_size % 4096 == 0);
   assert((size_t)st.st_size == termsrv_backlog_page_size(page->header_size));
   munmap((void *)page, st.st_size);
   close(page_fd);
   assert(!reader.eof);

   termsrv_reader_clear(&reader);
   close(fd);
   tytest_tymux_stop(ts);
   return 0;
}

int
tytest_tymux_live_pages_busy(void)
{
   return tytest_tymux_live_run(_live_pages_busy_body);
}

#define WINDOW_MARKER "window-done"

static Eina_Bool
_window_marker_done(void *data)
{
   return _backlog_find(data, WINDOW_MARKER) != 0;
}

/* The number entry backlog_y reads, -1 if it is not a number. */
static long
_backlog_number(Termpty *ty, int backlog_y)
{
   char *line = tytest_tymux_backlog_line(ty, backlog_y), *end;
   long value = -1;

   if (line && line[0])
     {
        value = strtol(line, &end, 10);
        if (*end) value = -1;
     }
   free(line);
   return value;
}

static Eina_Bool
_window_oldest_done(void *data)
{
   Termpty *ty = data;
   int oldest = _backlog_entries(ty);
   long value = _backlog_number(ty, oldest);

   return value > 0 && _backlog_number(ty, oldest - 1) == value + 1;
}

/* Only the head and the pages of the window around it are mapped, and the
 * pages that the release hysteresis still keeps after the last pass. */
static Eina_Bool
_window_bottom_done(void *data)
{
   TermTymux *ts = data;
   unsigned int i, head = ts->view->pages_count - 1;

   for (i = 0; i < head; i++)
     {
        if (ts->view->pages[i].mapped &&
            i + BACKLOG_KEEP_BEHIND + BACKLOG_RELEASE_HYSTERESIS - 1 < head)
          return EINA_FALSE;
     }
   return ts->view->pages[head].mapped != NULL;
}

static Eina_Bool
_head_mapped_done(void *data)
{
   TermTymux *ts = data;

   return ts->view->pages_count && ts->view->pages[ts->view->pages_count - 1].mapped;
}

typedef struct
{
   TermTymux *ts;
   int memfds;
} Window_Memfds;

/* The backlog pages this process has mapped */
static int
_client_page_mappings(void)
{
   char line[512];
   int count = 0;
   FILE *f = fopen("/proc/self/maps", "r");

   assert(f);
   while (fgets(line, sizeof(line), f))
     {
        if (strstr(line, "/memfd:ty-backlog-")) count++;
     }
   fclose(f);
   return count;
}

static int
_client_pages_mapped(const TermTymux *ts)
{
   unsigned int i;
   int count = 0;

   for (i = 0; i < ts->view->pages_count; i++)
     {
        if (ts->view->pages[i].mapped) count++;
     }
   return count;
}

static Eina_Bool
_window_memfds_done(void *data)
{
   Window_Memfds *expected = data;

   return tytest_tymux_daemon_memfds(expected->ts, "ty-backlog-") ==
      expected->memfds;
}

/* The first entry of the daemon's oldest page, as a number, -1 if it does
 * not read as one; *first_page_id is that page. */
static long
_daemon_oldest_number(uint32_t *first_page_id)
{
   TermSrvReader reader = { 0 };
   TermSrvMsgAttached attached;
   TermSrvMsgBacklogPageId req;
   const TermSrvBacklogPage *page;
   void *payload;
   uint32_t size;
   int fd, shm_fd, type, page_fd = -1;
   uint8_t mode = TSRV_ATTACH_READONLY;
   long value;
   struct stat st;

   fd = termsrv_connect(SESSION);
   assert(fd >= 0);
   assert(termsrv_msg_send(fd, TSRV_MSG_ATTACH, &mode, sizeof(mode)) == 0);
   assert(termsrv_recv_attached(fd, &shm_fd, &attached) == 0);
   close(shm_fd);
   *first_page_id = attached.first_page_id;
   req.page_id = attached.first_page_id;
   assert(termsrv_msg_send(fd, TSRV_MSG_BACKLOG_PAGE_REQ, &req,
                           sizeof(req)) == 0);
   do
     {
        type = _pages_recv(&reader, fd, 5000, &payload, &size, &page_fd);
        free(payload);
        if (type > 0 && type != TSRV_MSG_BACKLOG_PAGE && page_fd >= 0)
          {
             close(page_fd);
             page_fd = -1;
          }
     }
   while (type > 0 && type != TSRV_MSG_BACKLOG_PAGE);
   assert(type == TSRV_MSG_BACKLOG_PAGE && page_fd >= 0);
   assert(fstat(page_fd, &st) == 0);
   page = mmap(NULL, st.st_size, PROT_READ, MAP_SHARED, page_fd, 0);
   assert(page != MAP_FAILED);
   close(page_fd);
   value = _pages_entry_number((const TermSrvCell *)
                               ((const unsigned char *)page +
                                page->header_size) +
                               termsrv_backlog_entry_off
                               ((TermSrvBacklogPage *)page)[0],
                               termsrv_backlog_entry_w
                               ((TermSrvBacklogPage *)page,
                                page->entries_per_page)[0]);
   munmap((void *)page, st.st_size);
   termsrv_reader_clear(&reader);
   close(fd);
   return value;
}

/* The client maps the pages around the viewport, from the oldest one to
 * the bottom, and releases the others once the viewport left them. */
static int
_live_window_body(void)
{
   TermTymux *ts, *ts2;
   Termpty *ty, *ty2;
   Window_Memfds expected;
   uint32_t first_page_id;
   long oldest;

   assert(tytest_tymux_start(SESSION, 80, 24, &ts, &ty));
   /* as termio does from its first render on */
   termpty_backlog_viewport_set(ts->shadow_pty, 0);
   termtymux_resize(ts, 80, SCREEN_ROWS);
   assert(tytest_tymux_wait(_screen_rows_done, ty, 5.0));
   assert(tytest_tymux_wait(_prompt_done, ty, 5.0));
   assert(tytest_tymux_type(ts, ty, "seq 1 20000; echo " WINDOW_MARKER
                            "; seq 1 30\n"));
   assert(tytest_tymux_wait(_window_marker_done, ty, 30.0));

   /* 20000 lines went past a scrollback of 10000 */
   assert(ts->view->pages[0].id > 0);
   termpty_backlog_viewport_set(ts->shadow_pty, termpty_backlog_length(ty));
   assert(tytest_tymux_wait(_window_oldest_done, ty, 10.0));
   oldest = _backlog_number(ty, _backlog_entries(ty));
   assert(_daemon_oldest_number(&first_page_id) == oldest);
   assert(ts->view->pages[0].id == first_page_id);

   termpty_backlog_viewport_set(ts->shadow_pty, 0);
   assert(tytest_tymux_wait(_window_bottom_done, ts, 10.0));

   expected.ts = ts;
   expected.memfds = tytest_tymux_daemon_memfds(ts, "ty-backlog-");
   assert(expected.memfds > 0);
   assert(tytest_tymux_start(SESSION, 80, 24, &ts2, &ty2));
   assert(tytest_tymux_wait(_head_mapped_done, ts2, 10.0));
   termtymux_free(ts2);
   assert(tytest_tymux_wait(_window_memfds_done, &expected, 10.0));
   /* and none is left mapped on this side */
   assert(_client_page_mappings() == _client_pages_mapped(ts));

   tytest_tymux_stop(ts);
   return 0;
}

int
tytest_tymux_live_window(void)
{
   return tytest_tymux_live_run(_live_window_body);
}

typedef struct
{
   TermTymux *ts;
} Compress_Wait;

/* Only the head and the pages the client still maps are left raw in the
 * daemon, the others were compressed. */
static Eina_Bool
_compress_memfds_done(void *data)
{
   Compress_Wait *wait = data;

   return tytest_tymux_daemon_memfds(wait->ts, "ty-backlog-") ==
      _client_pages_mapped(wait->ts);
}

/* Pages that the client let go of are compressed by the daemon, and
 * scrolling back to them rebuilds them. */
static int
_live_compress_body(void)
{
   TermTymux *ts;
   Termpty *ty;
   Compress_Wait wait;

   assert(tytest_tymux_start(SESSION, 80, 24, &ts, &ty));
   termpty_backlog_viewport_set(ts->shadow_pty, 0);
   termtymux_resize(ts, 80, SCREEN_ROWS);
   assert(tytest_tymux_wait(_screen_rows_done, ty, 5.0));
   assert(tytest_tymux_wait(_prompt_done, ty, 5.0));
   assert(tytest_tymux_type(ts, ty, "seq -f '%g" COMPRESS_PAD "' 1 6000; echo " WINDOW_MARKER
                            "; seq 1 30\n"));
   assert(tytest_tymux_wait(_window_marker_done, ty, 30.0));
   /* more pages than the window and the release hysteresis keep, so that
    * some must have been let go of once the window settled at the bottom */
   assert(ts->view->pages_count >
          BACKLOG_KEEP_BEHIND + BACKLOG_RELEASE_HYSTERESIS);
   termpty_backlog_viewport_set(ts->shadow_pty, 0);
   assert(tytest_tymux_wait(_window_bottom_done, ts, 10.0));

   wait.ts = ts;
   assert(tytest_tymux_wait(_compress_memfds_done, &wait, 30.0));
   assert(_client_pages_mapped(ts) < (int)ts->view->pages_count);

   termpty_backlog_viewport_set(ts->shadow_pty, termpty_backlog_length(ty));
   assert(_backlog_run_padded(ty, SEQ_CHECKED, COMPRESS_PAD) == SEQ_CHECKED);
   assert(tytest_tymux_daemon_memfds(ts, "ty-export-") > 0);

   tytest_tymux_stop(ts);
   return 0;
}

int
tytest_tymux_live_compress(void)
{
   return tytest_tymux_live_run(_live_compress_body);
}

#define NO_DUP_WIDE 200
#define NO_DUP_FIRST 101
#define NO_DUP_LINES 5

typedef struct
{
   Termpty *ty;
   int cols;
} Screen_Cols_Wait;

static Eina_Bool
_screen_cols_done(void *data)
{
   Screen_Cols_Wait *wait = data;

   return wait->ty->w == wait->cols && wait->ty->h == SCREEN_ROWS;
}

static void
_cells_text_append(Eina_Strbuf *buf, const Termcell *cells, ssize_t w)
{
   ssize_t i;

   for (i = 0; i < w; i++)
     {
        char utf8[8];
        Eina_Unicode codepoint = cells[i].codepoint;
        int len;

        if (codepoint == 0 || (codepoint & 0x80000000)) codepoint = ' ';
        len = codepoint_to_utf8(codepoint, utf8);
        eina_strbuf_append_length(buf, utf8, len);
     }
}

static Eina_List *
_lines_end(Eina_List *lines, Eina_Strbuf *line)
{
   char *text = eina_strbuf_string_steal(line);
   size_t len = strlen(text);

   while (len > 0 && text[len - 1] == ' ') len--;
   text[len] = '\0';
   return eina_list_append(lines, text);
}

/* The logical lines of the client of ty, oldest first: its backlog entries
 * then its screen rows, a row whose last cell wraps joining the next one. */
static Eina_List *
_logical_lines(Termpty *ty)
{
   Eina_List *lines = NULL;
   Eina_Strbuf *line = eina_strbuf_new();
   Eina_Bool wrapped = EINA_FALSE;
   int y, n = _backlog_entries(ty);

   assert(line);
   for (y = n; y >= 1; y--)
     {
        const Termsave *ts;

        _backlog_entry_show(ty, y);
        ts = _backlog_row(ty, y);
        _cells_text_append(line, ts->cells, ts->w);
        wrapped = ts->w > 0 && ts->cells[ts->w - 1].att.autowrapped;
        if (!wrapped) lines = _lines_end(lines, line);
     }
   for (y = 0; y < ty->h; y++)
     {
        const Termcell *cells;
        ssize_t w = 0;

        cells = termpty_cellrow_get(ty, y, &w);
        if (!cells) break;
        _cells_text_append(line, cells, w);
        wrapped = cells[ty->w - 1].att.autowrapped;
        if (!wrapped) lines = _lines_end(lines, line);
     }
   if (wrapped) lines = _lines_end(lines, line);
   eina_strbuf_free(line);
   return lines;
}

/* The wide line, then each number, appear exactly once, in that order */
static Eina_Bool
_no_dup_done(void *data)
{
   Termpty *ty = data;
   Eina_List *lines = _logical_lines(ty), *l;
   char expected[NO_DUP_LINES + 1][NO_DUP_WIDE + 1];
   int k, last = -1;
   Eina_Bool ok = EINA_TRUE;
   char *text;

   memset(expected[0], '0', NO_DUP_WIDE - 1);
   expected[0][NO_DUP_WIDE - 1] = '7';
   expected[0][NO_DUP_WIDE] = '\0';
   for (k = 1; k <= NO_DUP_LINES; k++)
     snprintf(expected[k], sizeof(expected[k]), "%d", NO_DUP_FIRST + k - 1);
   for (k = 0; k <= NO_DUP_LINES && ok; k++)
     {
        int i = 0, found = -1, count = 0;

        EINA_LIST_FOREACH(lines, l, text)
          {
             if (!strcmp(text, expected[k]))
               {
                  count++;
                  found = i;
               }
             i++;
          }
        ok = count == 1 && found > last;
        last = found;
     }
   EINA_LIST_FREE(lines, text)
     free(text);
   return ok;
}

/* A resize takes the wrapped newest backlog entry back to wrap it again:
 * the clients must not see it twice. */
static int
_live_resize_no_dup_body(void)
{
   static const int widths[] = { 40, 120, 80 };
   TermTymux *ts;
   Termpty *ty;
   Screen_Cols_Wait wait;
   unsigned int i;

   assert(tytest_tymux_start(SESSION, 80, 24, &ts, &ty));
   termtymux_resize(ts, 80, SCREEN_ROWS);
   assert(tytest_tymux_wait(_screen_rows_done, ty, 5.0));
   assert(tytest_tymux_wait(_prompt_done, ty, 5.0));
   assert(tytest_tymux_type(ts, ty, "printf '%0200d\\n' 7; seq 101 105\n"));
   assert(tytest_tymux_wait(_prompt_done, ty, 5.0));
   assert(tytest_tymux_wait(_no_dup_done, ty, 5.0));

   wait.ty = ty;
   for (i = 0; i < EINA_C_ARRAY_LENGTH(widths); i++)
     {
        wait.cols = widths[i];
        termtymux_resize(ts, widths[i], SCREEN_ROWS);
        assert(tytest_tymux_wait(_screen_cols_done, &wait, 5.0));
        assert(tytest_tymux_wait(_prompt_done, ty, 5.0));
     }
   assert(tytest_tymux_wait(_no_dup_done, ty, 5.0));

   tytest_tymux_stop(ts);
   return 0;
}

int
tytest_tymux_live_resize_no_dup(void)
{
   return tytest_tymux_live_run(_live_resize_no_dup_body);
}

#define CLEAR_FIRST 5001
#define CLEAR_LAST 11000
#define RESET_FIRST 7001

static Eina_Bool
_reset_done(void *data)
{
   return _backlog_find(data, "7010") != 0;
}

/* CSI 3 J, then RIS, empty the session's scrollback: the client sees the
 * old pages evicted, as the new store goes on from their ids, and only the
 * pages it holds stay raw in the daemon, none held for a page that went. */
static int
_live_clear_body(void)
{
   TermTymux *ts;
   Termpty *ty;
   Compress_Wait wait;
   char last[256];
   uint32_t head_id;

   assert(tytest_tymux_start(SESSION, 80, 24, &ts, &ty));
   termpty_backlog_viewport_set(ts->shadow_pty, 0);
   termtymux_resize(ts, 80, SCREEN_ROWS);
   assert(tytest_tymux_wait(_screen_rows_done, ty, 5.0));
   assert(tytest_tymux_wait(_prompt_done, ty, 5.0));
   assert(tytest_tymux_type(ts, ty, "seq 1 3000\n"));
   assert(tytest_tymux_wait(_seq_done, ty, 20.0));
   head_id = ts->view->pages[ts->view->pages_count - 1].id;

   assert(tytest_tymux_type(ts, ty, "printf '\\033[3J'; seq -f '%g"
                            COMPRESS_PAD "' 5001 11000; echo " WINDOW_MARKER
                            "; seq 1 30\n"));
   assert(tytest_tymux_wait(_window_marker_done, ty, 30.0));
   assert(ts->view->pages[0].id > head_id);
   assert(ts->view->pages_count >
          BACKLOG_KEEP_BEHIND + BACKLOG_RELEASE_HYSTERESIS);
   termpty_backlog_viewport_set(ts->shadow_pty, 0);
   assert(tytest_tymux_wait(_window_bottom_done, ts, 10.0));
   wait.ts = ts;
   assert(tytest_tymux_wait(_compress_memfds_done, &wait, 30.0));

   termpty_backlog_viewport_set(ts->shadow_pty, termpty_backlog_length(ty));
   assert(_backlog_run_padded(ty, CLEAR_LAST, COMPRESS_PAD) ==
          CLEAR_LAST - CLEAR_FIRST + 1);
   assert(_backlog_find(ty, "1500") == 0);

   head_id = ts->view->pages[ts->view->pages_count - 1].id;
   termpty_backlog_viewport_set(ts->shadow_pty, 0);
   assert(tytest_tymux_type(ts, ty, "printf '\\033c'; seq 7001 7030\n"));
   assert(tytest_tymux_wait(_reset_done, ty, 10.0));
   assert(ts->view->pages[0].id > head_id);
   snprintf(last, sizeof(last), "%d" COMPRESS_PAD, CLEAR_LAST);
   assert(_backlog_find(ty, last) == 0);
   assert(_backlog_run(ty, RESET_FIRST + 9) >= 9);

   tytest_tymux_stop(ts);
   return 0;
}

int
tytest_tymux_live_clear(void)
{
   return tytest_tymux_live_run(_live_clear_body);
}

#define CONFIG_SCROLLBACK 300

/* The numbers up to the last one are in the backlog, and the shell is back
 * at its prompt: nothing more is coming. */
static Eina_Bool
_config_seq_finished(void *data)
{
   return _backlog_find(data, "1990") != 0 && _prompt_done(data);
}

/* The daemon sizes its scrollback from the Terminology config of the
 * user, read once as it starts: the store rounds it up to whole pages. */
static int
_live_scrollback_config_body(void)
{
   BacklogStoreGeometry geo;
   TermTymux *ts;
   Termpty *ty;
   char *oldest, *newest;
   int count;

   _daemon_scrollback_set(CONFIG_SCROLLBACK);
   backlog_store_geometry_get(CONFIG_SCROLLBACK, sysconf(_SC_PAGESIZE), &geo);

   assert(tytest_tymux_start(SESSION, 80, 24, &ts, &ty));
   termpty_backlog_viewport_set(ts->shadow_pty, 0);
   termtymux_resize(ts, 80, SCREEN_ROWS);
   assert(tytest_tymux_wait(_screen_rows_done, ty, 5.0));
   assert(tytest_tymux_wait(_prompt_done, ty, 5.0));
   assert(tytest_tymux_type(ts, ty, "seq 1 2000\n"));
   assert(tytest_tymux_wait(_config_seq_finished, ty, 20.0));

   termpty_backlog_viewport_set(ts->shadow_pty, termpty_backlog_length(ty));
   count = _backlog_entries(ty);
   assert(count >= (int)geo.max_entries);
   assert(count < (int)(geo.max_entries + geo.entries_per_page));
   newest = tytest_tymux_backlog_line(ty, 1);
   oldest = tytest_tymux_backlog_line(ty, count);
   assert(newest && oldest);
   assert(atoi(oldest) == atoi(newest) - count + 1);
   free(newest);
   free(oldest);

   tytest_tymux_stop(ts);
   return 0;
}

int
tytest_tymux_live_scrollback_config(void)
{
   return tytest_tymux_live_run(_live_scrollback_config_body);
}

static Eina_Bool
_zero_seq_finished(void *data)
{
   return _backlog_find(data, "190") != 0 && _prompt_done(data);
}

/* A scrollback of 0 in the config still gives the session a page. */
static int
_live_scrollback_zero_body(void)
{
   TermTymux *ts;
   Termpty *ty;

   _daemon_scrollback_set(0);
   assert(tytest_tymux_start(SESSION, 80, 24, &ts, &ty));
   termpty_backlog_viewport_set(ts->shadow_pty, 0);
   termtymux_resize(ts, 80, SCREEN_ROWS);
   assert(tytest_tymux_wait(_screen_rows_done, ty, 5.0));
   assert(tytest_tymux_wait(_prompt_done, ty, 5.0));
   assert(tytest_tymux_type(ts, ty, "seq 1 200\n"));
   assert(tytest_tymux_wait(_zero_seq_finished, ty, 20.0));

   tytest_tymux_stop(ts);
   return 0;
}

int
tytest_tymux_live_scrollback_zero(void)
{
   return tytest_tymux_live_run(_live_scrollback_zero_body);
}

#define FD_LIMIT 64
/* pages of TERMSRV_BACKLOG_ENTRIES_MAX entries: about 25 of them */
#define FD_SCROLLBACK 100000
#define FD_MARKER "fd-done"
/* how long the daemon may take to get within its budget once the output
 * stopped, well under the 5 s that pages wait before being compressed
 * without fd pressure */
#define FD_SETTLE_SECONDS 2.5

static Eina_Bool
_fd_marker_done(void *data)
{
   return _backlog_find(data, FD_MARKER) != 0;
}

typedef struct
{
   TermTymux *ts;
   int        budget;
} Fd_Wait;

static Eina_Bool
_fd_budget_done(void *data)
{
   Fd_Wait *wait = data;
   int raw = tytest_tymux_daemon_memfds(wait->ts, "ty-backlog-");
   int exported = tytest_tymux_daemon_memfds(wait->ts, "ty-export-");

   return (raw >= 0) && (exported >= 0) && (raw + exported <= wait->budget);
}

/* A daemon started with few descriptors keeps its pages' memfds within a
 * quarter of them, without waiting for the pages to idle. */
static int
_live_fd_budget_body(void)
{
   BacklogStoreGeometry geo;
   struct rlimit rl;
   TermTymux *ts;
   Termpty *ty;
   Fd_Wait wait;
   char cmd[128];
   double start;

   _daemon_scrollback_set(FD_SCROLLBACK);
   backlog_store_geometry_get(FD_SCROLLBACK, sysconf(_SC_PAGESIZE), &geo);
   /* tymuxd inherits the limit */
   assert(getrlimit(RLIMIT_NOFILE, &rl) == 0);
   assert(rl.rlim_max >= FD_LIMIT);
   rl.rlim_cur = FD_LIMIT;
   assert(setrlimit(RLIMIT_NOFILE, &rl) == 0);
   wait.budget = FD_LIMIT / 4;
   /* the daemon keeps more pages than that */
   assert(geo.max_entries / geo.entries_per_page > (uint32_t)wait.budget);

   assert(tytest_tymux_start(SESSION, 80, 24, &ts, &ty));
   wait.ts = ts;
   termpty_backlog_viewport_set(ts->shadow_pty, 0);
   termtymux_resize(ts, 80, SCREEN_ROWS);
   assert(tytest_tymux_wait(_screen_rows_done, ty, 5.0));
   assert(tytest_tymux_wait(_prompt_done, ty, 5.0));
   /* quoted, so that the command line echoed as it is typed does not
    * match, and pushed into the backlog */
   snprintf(cmd, sizeof(cmd), "seq 1 %u; echo fd-''done; seq 1 30\n",
            geo.max_entries + 2 * geo.entries_per_page);
   assert(tytest_tymux_type(ts, ty, cmd));
   assert(tytest_tymux_wait(_fd_marker_done, ty, 60.0));
   start = _now();
   assert(tytest_tymux_wait(_fd_budget_done, &wait, 30.0));
   assert(_now() - start < FD_SETTLE_SECONDS);

   tytest_tymux_stop(ts);
   return 0;
}

int
tytest_tymux_live_fd_budget(void)
{
   return tytest_tymux_live_run(_live_fd_budget_body);
}

#define ASYNC_WIDE_CELLS (1u << 20)
#define ASYNC_WIDE_LINE \
   "head -c 1048576 /dev/zero | tr '\\0' a; echo; "

/* Attach read-only on a connected fd and wait for the reply */
static void
_attach_on(int fd, TermSrvMsgAttached *attached)
{
   uint8_t mode = TSRV_ATTACH_READONLY;
   int shm_fd;

   assert(termsrv_msg_send(fd, TSRV_MSG_ATTACH, &mode, sizeof(mode)) == 0);
   assert(termsrv_recv_attached(fd, &shm_fd, attached) == 0);
   close(shm_fd);
}

static int
_async_attach(TermSrvMsgAttached *attached)
{
   int fd;

   fd = termsrv_connect(SESSION);
   assert(fd >= 0);
   _attach_on(fd, attached);
   return fd;
}

#define STARVED_LIMIT 64
#define STARVED_SOCKETS (STARVED_LIMIT + 16)
#define STARVED_WATCH_SECONDS 3.0
#define STARVED_CPU_MAX 0.10

static int
_daemon_fd_count(pid_t pid)
{
   char dir[64];
   DIR *fds;
   int count = 0;

   snprintf(dir, sizeof(dir), "/proc/%d/fd", pid);
   fds = opendir(dir);
   if (!fds) return -1;
   while (readdir(fds)) count++;
   closedir(fds);
   /* not counted: ".", ".." and the opendir() descriptor, which the listing
    * shows */
   return count - 3;
}

/* The CPU time pid used so far, in seconds */
static double
_daemon_cpu_get(pid_t pid)
{
   char path[64], buf[1024], *rest;
   unsigned long utime, stime;
   FILE *f;
   size_t n;

   snprintf(path, sizeof(path), "/proc/%d/stat", pid);
   f = fopen(path, "r");
   assert(f);
   n = fread(buf, 1, sizeof(buf) - 1, f);
   fclose(f);
   buf[n] = '\0';
   /* the command name may hold spaces: skip past its closing parenthesis,
    * then state and the 11 fields before utime */
   rest = strrchr(buf, ')');
   assert(rest);
   assert(sscanf(rest + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %lu %lu",
                 &utime, &stime) == 2);
   return (utime + stime) / (double)sysconf(_SC_CLK_TCK);
}

typedef struct
{
   pid_t  pid;
   int    limit;
   int    lowest;
   double lowest_since;
} Starved_Wait;

static Eina_Bool
_starved_done(void *data)
{
   Starved_Wait *wait = data;

   return _daemon_fd_count(wait->pid) >= wait->limit;
}

/* Without a descriptor for a new page the daemon cannot keep a backlog:
 * the screen is what shows the session still works. */
static Eina_Bool
_starved_dropped(void *data)
{
   Starved_Wait *wait = data;
   int count = _daemon_fd_count(wait->pid);

   if (count < wait->lowest)
     {
        wait->lowest = count;
        wait->lowest_since = _now();
     }
   return (wait->lowest <= wait->limit) && (_now() - wait->lowest_since > 0.1);
}

static Eina_Bool
_starved_echo_done(void *data)
{
   Termpty *ty = data;
   static const char want[] = "fd-ok";
   int y;

   for (y = 0; y < ty->h; y++)
     {
        const Termcell *cells;
        ssize_t w = 0, i;

        cells = termpty_cellrow_get(ty, y, &w);
        if (!cells || w != (ssize_t)strlen(want)) continue;
        for (i = 0; i < w; i++)
          if (cells[i].codepoint != (Eina_Unicode)want[i]) break;
        if (i == w) return EINA_TRUE;
     }
   return EINA_FALSE;
}

/* A daemon without a descriptor left for a new client stays idle, keeps
 * serving the session it has, and takes clients again once descriptors
 * are free. */
static int
_live_fd_starved_body(void)
{
   struct rlimit rl;
   TermSrvMsgAttached attached;
   TermTymux *ts;
   Termpty *ty;
   Starved_Wait wait;
   int socks[STARVED_SOCKETS], i, fd, pending = -1, fds_starved, fds_after;
   double cpu, start;
   pid_t pid;

   assert(getrlimit(RLIMIT_NOFILE, &rl) == 0);
   assert(rl.rlim_max >= STARVED_LIMIT);
   rl.rlim_cur = STARVED_LIMIT;
   assert(setrlimit(RLIMIT_NOFILE, &rl) == 0);
   assert(tytest_tymux_start(SESSION, 80, 24, &ts, &ty));
   /* the daemon keeps its limit: the test needs more for its clients */
   rl.rlim_cur = rl.rlim_max;
   assert(setrlimit(RLIMIT_NOFILE, &rl) == 0);
   pid = termsrv_daemon_pid(ts->sock_fd);
   assert(pid > 1);
   termpty_backlog_viewport_set(ts->shadow_pty, 0);
   termtymux_resize(ts, 80, SCREEN_ROWS);
   assert(tytest_tymux_wait(_screen_rows_done, ty, 5.0));
   assert(tytest_tymux_wait(_prompt_done, ty, 5.0));

   for (i = 0; i < STARVED_SOCKETS; i++)
     {
        struct sockaddr_un sa = { .sun_family = AF_UNIX };

        assert(termsrv_socket_path(SESSION, sa.sun_path,
                                   sizeof(sa.sun_path)) == 0);
        socks[i] = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK,
                          0);
        assert(socks[i] >= 0);
        /* the queue of the listening socket may be full */
        if (connect(socks[i], (struct sockaddr *)&sa, sizeof(sa)) < 0)
          assert(errno == EAGAIN);
        else
          pending = i;
        usleep(2000);
     }
   wait.pid = pid;
   wait.limit = STARVED_LIMIT - 1;
   assert(tytest_tymux_wait(_starved_done, &wait, 5.0));

   cpu = _daemon_cpu_get(pid);
   start = _now();
   tytest_tymux_wait(_never_done, NULL, STARVED_WATCH_SECONDS);
   cpu = _daemon_cpu_get(pid) - cpu;
   assert(cpu < STARVED_CPU_MAX * (_now() - start));

   /* quoted, so that the echoed command line does not match */
   assert(tytest_tymux_type(ts, ty, "echo fd-''ok\n"));
   assert(tytest_tymux_wait(_starved_echo_done, ty, 10.0));

   /* the last connection that got through is still queued: the daemon
    * has not accepted it */
   assert(pending >= 0);
   fds_starved = _daemon_fd_count(pid);
   for (i = 0; i < STARVED_SOCKETS; i++)
     {
        if (i == pending) continue;
        close(socks[i]);
     }
   /* the daemon lets go of the closed clients' descriptors */
   wait.limit = fds_starved - 10;
   wait.lowest = fds_starved;
   wait.lowest_since = _now();
   assert(tytest_tymux_wait(_starved_dropped, &wait, 5.0));
   fds_after = wait.lowest;
   assert(fcntl(socks[pending], F_SETFL, 0) == 0);
   _attach_on(socks[pending], &attached);
   assert(_daemon_fd_count(pid) > fds_after);
   close(socks[pending]);
   fd = _async_attach(&attached);
   close(fd);

   tytest_tymux_stop(ts);
   return 0;
}

int
tytest_tymux_live_fd_starved(void)
{
   return tytest_tymux_live_run(_live_fd_starved_body);
}

/* The pages from first on that hold an entry of ASYNC_WIDE_CELLS cells, in
 * wide[], up to max of them. Returns how many there are. */
static unsigned int
_async_wide_pages_find(int fd, TermSrvReader *reader, uint32_t first,
                       uint32_t count, uint32_t *wide, unsigned int max)
{
   TermSrvMsgBacklogMapReq req = { first, count };
   unsigned int found = 0;
   void *payload;
   uint32_t size, off = sizeof(req), page_id, num, i;
   const uint32_t *widths;
   int type;

   assert(termsrv_msg_send(fd, TSRV_MSG_BACKLOG_MAP_REQ, &req,
                           sizeof(req)) == 0);
   for (;;)
     {
        type = _pages_recv(reader, fd, 5000, &payload, &size, NULL);
        assert(type > 0);
        if (type == TSRV_MSG_BACKLOG_MAP)
          break;
        free(payload);
     }
   while (termsrv_backlog_map_page_next(payload, size, &off, &page_id,
                                        &num, &widths) > 0)
     {
        for (i = 0; i < num && found < max; i++)
          {
             if (widths[i] != ASYNC_WIDE_CELLS)
               continue;
             wide[found++] = page_id;
             break;
          }
     }
   free(payload);
   return found;
}

/* The next PAGE from fd within 5 s, its id in *page_id and its memfd, -1
 * if it came without one. Returns EINA_FALSE if none came. If notify is
 * set, the NOTIFY messages read meanwhile are copied there. */
static Eina_Bool
_async_page_recv(int fd, TermSrvReader *reader, uint32_t *page_id,
                 int *page_fd, TermSrvMsgNotify *notify)
{
   void *payload;
   uint32_t size;
   int type;

   for (;;)
     {
        *page_fd = -1;
        type = _pages_recv(reader, fd, 5000, &payload, &size, page_fd);
        if (type <= 0)
          return EINA_FALSE;
        if (type == TSRV_MSG_BACKLOG_PAGE)
          break;
        if (notify && type == TSRV_MSG_NOTIFY && size == sizeof(*notify))
          memcpy(notify, payload, sizeof(*notify));
        free(payload);
        if (*page_fd >= 0)
          close(*page_fd);
     }
   assert(size == sizeof(TermSrvMsgBacklogPageId));
   *page_id = ((TermSrvMsgBacklogPageId *)payload)->page_id;
   free(payload);
   return EINA_TRUE;
}

static void
_async_page_req(int fd, uint32_t page_id)
{
   TermSrvMsgBacklogPageId req = { page_id };

   assert(termsrv_msg_send(fd, TSRV_MSG_BACKLOG_PAGE_REQ, &req,
                           sizeof(req)) == 0);
}

/* page_fd maps a page that holds the line ASYNC_WIDE_LINE prints. */
static void
_async_wide_check(int page_fd, uint32_t page_id)
{
   const TermSrvBacklogPage *page;
   const _Atomic uint32_t *w;
   const TermSrvCell *cells;
   struct stat st;
   uint32_t i;

   assert(fstat(page_fd, &st) == 0);
   page = mmap(NULL, st.st_size, PROT_READ, MAP_SHARED, page_fd, 0);
   assert(page != MAP_FAILED);
   close(page_fd);
   assert(page->magic == TERMSRV_BACKLOG_MAGIC);
   assert(page->page_id == page_id);
   w = termsrv_backlog_entry_w((TermSrvBacklogPage *)page,
                               page->entries_per_page);
   for (i = 0; i < page->num_entries && w[i] != ASYNC_WIDE_CELLS; i++)
     ;
   assert(i < page->num_entries);
   cells = (const TermSrvCell *)((const unsigned char *)page +
                                 page->header_size);
   cells += termsrv_backlog_entry_off((TermSrvBacklogPage *)page)[i];
   assert(cells[0].codepoint == 'a');
   assert(cells[ASYNC_WIDE_CELLS - 1].codepoint == 'a');
   munmap((void *)page, st.st_size);
}

/* The daemon rebuilds a compressed page on a thread before it answers: a
 * client gone meanwhile gets nothing, the replies keep the order of the
 * requests, and a reset that replaces the store meanwhile does not leave
 * the client's later requests unanswered. */
static int
_live_page_async_body(void)
{
   TermSrvMsgAttached attached;
   TermSrvMsgNotify notify = { 0 };
   TermSrvReader reader = { 0 }, gone_reader = { 0 };
   TermTymux *ts;
   Termpty *ty;
   Compress_Wait wait;
   uint32_t wide[2], head, page_id;
   int fd, gone_fd, page_fd;

   assert(tytest_tymux_start(SESSION, 80, 24, &ts, &ty));
   termpty_backlog_viewport_set(ts->shadow_pty, 0);
   termtymux_resize(ts, 80, SCREEN_ROWS);
   assert(tytest_tymux_wait(_screen_rows_done, ty, 5.0));
   assert(tytest_tymux_wait(_prompt_done, ty, 5.0));
   /* two pages of one 16 MB entry each, then enough pages that the window
    * lets go of them */
   assert(tytest_tymux_type(ts, ty, ASYNC_WIDE_LINE ASYNC_WIDE_LINE
                            "seq 1 6000; echo " WINDOW_MARKER
                            "; seq 1 30\n"));
   assert(tytest_tymux_wait(_window_marker_done, ty, 60.0));
   termpty_backlog_viewport_set(ts->shadow_pty, 0);
   assert(tytest_tymux_wait(_window_bottom_done, ts, 10.0));
   wait.ts = ts;
   assert(tytest_tymux_wait(_compress_memfds_done, &wait, 30.0));

   gone_fd = _async_attach(&attached);
   assert(_async_wide_pages_find(gone_fd, &gone_reader,
                                 attached.first_page_id, attached.page_count,
                                 wide, 2) == 2);
   head = attached.first_page_id + attached.page_count - 1;
   assert(wide[1] + BACKLOG_KEEP_BEHIND + BACKLOG_RELEASE_HYSTERESIS < head);
   _async_page_req(gone_fd, wide[0]);
   termsrv_reader_clear(&gone_reader);
   close(gone_fd);

   fd = _async_attach(&attached);
   _async_page_req(fd, wide[0]);
   _async_page_req(fd, head);
   assert(_async_page_recv(fd, &reader, &page_id, &page_fd, NULL));
   assert(page_id == wide[0] && page_fd >= 0);
   _async_wide_check(page_fd, wide[0]);
   assert(_async_page_recv(fd, &reader, &page_id, &page_fd, NULL));
   assert(page_id == head && page_fd >= 0);
   close(page_fd);

   _async_page_req(fd, wide[1]);
   assert(tytest_tymux_type(ts, ty, "printf '\\033c'; seq 7001 7030\n"));
   assert(tytest_tymux_wait(_reset_done, ty, 10.0));
   /* whether the page came before the reset or not, a NOTIFY tells the
    * store that followed: one that tells of no page yet, as the store that
    * the reset made is empty until rows are saved into it, has none to ask
    * for */
   while (notify.first_page_id <= head || notify.page_count == 0)
     {
        void *payload;
        uint32_t size;
        int type = _pages_recv(&reader, fd, 5000, &payload, &size, &page_fd);

        assert(type > 0);
        if (type == TSRV_MSG_NOTIFY && size == sizeof(notify))
          memcpy(&notify, payload, sizeof(notify));
        free(payload);
        if (page_fd >= 0)
          close(page_fd);
        page_fd = -1;
     }
   head = notify.first_page_id + notify.page_count - 1;
   _async_page_req(fd, head);
   assert(_async_page_recv(fd, &reader, &page_id, &page_fd, NULL));
   assert(page_id == head && page_fd >= 0);
   close(page_fd);

   termsrv_reader_clear(&reader);
   close(fd);
   tytest_tymux_stop(ts);
   return 0;
}

int
tytest_tymux_live_page_async(void)
{
   return tytest_tymux_live_run(_live_page_async_body);
}

/* lines short enough for the tty's line buffer */
#define PASTE_LINE 64
#define PASTE_SIZE (2u << 20)

static Eina_Bool
_logical_line_done(Termpty *ty, const char *text)
{
   Eina_List *lines = _logical_lines(ty);
   Eina_Bool found = EINA_FALSE;
   char *line;

   EINA_LIST_FREE(lines, line)
     {
        if (!strcmp(line, text)) found = EINA_TRUE;
        free(line);
     }
   return found;
}

static Eina_Bool
_paste_ready_done(void *data)
{
   return _logical_line_done(data, "ready-2");
}

static Eina_Bool
_paste_counted_done(void *data)
{
   char count[32];

   snprintf(count, sizeof(count), "%u", PASTE_SIZE);
   return _logical_line_done(data, count);
}

/* A paste much bigger than what the client queues for control messages
 * reaches the shell whole, and the client stays attached. */
static int
_live_paste_body(void)
{
   TermTymux *ts;
   Termpty *ty;
   char *paste = malloc(PASTE_SIZE);
   size_t k;

   assert(paste);
   for (k = 0; k < PASTE_SIZE; k++)
     paste[k] = (k % PASTE_LINE == PASTE_LINE - 1) ? '\n' : 'a' + k % 26;
   assert(tytest_tymux_start(SESSION, 80, 24, &ts, &ty));
   termtymux_resize(ts, 80, SCREEN_ROWS);
   assert(tytest_tymux_wait(_screen_rows_done, ty, 5.0));
   assert(tytest_tymux_wait(_prompt_done, ty, 5.0));
   assert(tytest_tymux_type(ts, ty,
                            "stty -echo; echo ready-$((1+1)); wc -c; "
                            "stty echo\n"));
   assert(tytest_tymux_wait(_paste_ready_done, ty, 5.0));

   ty->paste_active = 1;
   termpty_write(ty, paste, PASTE_SIZE);
   ty->paste_active = 0;
   /* end of file for wc, at the start of a line */
   assert(tytest_tymux_type(ts, ty, "\x04"));
   assert(tytest_tymux_wait(_paste_counted_done, ty, 30.0));
   assert(ts->sock_fd >= 0 && !ts->send_failed);

   tytest_tymux_stop(ts);
   free(paste);
   return 0;
}

int
tytest_tymux_live_paste(void)
{
   return tytest_tymux_live_run(_live_paste_body);
}

#define READ_ONLY_COLS 60

/* What a client that turned hostile gets out of fd: a shared mapping of
 * size bytes it can write to, either through fd or through a reopen of it,
 * or NULL. Every other way of changing the memfd must fail too. */
static void *
_fd_writable_map(int fd, size_t size)
{
   char path[64];
   void *map;
   int rw;

   map = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
   if (map != MAP_FAILED)
     return map;
   assert(errno == EACCES);
   assert(pwrite(fd, "x", 1, 0) < 0);
   assert(ftruncate(fd, 0) < 0);
   snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
   rw = open(path, O_RDWR | O_CLOEXEC);
   if (rw < 0)
     return NULL;
   map = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, rw, 0);
   if (map == MAP_FAILED)
     {
        assert(errno == EPERM);
        assert(pwrite(rw, "x", 1, 0) < 0);
        assert(ftruncate(rw, 0) < 0);
#if defined(FALLOC_FL_PUNCH_HOLE)
        assert(fallocate(rw, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
                         0, size) < 0);
#endif
        map = NULL;
     }
   close(rw);
   return map;
}

/* Turns the newest entry of the head page mapped writable at page into one
 * that references the last link id, and continues on the screen: a resize
 * then makes the daemon take references on that id. */
static void
_page_newest_entry_poison(TermSrvBacklogPage *page)
{
   uint32_t epp = page->entries_per_page, n, off, w, k;
   Termcell *cells;

   n = atomic_load(&page->num_entries);
   assert(n > 0 && n <= epp);
   off = termsrv_backlog_entry_off(page)[n - 1];
   w = atomic_load(&termsrv_backlog_entry_w(page, epp)[n - 1]);
   assert(w > 0);
   cells = (Termcell *)((char *)page + page->header_size) + off;
   for (k = 0; k < w; k++)
     cells[k].att.link_id = UINT16_MAX;
   cells[w - 1].att.autowrapped = 1;
}

static Eina_Bool
_seq_scrolled_done(void *data)
{
   return _backlog_find(data, "25") != 0;
}

static Eina_Bool
_alive_done(void *data)
{
   return _logical_line_done(data, "alive");
}

/* The screen and the backlog pages that the daemon hands out are read-only
 * to its clients: a client that could write the cells of the head page
 * could have the daemon take references on a link id past its table. */
static int
_live_pages_read_only_body(void)
{
   TermTymux *ts;
   Termpty *ty;
   TermSrvReader reader = { 0 };
   TermSrvMsgAttached attached;
   TermSrvMsgBacklogPageId req;
   Screen_Cols_Wait wait;
   void *payload, *screen, *writable;
   uint32_t size;
   uint8_t mode = TSRV_ATTACH_READONLY;
   int fd, shm_fd, page_fd = -1, type;
   struct stat st;

   assert(tytest_tymux_start(SESSION, 80, 24, &ts, &ty));
   termtymux_resize(ts, 80, SCREEN_ROWS);
   assert(tytest_tymux_wait(_screen_rows_done, ty, 5.0));
   assert(tytest_tymux_wait(_prompt_done, ty, 5.0));
   /* a link gives the daemon a link table */
   assert(tytest_tymux_type(ts, ty, "printf '\\033]8;;http://x/\\033\\\\l"
                            "\\033]8;;\\033\\\\\\n'; seq 1 40\n"));
   assert(tytest_tymux_wait(_prompt_done, ty, 5.0));
   assert(tytest_tymux_wait(_seq_scrolled_done, ty, 5.0));

   fd = termsrv_connect(SESSION);
   assert(fd >= 0);
   assert(termsrv_msg_send(fd, TSRV_MSG_ATTACH, &mode, sizeof(mode)) == 0);
   assert(termsrv_recv_attached(fd, &shm_fd, &attached) == 0);
   assert(attached.page_count > 0);
   screen = _fd_writable_map(shm_fd, TERMSRV_SHM_TOTAL_SIZE);
   if (screen)
     munmap(screen, TERMSRV_SHM_TOTAL_SIZE);
   close(shm_fd);

   req.page_id = attached.first_page_id + attached.page_count - 1;
   assert(termsrv_msg_send(fd, TSRV_MSG_BACKLOG_PAGE_REQ, &req,
                           sizeof(req)) == 0);
   do
     {
        type = _pages_recv(&reader, fd, 5000, &payload, &size, &page_fd);
        assert(type > 0);
        free(payload);
     }
   while (type != TSRV_MSG_BACKLOG_PAGE);
   assert(page_fd >= 0);
   assert(fstat(page_fd, &st) == 0);
   writable = _fd_writable_map(page_fd, st.st_size);
   if (writable)
     _page_newest_entry_poison(writable);
   close(page_fd);

   wait.ty = ty;
   wait.cols = READ_ONLY_COLS;
   termtymux_resize(ts, READ_ONLY_COLS, SCREEN_ROWS);
   assert(tytest_tymux_wait(_screen_cols_done, &wait, 5.0));
   assert(tytest_tymux_type(ts, ty, "echo al''ive\n"));
   assert(tytest_tymux_wait(_alive_done, ty, 5.0));
   assert(!screen && !writable);

   termsrv_reader_clear(&reader);
   close(fd);
   tytest_tymux_stop(ts);
   return 0;
}

int
tytest_tymux_live_pages_read_only(void)
{
   return tytest_tymux_live_run(_live_pages_read_only_body);
}

/* Pages of the session hold 1024 entries: with these lines the head is
 * about half full, so that what is printed once focused lands in it. */
#define QUIET_LINES 2500
#define QUIET_MARKER "quiet-done"
#define FOCUS_MARKER "focus-done"
/* how long the client's view waits for more output before it lets go of
 * the head; the daemon's view and store still wait BACKLOG_QUIET_SECONDS */
#define CLIENT_QUIET_SECONDS 0.5

static Eina_Bool
_quiet_marker_done(void *data)
{
   return _backlog_find(data, QUIET_MARKER) != 0;
}

/* The client maps no page, and the daemon compressed every page, the head
 * included: only raw pages are in memfds. */
static Eina_Bool
_head_compressed_done(void *data)
{
   TermTymux *ts = data;

   return !_client_pages_mapped(ts) &&
      tytest_tymux_daemon_memfds(ts, "ty-backlog-") == 0;
}

/* An unfocused client of a session that printed QUIET_LINES lines, once
 * the daemon compressed the head that nobody holds any more. */
static void
_quiet_session_start(TermTymux **ts, Termpty **ty)
{
   char cmd[64];

   backlog_view_test_quiet_seconds_set(CLIENT_QUIET_SECONDS);
   assert(_tymux_attach(SESSION, 80, 24, ts, ty));
   termtymux_resize(*ts, 80, SCREEN_ROWS);
   assert(tytest_tymux_wait(_screen_rows_done, *ty, 5.0));
   assert(tytest_tymux_wait(_prompt_done, *ty, 5.0));
   snprintf(cmd, sizeof(cmd), "seq 1 %d; echo %s; seq 1 30\n",
            QUIET_LINES, QUIET_MARKER);
   assert(tytest_tymux_type(*ts, *ty, cmd));
   assert(tytest_tymux_wait(_quiet_marker_done, *ty, 30.0));
   assert(!(*ts)->view->focused);
   termpty_backlog_viewport_set((*ts)->shadow_pty, 0);
   assert(tytest_tymux_wait(_head_compressed_done, *ts,
                            3 * BACKLOG_QUIET_SECONDS));
   assert(_client_page_mappings() == 0);
   assert((*ts)->view->pages_count > 1);
}

static Eina_Bool
_quiet_lines_done(void *data)
{
   return _backlog_run(data, QUIET_LINES) >= QUIET_LINES / 10;
}

static Eina_Bool
_focus_marker_done(void *data)
{
   return _backlog_find(data, FOCUS_MARKER) != 0;
}

/* A session whose only client does not have the focus compresses its head
 * once quiet. Focusing the client gets it the head back, restored
 * in place by the daemon rather than exported: what the shell prints next
 * is read through the client's mapping of it. */
static int
_focus_restores_body(void)
{
   TermTymux *ts;
   Termpty *ty;
   const BacklogViewPage *head;
   const Termsave *save;
   uint32_t head_id;
   int y;

   _quiet_session_start(&ts, &ty);
   head_id = ts->view->pages[ts->view->pages_count - 1].id;

   termpty_backlog_focus_set(ty, EINA_TRUE);
   assert(tytest_tymux_wait(_head_mapped_done, ts, 10.0));
   assert(tytest_tymux_daemon_memfds(ts, "ty-backlog-") == 1);
   assert(tytest_tymux_daemon_memfds(ts, "ty-export-") == 0);
   assert(tytest_tymux_wait(_quiet_lines_done, ty, 10.0));
   termpty_backlog_viewport_set(ts->shadow_pty, 0);

   assert(tytest_tymux_type(ts, ty, "echo " FOCUS_MARKER "; seq 1 30\n"));
   assert(tytest_tymux_wait(_focus_marker_done, ty, 10.0));
   head = &ts->view->pages[ts->view->pages_count - 1];
   assert(head->id == head_id);
   y = _backlog_find(ty, FOCUS_MARKER);
   save = _backlog_row(ty, y);
   assert((const char *)save->cells > (const char *)head->mapped);
   assert((const char *)save->cells <
          (const char *)head->mapped + head->mapped_size);

   tytest_tymux_stop(ts);
   return 0;
}

int
tytest_tymux_live_focus_restores(void)
{
   return tytest_tymux_live_run(_focus_restores_body);
}
