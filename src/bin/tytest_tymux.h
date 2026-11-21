#ifndef TERMINOLOGY_TYTEST_TYMUX_H_
#define TERMINOLOGY_TYTEST_TYMUX_H_ 1

/* Live tests: a real tymuxd, driven through the native client termtymux.c,
 * on a private XDG_RUNTIME_DIR. They spawn processes and take seconds, so
 * 'tytest all' does not run them; the tymux-live meson test names them. */

#include <Eina.h>
#include <sys/types.h>
#include "termpty.h"
#include "termtymux.h"

/* Runs body() in a forked child with a private XDG_RUNTIME_DIR and a shell
 * environment tymuxd sessions can be tested in. Whatever happens to the
 * child, a failed assert included, the tymuxd processes started on that
 * directory are ended and the directory is removed. Returns body()'s
 * result, or -1 if the child did not exit normally. */
int tytest_tymux_live_run(int (*body)(void));

/* Attach to the session called name, starting its daemon if needed, with a
 * minimal Config (scrollback 10000) and TSRV_ATTACH_HIJACK. Only valid in
 * a tytest_tymux_live_run() body. */
Eina_Bool tytest_tymux_start(const char *name, int cols, int rows,
                             TermTymux **ts, Termpty **ty);

/* Runs the main loop, idlers included, until done(data) returns EINA_TRUE
 * or timeout seconds have passed. Returns whether done() was satisfied. */
Eina_Bool tytest_tymux_wait(Eina_Bool (*done)(void *data), void *data,
                            double timeout);

/* Writes text as if typed, through the shadow pty's write hook. */
Eina_Bool tytest_tymux_type(TermTymux *ts, Termpty *ty, const char *text);

/* The text of backlog entry backlog_y, 1 being the newest, with trailing
 * blanks trimmed; NULL if there is no such entry. The caller frees it. If
 * the page holding it is not mapped, the client of ty is scrolled to it, as
 * termio would, and the page waited for. */
char *tytest_tymux_backlog_line(Termpty *ty, int backlog_y);

/* Ends ts's daemon, waits for it to exit and frees ts. */
void tytest_tymux_stop(TermTymux *ts);

/* How many of the daemon's open files are memfds whose name starts with
 * prefix. */
int tytest_tymux_daemon_memfds(TermTymux *ts, const char *prefix);

int tytest_tymux_live_backlog(void);
int tytest_tymux_live_pages(void);
int tytest_tymux_live_pages_busy(void);
int tytest_tymux_live_window(void);
int tytest_tymux_live_compress(void);
int tytest_tymux_live_resize_no_dup(void);
int tytest_tymux_live_clear(void);
int tytest_tymux_live_scrollback_config(void);
int tytest_tymux_live_scrollback_zero(void);
int tytest_tymux_live_fd_budget(void);
int tytest_tymux_live_fd_starved(void);
int tytest_tymux_live_page_async(void);
int tytest_tymux_live_paste(void);
int tytest_tymux_live_pages_read_only(void);
int tytest_tymux_live_focus_restores(void);

#endif
