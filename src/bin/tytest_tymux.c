#include "private.h"
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <Elementary.h>
#include "config.h"
#include "tytest_tymux.h"
#include "backlog.h"
#include "utf8.h"

#define LIVE_TIMEOUT_SECONDS 100
#define DAEMON_EXIT_TIMEOUT_SECONDS 5.0

#define RUNTIME_DIR_TEMPLATE "/tmp/tytest-tymux-XXXXXX"
static char _runtime_dir[] = RUNTIME_DIR_TEMPLATE;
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
   return kill(pid, 0) < 0 && errno == ESRCH;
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
   setenv("SHELL", "/bin/sh", 1);
   setenv("PS1", "$ ", 1);
   setenv("TERM", "xterm-256color", 1);
   _rc_file_write();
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

Eina_Bool
tytest_tymux_start(const char *name, int cols, int rows,
                   TermTymux **ts, Termpty **ty)
{
   if (!_config)
     {
        _config = config_new();
        assert(_config);
        _config->scrollback = 10000;
     }
   *ts = termtymux_new(name, cols, rows, _config, TSRV_ATTACH_HIJACK, ty);
   return *ts != NULL;
}

Eina_Bool
tytest_tymux_wait(Eina_Bool (*done)(void *data), void *data, double timeout)
{
   double end = _now() + timeout;

   do
     {
        ecore_main_loop_iterate();
        if (done(data)) return EINA_TRUE;
        usleep(1000);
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

char *
tytest_tymux_backlog_line(Termpty *ty, int backlog_y)
{
   const Termsave *save;
   char *text;
   size_t len = 0;
   unsigned int i;

   if (backlog_y < 1 || (size_t)backlog_y >= ty->backsize) return NULL;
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
   if (pid > 1) termsrv_daemon_kill(ts->sock_fd);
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
/* termd_tymux.c sends at most TERMD_TYMUX_ATTACH_BACKLOG_MAX rows on
 * attach, and the rows after the checked run take some of them */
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
_backlog_run(Termpty *ty, int last_value)
{
   char last_text[16];
   int y, run = 0, value = last_value, n = _backlog_entries(ty);

   snprintf(last_text, sizeof(last_text), "%d", last_value);
   y = _backlog_find(ty, last_text);
   if (y == 0) return 0;
   for (; y <= n && value >= 1; y++, value--)
     {
        char expected[16], *line = tytest_tymux_backlog_line(ty, y);
        Eina_Bool match;

        snprintf(expected, sizeof(expected), "%d", value);
        match = line && !strcmp(line, expected);
        free(line);
        if (!match) break;
        run++;
     }
   return run;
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
