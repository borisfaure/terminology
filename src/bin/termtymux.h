#ifndef TERMINOLOGY_TERMTYMUX_H_
#define TERMINOLOGY_TERMTYMUX_H_ 1

/* A client of tymuxd: mirrors a tymux session's screen into a shadow
 * Termpty (fd == -1, pid == -1, no child process) so termio renders and
 * scrolls it exactly like a normal terminal, and forwards termio's input
 * to the session through termpty's write hook. See tymux.c for the same
 * protocol used by the standalone attach client. */

#include <Eina.h>
#include <Ecore.h>
#include <Ecore_Evas.h>
#include "config.h"
#include "termpty.h"
#include "termsrv.h"

typedef struct _TermTymux TermTymux;

/* A backlog page of the session, as this client knows it. Each of its
 * entries the shadow pty holds points into the mapping, or into a shared
 * read-only blank while the page is not mapped. */
typedef struct
{
   uint32_t            id;
   TermSrvBacklogPage *mapped;     /* read-only, or NULL */
   uint32_t            header_size;       /* of the mapping, checked when */
   uint32_t            entries_per_page;  /* it was made: not the header's */
   uint32_t           *widths;     /* final widths, or NULL if unknown */
   uint32_t            num_widths;
   uint32_t            pushed;     /* entries the shadow pty holds */
   uint32_t            last_w;     /* width the last of them was given */
   uint32_t            generation; /* of the mapping, when they were
                                    * pointed at its cells */
   Eina_Bool           failed;     /* could not be mapped, not asked again
                                    * before the next NOTIFY or a move of
                                    * the viewport */
   Eina_Bool           map_asked;  /* in a MAP_REQ, not asked again before
                                    * the next NOTIFY or a move of the
                                    * viewport, unless the reply made
                                    * progress */
} TermTymuxPage;

/* Why the session stopped being mirrored, as far as the caller of
 * termtymux_new()'s ty_out->cb.exited can tell: no TSRV_MSG_EXIT ever
 * distinguishes "we asked to detach" from "the daemon went away", both of
 * which look like the socket closing with nothing more to read; either way
 * the session itself is assumed to still be running, unlike an actual
 * exit. */
typedef enum
{
   TERMTYMUX_END_DETACHED, /* our own chord, or the daemon/connection gone */
   TERMTYMUX_END_EXITED    /* TSRV_MSG_EXIT: the session's shell exited */
} TermTymuxEndReason;

struct _TermTymux
{
   int               sock_fd;
   void             *shm;       /* mmap'd TermSrvShmHeader, read-only */
   size_t            shm_size;
   Termpty          *shadow_pty;
   Ecore_Fd_Handler *handler;
   TermSrvReader     reader;
   TermSrvCell      *frame_cells; /* scratch buffer for termtymux_frame_read() */
   size_t            frame_cells_cap; /* cells frame_cells holds */
   const char       *name;        /* eina_stringshare; the session name */
   pid_t             shell_pid;   /* daemon-side shell pid, -1 if unknown */
   Eina_Bool         paused;      /* another client hijacked the session */
   TermSrvChord      chord;       /* native Ctrl+b d detach chord state */
   Eina_Binbuf      *chord_out;   /* reused across _write_hook() calls */
   TermTymuxEndReason end_reason; /* valid once ty_out->cb.exited fires */
   struct
     {
        void (*func) (void *data, Eina_Bool paused);
        void *data;
     } cb_pause;                  /* fires whenever ->paused changes */
   TermTymuxPage    *pages;       /* consecutive ids, oldest first */
   unsigned int      pages_count;
   unsigned int      pages_cap;
   uint32_t          pages_next_id; /* the id after the newest page known */
   uint32_t          pushed_total;  /* sum of the pages' pushed */
   uint32_t          page_pending_id;
   Eina_Bool         page_pending;  /* a PAGE_REQ waits for its reply */
   Eina_Bool         map_pending;   /* a MAP_REQ waits for its reply */
   Eina_Bool         viewport_scrolled; /* else at the bottom */
   uint32_t          anchor_id;     /* page at the top of the viewport */
   Eina_Bool         released;      /* a release pass ran */
   uint32_t          release_anchor_id; /* anchor_id of the last pass */
   Ecore_Idler      *release_idler;
};

/* Resize ty's screen buffers to frame->cols x frame->rows if they differ,
 * copy frame->cols * frame->rows cells from cells into ty->screen in
 * display order and set the cursor position and visibility from frame.
 * ty is left with its old size and contents on failure. Returns EINA_FALSE
 * if frame's dimensions are invalid or a resize is needed and fails. */
Eina_Bool termtymux_frame_apply(Termpty *ty, const TermSrvFrame *frame,
                                const TermSrvCell *cells);

/* termsrv_shm_read() into *cells, which holds *capacity cells: when the frame
 * is larger, *cells is reallocated to fit it and the read is retried, and
 * *capacity is updated. *cells may start out NULL with a capacity of 0.
 * Returns 0 on success, -1 if there is no valid frame to read or growing
 * failed; *cells and *capacity stay valid. */
int termtymux_frame_read(const TermSrvShmHeader *shm, TermSrvFrame *frame,
                         TermSrvCell **cells, size_t *capacity);

/* Push the entries of ts's backlog pages that its shadow pty does not hold
 * yet, oldest page first, and update the newest one if it grew. A page's
 * entries go in only once its widths are known, from its mapping or from
 * BACKLOG_MAP, and never before those of an older page whose widths are
 * not. Returns whether the shadow pty's backlog changed. */
Eina_Bool termtymux_backlog_sync(TermTymux *ts);

/* Tells ts how far back, in rows, the terminal is scrolled, after
 * termpty_backscroll_adjust() clamped it. ts maps the backlog pages around
 * what is shown, asking for those it does not have, and releases the
 * others from an idler. */
void termtymux_viewport_set(TermTymux *ts, int scroll);

/* Mirror the input encoding modes carried by a NOTIFY onto ty, so that
 * keys and mouse events termio encodes locally match what the
 * application running in the tymux session requested. */
void termtymux_modes_apply(Termpty *ty, const TermSrvMsgNotify *notify);

/* Split input into chunks of at most TERMSRV_MAX_MSG_PAYLOAD bytes and
 * call send_cb(data, chunk, chunk_len) for each in order; stops at the
 * first chunk send_cb refuses. Returns EINA_FALSE if any chunk failed
 * (including a zero-length input, which sends nothing and succeeds). */
Eina_Bool termtymux_input_chunks_send(const char *input, int len,
                                      Eina_Bool (*send_cb) (void *data, const char *buf, int len),
                                      void *data);

/* Connect to the tymux session called name, spawning tymuxd for it if it
 * is not already running, and build a shadow Termpty of cols x rows
 * mirroring it. On success sets *ty_out and returns the client; ty_out's
 * cb.change/set_title/bell/exited/cancel_sel are wired by the caller as
 * for any other Termpty. Returns NULL on failure. */
TermTymux *termtymux_new(const char *name, int cols, int rows, Config *config,
                         TermSrvAttachMode mode, Termpty **ty_out);

/* Detaches, unmaps the screen, frees the shadow pty and ts itself. */
void termtymux_free(TermTymux *ts);

/* Tells the session its terminal was resized. */
void termtymux_resize(TermTymux *ts, int cols, int rows);

/* The daemon-side shell's pid (for /proc/<pid>/cwd), or -1 if unknown.
 * The shadow pty's own ty->pid is always -1: it has no local process. */
pid_t termtymux_shell_pid_get(const TermTymux *ts);

/* Whether another client currently holds the session (TSRV_MSG_PAUSE was
 * received and no TSRV_MSG_RESUME followed yet). EINA_FALSE for ts == NULL. */
Eina_Bool termtymux_paused_get(const TermTymux *ts);

/* Why ts's session stopped being mirrored, valid once its shadow pty's
 * cb.exited fires. TERMTYMUX_END_DETACHED for ts == NULL. */
TermTymuxEndReason termtymux_end_reason_get(const TermTymux *ts);

/* The session's name, or NULL for ts == NULL. Owned by ts; valid until
 * termtymux_free(). */
const char *termtymux_name_get(const TermTymux *ts);

/* Composes the title shown in a tab or window for a terminal attached to
 * tymux_name: "[tymux_name] title", or just "[tymux_name]" when title is
 * NULL or empty. Returns NULL when tymux_name is NULL or empty (the caller
 * then keeps using title as-is). Otherwise returns an Eina_Stringshare the
 * caller must release with eina_stringshare_del(). */
Eina_Stringshare *termtymux_title_compose(const char *tymux_name,
                                          const char *title);

/* Parses the argument of Terminology's private native hand-off escape,
 * "\033}at<variant>;NAME\0", where arg points right after "at":
 *   ";NAME"   -> TSRV_ATTACH_HIJACK
 *   "s;NAME"  -> TSRV_ATTACH_SHARED
 *   "r;NAME"  -> TSRV_ATTACH_READONLY
 * "n<variant>;NAME" asks for a new tab attached to NAME instead of
 * switching the current terminal (see tymux.c's --new-tab option):
 *   "n;NAME"  -> TSRV_ATTACH_HIJACK, new_tab
 *   "ns;NAME" -> TSRV_ATTACH_SHARED, new_tab
 *   "nr;NAME" -> TSRV_ATTACH_READONLY, new_tab
 * NAME is validated with termsrv_name_check(). On success, name points
 * into arg (no copy), mode and new_tab are set; returns EINA_FALSE and
 * leaves all three untouched for a malformed variant or an invalid name. */
Eina_Bool termtymux_attach_escape_parse(const char *arg, const char **name,
                                        TermSrvAttachMode *mode,
                                        Eina_Bool *new_tab);

#endif
