#include "private.h"

#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

#include "termtymux.h"
#include "termptyops.h"
#include "backlog.h"

/* ── pure helpers, unit tested at the bottom of this file ───────────── */

Eina_Bool
termtymux_frame_apply(Termpty *ty, const TermSrvFrame *frame,
                      const TermSrvCell *cells)
{
   EINA_SAFETY_ON_NULL_RETURN_VAL(ty, EINA_FALSE);
   EINA_SAFETY_ON_NULL_RETURN_VAL(frame, EINA_FALSE);
   EINA_SAFETY_ON_NULL_RETURN_VAL(cells, EINA_FALSE);

   if (frame->cols == 0 || frame->rows == 0 ||
       frame->cols > TERMSRV_MAX_COLS || frame->rows > TERMSRV_MAX_ROWS)
     return EINA_FALSE;

   if ((int)frame->cols != ty->w || (int)frame->rows != ty->h)
     {
        size_t old_sz = (size_t)(ty->w * ty->h) * sizeof(Termcell);
        size_t new_sz = (size_t)(frame->cols * frame->rows) * sizeof(Termcell);

        /* Both buffers always hold at least ty->w * ty->h cells: a shrink
         * leaves them alone, and a grow resizes screen then screen2 before
         * ty->w and ty->h change, so a failed realloc leaves them valid for
         * the old size. */
        if (new_sz > old_sz)
          {
             Termcell *s1, *s2;

             s1 = realloc(ty->screen, new_sz);
             if (!s1) return EINA_FALSE;
             ty->screen = s1;

             s2 = realloc(ty->screen2, new_sz);
             if (!s2) return EINA_FALSE;
             ty->screen2 = s2;
          }

        ty->w = (int)frame->cols;
        ty->h = (int)frame->rows;
        termpty_resize_tabs(ty, 0, ty->w);
     }

   memcpy(ty->screen, cells,
         (size_t)(frame->cols * frame->rows) * sizeof(Termcell));
   ty->cursor_state.cx = (int)frame->cursor_x;
   ty->cursor_state.cy = (int)frame->cursor_y;
   ty->termstate.hide_cursor = frame->cursor_visible ? 0 : 1;
   /* the daemon always writes cells in display order */
   ty->circular_offset = 0;

   return EINA_TRUE;
}

int
termtymux_frame_read(const TermSrvShmHeader *shm, TermSrvFrame *frame,
                     TermSrvCell **cells, size_t *capacity)
{
   for (;;)
     {
        TermSrvCell *grown;
        int res = termsrv_shm_read(shm, frame, *cells, *capacity);

        if (res <= 0) return res;
        grown = realloc(*cells, (size_t)frame->cols * frame->rows *
                        sizeof(TermSrvCell));
        if (!grown) return -1;
        *cells = grown;
        *capacity = (size_t)frame->cols * frame->rows;
     }
}

/* Append every line packed in payload/size (a TSRV_MSG_BACKLOG payload) to
 * ty's own backlog, in order, through the same termpty_text_save_top() a
 * locally spawned terminal uses when a line scrolls off its screen: no
 * separate backlog storage or accessor is needed for a tymux-attached
 * terminal, and scrolling, selection, search, resize reflow and the
 * miniview all keep working unchanged. A cell width above TERMSRV_MAX_COLS
 * or past the end of payload stops the walk and returns EINA_FALSE, the
 * lines before it having been applied already. */
Eina_Bool
termtymux_backlog_apply(Termpty *ty, const void *payload, uint32_t size)
{
   uint32_t off = 0, cols;
   const TermSrvCell *cells;
   int ret;

   EINA_SAFETY_ON_NULL_RETURN_VAL(ty, EINA_FALSE);
   EINA_SAFETY_ON_NULL_RETURN_VAL(payload, EINA_FALSE);

   while ((ret = termsrv_backlog_line_next(payload, size, &off,
                                           &cols, &cells)) == 1)
     {
        if (cols > TERMSRV_MAX_COLS)
          return EINA_FALSE;
        /* termpty_text_save_top() only reads/marks up to w_max cells and
         * may flip the last cell's autowrapped bit: cells points into the
         * caller's own copy of the message payload, safe to touch. */
        termpty_text_save_top(ty, (Termcell *)cells, (ssize_t)cols);
     }
   return ret == 0;
}

void
termtymux_modes_apply(Termpty *ty, const TermSrvMsgNotify *notify)
{
   EINA_SAFETY_ON_NULL_RETURN(ty);
   EINA_SAFETY_ON_NULL_RETURN(notify);

   ty->termstate.appcursor = notify->appcursor ? 1 : 0;
   ty->termstate.alt_kp = notify->appkeypad ? 1 : 0;
   ty->mouse_mode = notify->mouse_mode;
   ty->mouse_ext = notify->mouse_ext;
   ty->bracketed_paste = notify->bracketed_paste ? 1 : 0;
   ty->focus_reporting = notify->focus_reporting ? 1 : 0;
}

Eina_Bool
termtymux_input_chunks_send(const char *input, int len,
                            Eina_Bool (*send_cb) (void *data, const char *buf, int len),
                            void *data)
{
   int off;

   EINA_SAFETY_ON_NULL_RETURN_VAL(send_cb, EINA_FALSE);
   if (len <= 0) return EINA_TRUE;
   EINA_SAFETY_ON_NULL_RETURN_VAL(input, EINA_FALSE);

   for (off = 0; off < len; off += TERMSRV_MAX_MSG_PAYLOAD)
     {
        int chunk = len - off;

        if (chunk > (int)TERMSRV_MAX_MSG_PAYLOAD)
          chunk = TERMSRV_MAX_MSG_PAYLOAD;
        if (!send_cb(data, input + off, chunk))
          return EINA_FALSE;
     }
   return EINA_TRUE;
}

/* ── shadow Termpty: no child process, fd == -1, pid == -1 ─────────── */

static Termpty *
_shadow_pty_new(int cols, int rows, Config *config)
{
   Termpty *ty;

   if (cols <= 0) cols = 80;
   if (rows <= 0) rows = 24;

   ty = calloc(1, sizeof(Termpty));
   if (!ty) return NULL;

   ty->config = config;
   ty->w = cols;
   ty->h = rows;
   ty->fd = -1;
   ty->slavefd = -1;
   ty->pid = -1;

   ty->screen = calloc(1, sizeof(Termcell) * ty->w * ty->h);
   ty->screen2 = calloc(1, sizeof(Termcell) * ty->w * ty->h);
   ty->hl.bitmap = calloc(1, HL_LINKS_MAX / 8);
   /* Cells copied from the daemon's frame carry a link_id from ITS hl
    * table, which this shadow pty has no matching entries for (the wire
    * protocol does not transfer hyperlink targets - out of scope for this
    * slice). Give hl.links the full range so any such index is a zeroed,
    * inert Term_Link instead of an out-of-bounds read. */
   ty->hl.links = calloc(HL_LINKS_MAX, sizeof(Term_Link));
   if (!ty->screen || !ty->screen2 || !ty->hl.bitmap || !ty->hl.links)
     {
        free(ty->screen);
        free(ty->screen2);
        free(ty->hl.bitmap);
        free(ty->hl.links);
        free(ty);
        return NULL;
     }
   ty->hl.bitmap[0] = 1;
   ty->hl.size = HL_LINKS_MAX;

   termpty_resize_tabs(ty, 0, cols);
   termpty_reset_state(ty);
   ty->circular_offset = 0;

   /* Backed by a real backlog, filled from TSRV_MSG_BACKLOG with
    * termtymux_backlog_apply(), so scrolling, selection, search and the
    * miniview work exactly as on a locally spawned terminal. Without a
    * config (unit tests building a bare shadow pty) it is left at 0,
    * matching the pre-existing default. */
   if (config && config->scrollback > 0)
     termpty_backlog_size_set(ty, config->scrollback);

   return ty;
}

/* ── wire protocol client ───────────────────────────────────────────── */

static Eina_Bool
_write_chunk_send(void *data, const char *buf, int len)
{
   TermTymux *ts = data;

   if (termsrv_msg_send(ts->sock_fd, TSRV_MSG_INPUT, buf, (uint32_t)len) < 0)
     return EINA_FALSE;
   return EINA_TRUE;
}

typedef enum
{
   TERMTYMUX_INPUT_FORWARD, /* write the bytes to the session */
   TERMTYMUX_INPUT_DROP,    /* another client hijacked the session */
   TERMTYMUX_INPUT_DETACH   /* the chord completed */
} TermTymuxInputAction;

/* The decision between forwarding, dropping and detaching, as a pure
 * function of whether the chord just completed and whether the session is
 * currently hijacked by another client (ts->paused), so it can be unit
 * tested without a socket or a Termpty. The chord always wins over a
 * pause: Ctrl+b d must detach a hijacked native terminal exactly as it
 * does tymux.c's proxy (_input_handle() there runs the same filter before
 * checking ->paused); only ordinary forwarded input is dropped while
 * paused. */
static TermTymuxInputAction
_input_action_get(Eina_Bool paused, Eina_Bool chord_done)
{
   if (chord_done) return TERMTYMUX_INPUT_DETACH;
   if (paused) return TERMTYMUX_INPUT_DROP;
   return TERMTYMUX_INPUT_FORWARD;
}

/* The core of _write_hook(), pure other than mutating *chord and appending
 * to out: decides what to forward for one termpty_write() of input/len and
 * whether the detach chord completed, independent of ts->paused
 * (_input_action_get() layers that on top) and of any socket or Termpty,
 * so it is directly unit testable. out is an Eina_Binbuf the caller resets
 * before the call.
 *
 * paste_active input is never run through termsrv_chord_filter(): a held
 * Ctrl+b was actually typed and still has to reach the application, but
 * nothing in a paste can complete "Ctrl+b d" (see termpty.h paste_active),
 * so it is flushed on its own, ahead of the paste, with
 * termsrv_chord_flush() instead - never left pending across it, and never
 * scanning the pasted bytes themselves. Returns EINA_TRUE (the chord
 * completed) only for non-paste input; paste never detaches. */
static Eina_Bool
_input_filter(TermSrvChord *chord, Eina_Bool paste_active,
             const char *input, int len, Eina_Binbuf *out)
{
   if (paste_active)
     {
        termsrv_chord_flush(chord, out);
        if (len > 0) eina_binbuf_append_length(out, (const unsigned char *)input,
                                               (size_t)len);
        return EINA_FALSE;
     }
   return termsrv_chord_filter(chord, input, len, out);
}

static Eina_Bool
_write_hook(void *data, Termpty *ty, const char *input, int len)
{
   TermTymux *ts = data;
   Eina_Bool chord_done;

   eina_binbuf_reset(ts->chord_out);

   /* ty->paste_active is set by termio.c around a paste or drop, the only
    * other source of a termpty_write() on this pty. */
   chord_done = _input_filter(&ts->chord, ty->paste_active, input, len,
                              ts->chord_out);

   switch (_input_action_get(ts->paused, chord_done))
     {
      case TERMTYMUX_INPUT_DETACH:
         /* Matches tymux.c's _detach(): whatever preceded the chord within
          * this same call is not forwarded either. The daemon drops this
          * client once it sees DETACH (termd_tymux.c
          * _client_msg_handle()) instead of answering, so the detach is
          * only complete once the socket closes: _cb_fd() then sees EOF
          * and fires cb.exited with end_reason left at its default,
          * TERMTYMUX_END_DETACHED. */
         if (termsrv_msg_send(ts->sock_fd, TSRV_MSG_DETACH, NULL, 0) < 0)
           {
              /* Same reasoning as the FORWARD case below: the non-blocking
               * send failed, so the stream is out of step. Hang up so the
               * fd handler sees EOF and fires cb.exited rather than leaving
               * the user stuck in a session with no way to detach. */
              WRN("termtymux: send DETACH: %s", strerror(errno));
              shutdown(ts->sock_fd, SHUT_RDWR);
           }
         break;
      case TERMTYMUX_INPUT_DROP:
         /* termio shows the pause overlay (cb_pause, wired in termio.c);
          * the frames the daemon still sends keep being shown underneath
          * it. */
         break;
      case TERMTYMUX_INPUT_FORWARD:
         if (!termtymux_input_chunks_send(
                (const char *)eina_binbuf_string_get(ts->chord_out),
                (int)eina_binbuf_length_get(ts->chord_out),
                _write_chunk_send, ts))
           {
              /* The socket is non-blocking and the send failed, possibly
               * after writing part of the message, so the stream is out of
               * step (see termsrv_msg_send()). Hang up instead of dropping
               * the input: the fd handler then reads the end of file and
               * fires cb.exited, and the terminal detaches. */
              WRN("termtymux: send INPUT: %s", strerror(errno));
              shutdown(ts->sock_fd, SHUT_RDWR);
           }
         break;
     }
   return EINA_TRUE;
}

/* Returns EINA_TRUE for TSRV_MSG_EXIT: the caller must stop reading (no
 * more messages are coming) and call _fire_exited(), which may free ts. */
static Eina_Bool
_msg_handle(TermTymux *ts, int type, void *payload, uint32_t size)
{
   Termpty *ty = ts->shadow_pty;

   switch (type)
     {
      case TSRV_MSG_NOTIFY:
        {
           TermSrvFrame frame;

           if (size < offsetof(TermSrvMsgNotify, reserved))
             break;
           if (termtymux_frame_read(ts->shm, &frame, &ts->frame_cells,
                                    &ts->frame_cells_cap) < 0)
             break;
           if (!termtymux_frame_apply(ty, &frame, ts->frame_cells))
             break;
           termtymux_modes_apply(ty, payload);
           if (ty->cb.change.func) ty->cb.change.func(ty->cb.change.data);
        }
        break;
      case TSRV_MSG_TITLE:
        {
           const char *title = payload;
           uint32_t len = size;

           /* payload may not be nul-terminated within size bytes */
           if (len > 0 && title[len - 1] == '\0') len--;
           eina_stringshare_replace_length(&ty->prop.title, title, len);
           eina_stringshare_replace_length(&ty->prop.user_title, title, len);
           if (ty->cb.set_title.func)
             ty->cb.set_title.func(ty->cb.set_title.data);
        }
        break;
      case TSRV_MSG_BACKLOG:
        termtymux_backlog_apply(ty, payload, size);
        break;
      case TSRV_MSG_BACKLOG_RESET:
        /* Our shadow backlog is stale relative to the daemon's: either the
         * daemon withheld TSRV_MSG_BACKLOG from us for a while because we
         * fell behind, or the daemon's own backlog was just cleared (CSI 3
         * J, RIS). Discard it; a fresh snapshot follows as ordinary
         * TSRV_MSG_BACKLOG messages, the same ones a client attaching right
         * now would get. Without this, the next row saved after a daemon
         * side clear would merge onto our stale top entry when it looks
         * wrapped, and the two backlogs would stay apart. */
        termpty_clear_backlog(ty);
        break;
      case TSRV_MSG_BELL:
        if (ty->cb.bell.func) ty->cb.bell.func(ty->cb.bell.data);
        break;
      case TSRV_MSG_EXIT:
        ty->pid = -1;
        ts->end_reason = TERMTYMUX_END_EXITED;
        if (size == sizeof(TermSrvMsgExit))
          ty->exit_code = ((TermSrvMsgExit *)payload)->exit_code;
        return EINA_TRUE;
      case TSRV_MSG_PAUSE:
        ts->paused = EINA_TRUE;
        if (ts->cb_pause.func) ts->cb_pause.func(ts->cb_pause.data, EINA_TRUE);
        break;
      case TSRV_MSG_RESUME:
        ts->paused = EINA_FALSE;
        /* the client that took over may have left the session at another
         * size: give ours back, as the inline proxy does on RESUME */
        termtymux_resize(ts, ty->w, ty->h);
        if (ts->cb_pause.func) ts->cb_pause.func(ts->cb_pause.data, EINA_FALSE);
        break;
      default:
        break;
     }
   return EINA_FALSE;
}

/* Tears ts down as far as it can safely go before calling cb.exited.func():
 * that callback routes to termio's usual child-exit handling, which may
 * delete the termio object and so free ts and its shadow pty synchronously
 * (termtymux_free() also sends DETACH and frees ts->shadow_pty). Nothing
 * may touch ts or its shadow pty after this call returns. */
static void
_fire_exited(TermTymux *ts)
{
   Termpty *ty = ts->shadow_pty;
   void (*func) (void *data) = ty->cb.exited.func;
   void *cb_data = ty->cb.exited.data;

   if (ts->handler)
     {
        ecore_main_fd_handler_del(ts->handler);
        ts->handler = NULL;
     }
   if (func) func(cb_data);
}

static Eina_Bool
_cb_fd(void *data, Ecore_Fd_Handler *handler EINA_UNUSED)
{
   TermTymux *ts = data;
   void *payload;
   uint32_t size;
   int type;

   if (termsrv_reader_fill(&ts->reader, ts->sock_fd) < 0)
     {
        ts->shadow_pty->pid = -1;
        _fire_exited(ts);
        return ECORE_CALLBACK_CANCEL;
     }
   while ((type = termsrv_reader_next(&ts->reader, &payload, &size)) > 0)
     {
        Eina_Bool exited = _msg_handle(ts, type, payload, size);

        free(payload);
        if (exited)
          {
             _fire_exited(ts);
             return ECORE_CALLBACK_CANCEL;
          }
     }
   if (type < 0 || ts->reader.eof)
     {
        ts->shadow_pty->pid = -1;
        _fire_exited(ts);
        return ECORE_CALLBACK_CANCEL;
     }
   return ECORE_CALLBACK_RENEW;
}

TermTymux *
termtymux_new(const char *name, int cols, int rows, Config *config,
             TermSrvAttachMode mode, Termpty **ty_out)
{
   TermTymux *ts;
   Termpty *ty;
   TermSrvMsgAttached attached;
   uint8_t mode_byte = mode;
   void *shm;
   int sock, shm_fd, flags;

   EINA_SAFETY_ON_NULL_RETURN_VAL(name, NULL);
   EINA_SAFETY_ON_NULL_RETURN_VAL(ty_out, NULL);
   *ty_out = NULL;

   sock = termsrv_connect(name);
   if (sock < 0)
     {
        if (termsrv_daemon_spawn(name) < 0)
          {
             ERR("termtymux: could not start tymuxd for '%s'", name);
             return NULL;
          }
        sock = termsrv_connect(name);
        if (sock < 0)
          {
             ERR("termtymux: could not connect to tymuxd for '%s'", name);
             return NULL;
          }
     }

   if (termsrv_msg_send(sock, TSRV_MSG_ATTACH, &mode_byte, 1) < 0)
     {
        ERR("termtymux: send ATTACH: %s", strerror(errno));
        close(sock);
        return NULL;
     }

   if (termsrv_recv_attached(sock, &shm_fd, &attached) < 0)
     {
        ERR("termtymux: no valid ATTACHED from tymuxd for '%s'", name);
        close(sock);
        return NULL;
     }

   shm = mmap(NULL, TERMSRV_SHM_TOTAL_SIZE, PROT_READ, MAP_SHARED, shm_fd, 0);
   close(shm_fd);
   if (shm == MAP_FAILED)
     {
        ERR("termtymux: mmap: %s", strerror(errno));
        close(sock);
        return NULL;
     }
   if (((TermSrvShmHeader *)shm)->magic != TERMSRV_SHM_MAGIC ||
       ((TermSrvShmHeader *)shm)->version != TERMSRV_SHM_VERSION)
     {
        ERR("termtymux: tymuxd for '%s' speaks another protocol version",
            name);
        munmap(shm, TERMSRV_SHM_TOTAL_SIZE);
        close(sock);
        return NULL;
     }

   ty = _shadow_pty_new(attached.cols ? (int)attached.cols : cols,
                        attached.rows ? (int)attached.rows : rows, config);
   if (!ty)
     {
        munmap(shm, TERMSRV_SHM_TOTAL_SIZE);
        close(sock);
        return NULL;
     }

   ts = calloc(1, sizeof(TermTymux));
   if (!ts)
     {
        termpty_free(ty);
        munmap(shm, TERMSRV_SHM_TOTAL_SIZE);
        close(sock);
        return NULL;
     }
   ts->chord_out = eina_binbuf_new();
   if (!ts->chord_out)
     {
        free(ts);
        termpty_free(ty);
        munmap(shm, TERMSRV_SHM_TOTAL_SIZE);
        close(sock);
        return NULL;
     }
   ts->sock_fd = sock;
   ts->shm = shm;
   ts->shadow_pty = ty;
   ts->shell_pid = (attached.shell_pid > 0) ? (pid_t)attached.shell_pid : -1;

   termpty_write_hook_set(ty, _write_hook, ts);

   flags = fcntl(sock, F_GETFL, 0);
   if (flags < 0 || fcntl(sock, F_SETFL, flags | O_NONBLOCK) < 0)
     WRN("termtymux: could not set O_NONBLOCK: %s", strerror(errno));

   ts->handler = ecore_main_fd_handler_add(sock, ECORE_FD_READ | ECORE_FD_ERROR,
                                           _cb_fd, ts, NULL, NULL);
   if (!ts->handler)
     {
        eina_binbuf_free(ts->chord_out);
        free(ts);
        termpty_free(ty);
        munmap(shm, TERMSRV_SHM_TOTAL_SIZE);
        close(sock);
        return NULL;
     }

   ts->name = eina_stringshare_add(name);

   *ty_out = ty;
   return ts;
}

void
termtymux_free(TermTymux *ts)
{
   if (!ts) return;

   if (ts->handler)
     {
        ecore_main_fd_handler_del(ts->handler);
        ts->handler = NULL;
     }
   if (ts->sock_fd >= 0)
     {
        termsrv_msg_send(ts->sock_fd, TSRV_MSG_DETACH, NULL, 0);
        close(ts->sock_fd);
     }
   if (ts->shm) munmap(ts->shm, TERMSRV_SHM_TOTAL_SIZE);
   termsrv_reader_clear(&ts->reader);
   free(ts->frame_cells);
   eina_binbuf_free(ts->chord_out);
   eina_stringshare_del(ts->name);
   if (ts->shadow_pty) termpty_free(ts->shadow_pty);
   free(ts);
}

pid_t
termtymux_shell_pid_get(const TermTymux *ts)
{
   if (!ts) return -1;
   return ts->shell_pid;
}

Eina_Bool
termtymux_paused_get(const TermTymux *ts)
{
   if (!ts) return EINA_FALSE;
   return ts->paused;
}

TermTymuxEndReason
termtymux_end_reason_get(const TermTymux *ts)
{
   if (!ts) return TERMTYMUX_END_DETACHED;
   return ts->end_reason;
}

const char *
termtymux_name_get(const TermTymux *ts)
{
   if (!ts) return NULL;
   return ts->name;
}

Eina_Stringshare *
termtymux_title_compose(const char *tymux_name, const char *title)
{
   if (!tymux_name || !*tymux_name) return NULL;

   if (title && *title)
     return eina_stringshare_printf("[%s] %s", tymux_name, title);
   return eina_stringshare_printf("[%s]", tymux_name);
}

/* arg is everything after "at" in ty->cur_cmd, which is also where the
 * pre-existing 'at[on/true/yes/off/false/no]' temporary-alpha command
 * (win.c _cb_command(), values "on"/"true"/"yes"/"off"/"false"/"no")
 * lives: none of those values contain ';', so requiring one right after
 * the optional 'n'/'s'/'r' variant letters is what tells the two apart. Do
 * not relax this without checking that set of alpha values first. */
Eina_Bool
termtymux_attach_escape_parse(const char *arg, const char **name,
                              TermSrvAttachMode *mode, Eina_Bool *new_tab)
{
   TermSrvAttachMode m = TSRV_ATTACH_HIJACK;
   Eina_Bool nt = EINA_FALSE;

   EINA_SAFETY_ON_NULL_RETURN_VAL(arg, EINA_FALSE);
   EINA_SAFETY_ON_NULL_RETURN_VAL(name, EINA_FALSE);
   EINA_SAFETY_ON_NULL_RETURN_VAL(mode, EINA_FALSE);
   EINA_SAFETY_ON_NULL_RETURN_VAL(new_tab, EINA_FALSE);

   if (*arg == 'n') { nt = EINA_TRUE; arg++; }

   if (*arg == 's') { m = TSRV_ATTACH_SHARED; arg++; }
   else if (*arg == 'r') { m = TSRV_ATTACH_READONLY; arg++; }

   if (*arg != ';') return EINA_FALSE;
   arg++;
   if (termsrv_name_check(arg) < 0) return EINA_FALSE;

   *name = arg;
   *mode = m;
   *new_tab = nt;
   return EINA_TRUE;
}

void
termtymux_resize(TermTymux *ts, int cols, int rows)
{
   TermSrvMsgResize resize;

   EINA_SAFETY_ON_NULL_RETURN(ts);
   if (ts->sock_fd < 0) return;

   resize.cols = (uint32_t)cols;
   resize.rows = (uint32_t)rows;
   if (termsrv_msg_send(ts->sock_fd, TSRV_MSG_RESIZE,
                        &resize, sizeof(resize)) < 0)
     {
        /* same as in the write hook: the failed send may have written part
         * of the message, so hang up rather than leave the stream out of
         * step */
        ERR("termtymux: send RESIZE: %s", strerror(errno));
        shutdown(ts->sock_fd, SHUT_RDWR);
     }
}

#if defined(BINARY_TYTEST)

#include <assert.h>

static Termpty *
_tt_test_pty_new(int w, int h)
{
   return _shadow_pty_new(w, h, NULL);
}

/* Test: _input_action_get() detaches whenever the chord completed,
 * regardless of ->paused, and only drops ordinary input while paused. */
int
tytest_termtymux_input_action_get(void)
{
   assert(_input_action_get(EINA_FALSE, EINA_FALSE) == TERMTYMUX_INPUT_FORWARD);
   assert(_input_action_get(EINA_TRUE, EINA_FALSE) == TERMTYMUX_INPUT_DROP);
   assert(_input_action_get(EINA_FALSE, EINA_TRUE) == TERMTYMUX_INPUT_DETACH);
   assert(_input_action_get(EINA_TRUE, EINA_TRUE) == TERMTYMUX_INPUT_DETACH);

   return 0;
}

/* Longer than any single key press, so the test covers writes of any
 * length rather than only typed keys. */
#define _CHORD_TEST_LONG_MAX 64

/* Test: _input_filter() resolves a Ctrl+b held from an earlier call
 * whatever comes next: a long typed write, which it precedes or completes
 * the chord with, or a paste, ahead of which it is forwarded. It is never
 * lost nor left pending. */
int
tytest_termtymux_input_filter_long(void)
{
   TermSrvChord chord;
   Eina_Binbuf *out = eina_binbuf_new();
   char big_in[_CHORD_TEST_LONG_MAX + 20];
   int i;

   assert(out);
   for (i = 0; i < (int)sizeof(big_in); i++) big_in[i] = 'a' + (i % 26);

   /* pending Ctrl+b, then a long typed write not starting with 'd': the
    * held byte is released ahead of the whole write, state cleared */
   memset(&chord, 0, sizeof(chord));
   eina_binbuf_reset(out);
   assert(_input_filter(&chord, EINA_FALSE, "\x02", 1, out) == EINA_FALSE);
   assert(eina_binbuf_length_get(out) == 0 && chord.prefix_pending);
   assert(_input_filter(&chord, EINA_FALSE, big_in, (int)sizeof(big_in),
                        out) == EINA_FALSE);
   assert(eina_binbuf_length_get(out) == (size_t)sizeof(big_in) + 1);
   assert(((const unsigned char *)eina_binbuf_string_get(out))[0] ==
          TERMSRV_CHORD_PREFIX);
   assert(!memcmp((const char *)eina_binbuf_string_get(out) + 1,
                  big_in, sizeof(big_in)));
   assert(!chord.prefix_pending);

   /* pending Ctrl+b, then a long typed write starting with 'd': detaches,
    * consistent with a short write doing the same */
   memset(&chord, 0, sizeof(chord));
   eina_binbuf_reset(out);
   assert(_input_filter(&chord, EINA_FALSE, "\x02", 1, out) == EINA_FALSE);
   assert(eina_binbuf_length_get(out) == 0 && chord.prefix_pending);
   big_in[0] = 'd';
   eina_binbuf_reset(out);
   assert(_input_filter(&chord, EINA_FALSE, big_in, (int)sizeof(big_in),
                        out) == EINA_TRUE);
   assert(eina_binbuf_length_get(out) == 0);
   assert(!chord.prefix_pending);

   /* pending Ctrl+b, then a paste: the held byte is forwarded ahead of the
    * paste (never scanned as part of it), state cleared, so a later 'd'
    * does not spuriously detach */
   memset(&chord, 0, sizeof(chord));
   eina_binbuf_reset(out);
   assert(_input_filter(&chord, EINA_FALSE, "\x02", 1, out) == EINA_FALSE);
   assert(eina_binbuf_length_get(out) == 0 && chord.prefix_pending);
   big_in[0] = 'a';
   assert(_input_filter(&chord, EINA_TRUE, big_in, (int)sizeof(big_in),
                        out) == EINA_FALSE);
   assert(eina_binbuf_length_get(out) == (size_t)sizeof(big_in) + 1);
   assert(((const unsigned char *)eina_binbuf_string_get(out))[0] ==
          TERMSRV_CHORD_PREFIX);
   assert(!memcmp((const char *)eina_binbuf_string_get(out) + 1,
                  big_in, sizeof(big_in)));
   assert(!chord.prefix_pending);
   eina_binbuf_reset(out);
   assert(_input_filter(&chord, EINA_FALSE, "d", 1, out) == EINA_FALSE);
   assert(eina_binbuf_length_get(out) == 1 &&
          ((const char *)eina_binbuf_string_get(out))[0] == 'd');

   eina_binbuf_free(out);
   return 0;
}

/* Test: termtymux_frame_apply() copies cells and cursor for a frame with
 * the same size as the shadow pty. */
int
tytest_termtymux_frame_apply_same_size(void)
{
   Termpty *ty = _tt_test_pty_new(4, 2);
   TermSrvCell cells[8];
   TermSrvFrame frame = { .cols = 4, .rows = 2,
                          .cursor_x = 2, .cursor_y = 1,
                          .cursor_visible = 1 };
   int i;

   assert(ty);
   memset(cells, 0, sizeof(cells));
   for (i = 0; i < 8; i++) cells[i].codepoint = 'a' + i;

   assert(termtymux_frame_apply(ty, &frame, cells));
   assert(ty->w == 4 && ty->h == 2);
   for (i = 0; i < 8; i++)
     assert(ty->screen[i].codepoint == (Eina_Unicode)('a' + i));
   assert(ty->cursor_state.cx == 2 && ty->cursor_state.cy == 1);
   assert(ty->termstate.hide_cursor == 0);
   assert(ty->circular_offset == 0);

   termpty_free(ty);
   return 0;
}

/* Test: a frame with different dimensions resizes the shadow pty's
 * buffers, and a hidden cursor sets hide_cursor. */
int
tytest_termtymux_frame_apply_resize(void)
{
   Termpty *ty = _tt_test_pty_new(4, 2);
   TermSrvCell cells[6];
   TermSrvFrame frame = { .cols = 3, .rows = 2, .cursor_visible = 0 };

   assert(ty);
   memset(cells, 0, sizeof(cells));
   cells[0].codepoint = 'Z';

   assert(termtymux_frame_apply(ty, &frame, cells));
   assert(ty->w == 3 && ty->h == 2);
   assert(ty->screen[0].codepoint == 'Z');
   assert(ty->termstate.hide_cursor == 1);

   termpty_free(ty);
   return 0;
}

/* Test: a shrink keeps the buffers, and growing back keeps the cells of
 * every frame. */
int
tytest_termtymux_frame_apply_shrink_grow(void)
{
   Termpty *ty = _tt_test_pty_new(4, 4);
   TermSrvCell cells[16];
   TermSrvFrame small = { .cols = 2, .rows = 2, .cursor_visible = 1 };
   TermSrvFrame big = { .cols = 4, .rows = 4, .cursor_visible = 1 };
   Termcell *screen, *screen2;
   int i;

   assert(ty);
   memset(cells, 0, sizeof(cells));
   for (i = 0; i < 16; i++) cells[i].codepoint = 'a' + i;

   screen = ty->screen;
   screen2 = ty->screen2;
   assert(termtymux_frame_apply(ty, &small, cells));
   assert(ty->w == 2 && ty->h == 2);
   assert(ty->screen == screen && ty->screen2 == screen2);
   for (i = 0; i < 4; i++)
     assert(ty->screen[i].codepoint == (Eina_Unicode)('a' + i));

   assert(termtymux_frame_apply(ty, &big, cells));
   assert(ty->w == 4 && ty->h == 4);
   for (i = 0; i < 16; i++)
     assert(ty->screen[i].codepoint == (Eina_Unicode)('a' + i));

   termpty_free(ty);
   return 0;
}

/* Test: termtymux_frame_read() grows the buffer to the frame, starting from
 * none, and keeps it when the frame fits. */
int
tytest_termtymux_frame_read_grow(void)
{
   TermSrvShmHeader *shm = calloc(1, TERMSRV_SHM_TOTAL_SIZE);
   TermSrvCell *cells = NULL;
   size_t capacity = 0;
   TermSrvFrame frame;

   assert(shm);
   termsrv_shm_write_begin(shm);
   shm->cols = 3;
   shm->rows = 2;
   TERMSRV_SHM_CELLS(shm)[5].codepoint = 'a';
   termsrv_shm_write_end(shm);

   assert(termtymux_frame_read(shm, &frame, &cells, &capacity) == 0);
   assert(capacity == 6 && cells);
   assert(cells[5].codepoint == 'a');

   termsrv_shm_write_begin(shm);
   shm->cols = 2;
   shm->rows = 2;
   TERMSRV_SHM_CELLS(shm)[3].codepoint = 'b';
   termsrv_shm_write_end(shm);
   assert(termtymux_frame_read(shm, &frame, &cells, &capacity) == 0);
   assert(capacity == 6 && cells[3].codepoint == 'b');

   termsrv_shm_write_begin(shm);
   shm->cols = TERMSRV_MAX_COLS;
   shm->rows = TERMSRV_MAX_ROWS;
   TERMSRV_SHM_CELLS(shm)[TERMSRV_MAX_COLS * TERMSRV_MAX_ROWS - 1].codepoint
      = 'c';
   termsrv_shm_write_end(shm);
   assert(termtymux_frame_read(shm, &frame, &cells, &capacity) == 0);
   assert(capacity == (size_t)TERMSRV_MAX_COLS * TERMSRV_MAX_ROWS);
   assert(cells[capacity - 1].codepoint == 'c');

   termsrv_shm_write_begin(shm);
   shm->cols = 0;
   termsrv_shm_write_end(shm);
   assert(termtymux_frame_read(shm, &frame, &cells, &capacity) < 0);

   free(cells);
   free(shm);
   return 0;
}

/* Test: invalid dimensions are rejected without touching ty. */
int
tytest_termtymux_frame_apply_invalid(void)
{
   Termpty *ty = _tt_test_pty_new(4, 2);
   TermSrvCell cells[8];
   TermSrvFrame frame_zero = { .cols = 0, .rows = 2 };
   TermSrvFrame frame_huge = { .cols = TERMSRV_MAX_COLS + 1, .rows = 2 };

   assert(ty);
   memset(cells, 0, sizeof(cells));

   assert(!termtymux_frame_apply(ty, &frame_zero, cells));
   assert(ty->w == 4 && ty->h == 2);
   assert(!termtymux_frame_apply(ty, &frame_huge, cells));
   assert(ty->w == 4 && ty->h == 2);
   /* NULL arguments are intentionally not exercised here: they hit
    * EINA_SAFETY_ON_NULL_RETURN_VAL(), whose logging needs eina_init(),
    * which `tytest <name>` (as opposed to `tytest all`) does not call. */

   termpty_free(ty);
   return 0;
}

/* Test: termtymux_modes_apply() mirrors every mode NOTIFY carries. */
int
tytest_termtymux_modes_apply(void)
{
   Termpty *ty = _tt_test_pty_new(4, 2);
   TermSrvMsgNotify notify = { .appcursor = 1, .appkeypad = 1,
                               .mouse_mode = MOUSE_NORMAL_ALL_MOVE,
                               .mouse_ext = MOUSE_EXT_SGR,
                               .bracketed_paste = 1, .focus_reporting = 1 };

   assert(ty);
   termtymux_modes_apply(ty, &notify);
   assert(ty->termstate.appcursor == 1);
   assert(ty->termstate.alt_kp == 1);
   assert(ty->mouse_mode == MOUSE_NORMAL_ALL_MOVE);
   assert(ty->mouse_ext == MOUSE_EXT_SGR);
   assert(ty->bracketed_paste == 1);
   assert(ty->focus_reporting == 1);

   memset(&notify, 0, sizeof(notify));
   termtymux_modes_apply(ty, &notify);
   assert(ty->termstate.appcursor == 0);
   assert(ty->bracketed_paste == 0);

   termpty_free(ty);
   return 0;
}

struct _tt_chunk_record
{
   int   count;
   int   lens[8];
   char  bytes[TERMSRV_MAX_MSG_PAYLOAD * 3];
   int   total;
   Eina_Bool refuse_after_first;
};

static Eina_Bool
_tt_chunk_cb(void *data, const char *buf, int len)
{
   struct _tt_chunk_record *rec = data;

   if (rec->refuse_after_first && rec->count >= 1)
     return EINA_FALSE;
   rec->lens[rec->count++] = len;
   memcpy(rec->bytes + rec->total, buf, len);
   rec->total += len;
   return EINA_TRUE;
}

/* Test: input at or under TERMSRV_MAX_MSG_PAYLOAD is sent as one chunk;
 * larger input is split into TERMSRV_MAX_MSG_PAYLOAD-sized pieces, in
 * order, with nothing dropped or duplicated. */
int
tytest_termtymux_input_chunks_send(void)
{
   struct _tt_chunk_record rec;
   char *big;
   int big_len = TERMSRV_MAX_MSG_PAYLOAD + 10;
   int i;

   memset(&rec, 0, sizeof(rec));
   assert(termtymux_input_chunks_send("hi", 2, _tt_chunk_cb, &rec));
   assert(rec.count == 1 && rec.lens[0] == 2);
   assert(!memcmp(rec.bytes, "hi", 2));

   memset(&rec, 0, sizeof(rec));
   assert(termtymux_input_chunks_send("", 0, _tt_chunk_cb, &rec));
   assert(rec.count == 0);

   big = malloc(big_len);
   assert(big);
   for (i = 0; i < big_len; i++) big[i] = (char)(i & 0x7f);

   memset(&rec, 0, sizeof(rec));
   assert(termtymux_input_chunks_send(big, big_len, _tt_chunk_cb, &rec));
   assert(rec.count == 2);
   assert(rec.lens[0] == TERMSRV_MAX_MSG_PAYLOAD);
   assert(rec.lens[1] == 10);
   assert(rec.total == big_len);
   assert(!memcmp(rec.bytes, big, big_len));

   memset(&rec, 0, sizeof(rec));
   rec.refuse_after_first = EINA_TRUE;
   assert(!termtymux_input_chunks_send(big, big_len, _tt_chunk_cb, &rec));
   assert(rec.count == 1);

   free(big);
   return 0;
}

/* Test: the "at"/"ats"/"atr" hand-off escape argument, and its "atn"/
 * "atns"/"atnr" new-tab variants, parse to the right name, mode and
 * new_tab flag, and malformed or invalid variants are rejected. */
int
tytest_termtymux_attach_escape_parse(void)
{
   const char *name;
   TermSrvAttachMode mode;
   Eina_Bool new_tab;

   assert(termtymux_attach_escape_parse(";work", &name, &mode, &new_tab));
   assert(!strcmp(name, "work"));
   assert(mode == TSRV_ATTACH_HIJACK);
   assert(!new_tab);

   assert(termtymux_attach_escape_parse("s;work", &name, &mode, &new_tab));
   assert(!strcmp(name, "work"));
   assert(mode == TSRV_ATTACH_SHARED);
   assert(!new_tab);

   assert(termtymux_attach_escape_parse("r;work", &name, &mode, &new_tab));
   assert(!strcmp(name, "work"));
   assert(mode == TSRV_ATTACH_READONLY);
   assert(!new_tab);

   /* new-tab variants */
   assert(termtymux_attach_escape_parse("n;work", &name, &mode, &new_tab));
   assert(!strcmp(name, "work"));
   assert(mode == TSRV_ATTACH_HIJACK);
   assert(new_tab);

   assert(termtymux_attach_escape_parse("ns;work", &name, &mode, &new_tab));
   assert(!strcmp(name, "work"));
   assert(mode == TSRV_ATTACH_SHARED);
   assert(new_tab);

   assert(termtymux_attach_escape_parse("nr;work", &name, &mode, &new_tab));
   assert(!strcmp(name, "work"));
   assert(mode == TSRV_ATTACH_READONLY);
   assert(new_tab);

   /* missing ';' */
   assert(!termtymux_attach_escape_parse("work", &name, &mode, &new_tab));
   assert(!termtymux_attach_escape_parse("nwork", &name, &mode, &new_tab));
   /* empty name */
   assert(!termtymux_attach_escape_parse(";", &name, &mode, &new_tab));
   assert(!termtymux_attach_escape_parse("n;", &name, &mode, &new_tab));
   /* unknown variant letter */
   assert(!termtymux_attach_escape_parse("x;work", &name, &mode, &new_tab));
   assert(!termtymux_attach_escape_parse("nx;work", &name, &mode, &new_tab));
   /* invalid name (path traversal) */
   assert(!termtymux_attach_escape_parse(";../x", &name, &mode, &new_tab));
   assert(!termtymux_attach_escape_parse("n;../x", &name, &mode, &new_tab));

   /* the pre-existing 'at[on/true/yes/off/false/no]' alpha command (see
    * win.c _cb_command()) must never be taken for a hand-off: none of its
    * values contain ';' */
   assert(!termtymux_attach_escape_parse("on", &name, &mode, &new_tab));
   assert(!termtymux_attach_escape_parse("true", &name, &mode, &new_tab));
   assert(!termtymux_attach_escape_parse("yes", &name, &mode, &new_tab));
   assert(!termtymux_attach_escape_parse("off", &name, &mode, &new_tab));
   assert(!termtymux_attach_escape_parse("false", &name, &mode, &new_tab));
   assert(!termtymux_attach_escape_parse("no", &name, &mode, &new_tab));
   /* a bare numeric alpha value, e.g. from a future extension */
   assert(!termtymux_attach_escape_parse("128", &name, &mode, &new_tab));

   return 0;
}

/* Test: termtymux_backlog_apply() pushes every line of a TSRV_MSG_BACKLOG
 * payload into ty's backlog, in order, through the ordinary
 * termpty_text_save_top() path. */
int
tytest_termtymux_backlog_apply(void)
{
   Termpty *ty = _tt_test_pty_new(4, 2);
   unsigned char payload[256];
   TermSrvCell line1[4], line2[4];
   uint32_t off = 0;

   assert(ty);
   termpty_backlog_size_set(ty, 10);

   memset(line1, 0, sizeof(line1));
   line1[0].codepoint = '1';
   memset(line2, 0, sizeof(line2));
   line2[0].codepoint = '2';

   assert(termsrv_backlog_line_append(payload, sizeof(payload), &off,
                                      4, line1) == 0);
   assert(termsrv_backlog_line_append(payload, sizeof(payload), &off,
                                      4, line2) == 0);

   assert(termtymux_backlog_apply(ty, payload, off));
   assert(termpty_backlog_length(ty) == 2);

   {
        const Termsave *oldest = BACKLOG_ROW_GET(ty, 2);
        const Termsave *newest = BACKLOG_ROW_GET(ty, 1);

        assert(oldest->cells[0].codepoint == '1');
        assert(newest->cells[0].codepoint == '2');
   }

   /* a line the daemon cut because it was wider than TERMSRV_MAX_COLS comes
    * as chunks, all but the last ending on a cell that flags the wrap, and
    * is one entry again */
   {
        TermSrvCell wide[6], rest[3];

        memset(wide, 0, sizeof(wide));
        memset(rest, 0, sizeof(rest));
        wide[0].codepoint = 'a';
        wide[5].codepoint = 'f';
        wide[5].att.autowrapped = 1;
        rest[0].codepoint = 'g';
        rest[2].codepoint = 'i';
        off = 0;
        assert(termsrv_backlog_line_append(payload, sizeof(payload), &off,
                                           6, wide) == 0);
        assert(termsrv_backlog_line_append(payload, sizeof(payload), &off,
                                           3, rest) == 0);
        assert(termtymux_backlog_apply(ty, payload, off));
        {
             const Termsave *joined = BACKLOG_ROW_GET(ty, 1);

             assert(joined->w == 9);
             assert(joined->cells[0].codepoint == 'a');
             assert(joined->cells[5].codepoint == 'f');
             assert(joined->cells[6].codepoint == 'g');
             assert(joined->cells[8].codepoint == 'i');
             assert(BACKLOG_ROW_GET(ty, 2)->cells[0].codepoint == '2');
        }
   }

   /* a blank line is saved like any other and does not stop the lines
    * after it */
   off = 0;
   assert(termsrv_backlog_line_append(payload, sizeof(payload), &off,
                                      0, line1) == 0);
   assert(termsrv_backlog_line_append(payload, sizeof(payload), &off,
                                      4, line2) == 0);
   assert(termtymux_backlog_apply(ty, payload, off));
   assert(BACKLOG_ROW_GET(ty, 1)->cells[0].codepoint == '2');
   assert(BACKLOG_ROW_GET(ty, 2)->w == 0);

   /* a width past TERMSRV_MAX_COLS is rejected */
   off = 0;
   assert(termsrv_backlog_line_append(payload, sizeof(payload), &off,
                                      4, line1) == 0);
   {
        uint32_t bad_cols = TERMSRV_MAX_COLS + 1;

        memcpy(payload, &bad_cols, sizeof(bad_cols));
   }
   assert(!termtymux_backlog_apply(ty, payload, off));

   termpty_free(ty);
   return 0;
}

/* Test: when the non-blocking socket cannot take an INPUT message, the
 * write hook shuts the socket down instead of dropping the input. A failed
 * send may have written part of the message, so the stream is out of step
 * (see termsrv_msg_send()); hanging up lets the fd handler read the end of
 * file and fire cb.exited, so the terminal detaches instead of silently
 * losing keystrokes. */
int
tytest_termtymux_write_hook_shutdown(void)
{
   TermTymux *ts;
   Termpty *ty;
   int sv[2];
   char buf[65536], rbuf[4096];
   ssize_t n;

   assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
   ty = _tt_test_pty_new(80, 24);
   assert(ty);
   ts = calloc(1, sizeof(*ts));
   assert(ts);
   ts->sock_fd = sv[0];
   ts->shadow_pty = ty;
   ts->chord_out = eina_binbuf_new();
   assert(ts->chord_out);
   termpty_write_hook_set(ty, _write_hook, ts);

   /* fill the socket buffer so the next send fails with EAGAIN */
   assert(fcntl(sv[0], F_SETFL, O_NONBLOCK) == 0);
   do
     n = send(sv[0], buf, sizeof(buf), MSG_NOSIGNAL);
   while (n > 0);
   assert(n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK));

   termpty_write(ty, "x", 1);
   /* the input was consumed by the hook, not queued for a pty fd */
   assert(ty->write_buffer.len == 0);

   /* the hook shut the socket down: the peer reads what was buffered,
    * then end of file */
   assert(fcntl(sv[1], F_SETFL, O_NONBLOCK) == 0);
   do
     n = recv(sv[1], rbuf, sizeof(rbuf), 0);
   while (n > 0);
   assert(n == 0);

   close(sv[1]);
   termsrv_reader_clear(&ts->reader);
   eina_binbuf_free(ts->chord_out);
   termpty_free(ty);
   free(ts);
   return 0;
}

/* Test: on RESUME the client tells the session its size again, so a
 * hijacker that left the session at another size does not stick, as the
 * inline proxy already does. */
int
tytest_termtymux_resume_resends_size(void)
{
   TermTymux *ts;
   Termpty *ty;
   int sv[2];
   TermSrvReader reader;
   void *payload;
   uint32_t size;
   int type;

   assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
   ty = _tt_test_pty_new(80, 24);
   assert(ty);
   ts = calloc(1, sizeof(*ts));
   assert(ts);
   ts->sock_fd = sv[0];
   ts->shadow_pty = ty;
   ts->paused = EINA_TRUE;

   /* the daemon sends RESUME on the client's socket */
   assert(termsrv_msg_send(sv[1], TSRV_MSG_RESUME, NULL, 0) == 0);
   assert(_cb_fd(ts, NULL) == ECORE_CALLBACK_RENEW);
   assert(ts->paused == EINA_FALSE);

   /* and the client answered with a RESIZE of its own size */
   memset(&reader, 0, sizeof(reader));
   assert(termsrv_reader_fill(&reader, sv[1]) == 0);
   type = termsrv_reader_next(&reader, &payload, &size);
   assert(type == TSRV_MSG_RESIZE);
   assert(size == sizeof(TermSrvMsgResize));
   assert(((TermSrvMsgResize *)payload)->cols == 80);
   assert(((TermSrvMsgResize *)payload)->rows == 24);
   free(payload);
   termsrv_reader_clear(&reader);

   close(sv[1]);
   termsrv_reader_clear(&ts->reader);
   termpty_free(ty);
   free(ts);
   return 0;
}

typedef struct
{
   int calls;
   Eina_Bool paused;
} Pause_Record;

static void
_record_pause(void *data, Eina_Bool paused)
{
   Pause_Record *record = data;

   record->calls++;
   record->paused = paused;
}

/* Test: PAUSE and RESUME report each transition to the pause callback. */
int
tytest_termtymux_pause_callback(void)
{
   Termpty *ty = _tt_test_pty_new(80, 24);
   TermTymux ts = { .shadow_pty = ty, .sock_fd = -1 };
   Pause_Record record = { .paused = EINA_FALSE };

   assert(ty);
   ts.cb_pause.func = _record_pause;
   ts.cb_pause.data = &record;

   assert(_msg_handle(&ts, TSRV_MSG_PAUSE, NULL, 0) == EINA_FALSE);
   assert(ts.paused == EINA_TRUE);
   assert(record.calls == 1);
   assert(record.paused == EINA_TRUE);

   assert(_msg_handle(&ts, TSRV_MSG_RESUME, NULL, 0) == EINA_FALSE);
   assert(ts.paused == EINA_FALSE);
   assert(record.calls == 2);
   assert(record.paused == EINA_FALSE);

   termpty_free(ty);
   return 0;
}

/* Test: termtymux_end_reason_get() reports TERMTYMUX_END_DETACHED for a
 * NULL ts and for a ts whose session simply went away (the default), and
 * _msg_handle() switches it to TERMTYMUX_END_EXITED on TSRV_MSG_EXIT,
 * along with the pty's pid and exit code. */
int
tytest_termtymux_end_reason(void)
{
   Termpty *ty = _tt_test_pty_new(80, 24);
   TermTymux ts = { .shadow_pty = ty, .sock_fd = -1 };
   TermSrvMsgExit msg_exit = { .exit_code = 42 };

   assert(ty);

   assert(termtymux_end_reason_get(NULL) == TERMTYMUX_END_DETACHED);
   assert(termtymux_end_reason_get(&ts) == TERMTYMUX_END_DETACHED);

   assert(_msg_handle(&ts, TSRV_MSG_EXIT, &msg_exit,
                      sizeof(msg_exit)) == EINA_TRUE);
   assert(ts.end_reason == TERMTYMUX_END_EXITED);
   assert(termtymux_end_reason_get(&ts) == TERMTYMUX_END_EXITED);
   assert(ty->pid == -1);
   assert(ty->exit_code == 42);

   termpty_free(ty);
   return 0;
}

/* Test: when the non-blocking socket cannot take the DETACH message, the
 * write hook shuts the socket down instead of leaving the user stuck in
 * the session. Same reasoning as tytest_termtymux_write_hook_shutdown()
 * for the INPUT path: a failed send may have written part of the message,
 * so hanging up lets the fd handler read EOF and fire cb.exited. */
int
tytest_termtymux_write_hook_detach_shutdown(void)
{
   TermTymux *ts;
   Termpty *ty;
   int sv[2];
   char buf[65536], rbuf[4096];
   ssize_t n;

   assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
   ty = _tt_test_pty_new(80, 24);
   assert(ty);
   ts = calloc(1, sizeof(*ts));
   assert(ts);
   ts->sock_fd = sv[0];
   ts->shadow_pty = ty;
   ts->chord_out = eina_binbuf_new();
   assert(ts->chord_out);
   termpty_write_hook_set(ty, _write_hook, ts);

   /* fill the socket buffer so the next send fails with EAGAIN */
   assert(fcntl(sv[0], F_SETFL, O_NONBLOCK) == 0);
   do
     n = send(sv[0], buf, sizeof(buf), MSG_NOSIGNAL);
   while (n > 0);
   assert(n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK));

   /* Ctrl+b d completes the chord in a single write */
   termpty_write(ty, "\x02" "d", 2);
   /* the input was consumed by the hook, not queued for a pty fd */
   assert(ty->write_buffer.len == 0);

   /* the hook shut the socket down: the peer reads what was buffered,
    * then end of file */
   assert(fcntl(sv[1], F_SETFL, O_NONBLOCK) == 0);
   do
     n = recv(sv[1], rbuf, sizeof(rbuf), 0);
   while (n > 0);
   assert(n == 0);

   close(sv[1]);
   termsrv_reader_clear(&ts->reader);
   eina_binbuf_free(ts->chord_out);
   termpty_free(ty);
   free(ts);
   return 0;
}

/* Test: termtymux_title_compose() prefixes the session name in brackets,
 * drops the title when it is empty, and returns NULL (no session to show)
 * when tymux_name is NULL or empty, whatever title is. */
int
tytest_termtymux_title_compose(void)
{
   Eina_Stringshare *title;

   title = termtymux_title_compose("work", "vim");
   assert(!strcmp(title, "[work] vim"));
   eina_stringshare_del(title);

   title = termtymux_title_compose("work", NULL);
   assert(!strcmp(title, "[work]"));
   eina_stringshare_del(title);

   title = termtymux_title_compose("work", "");
   assert(!strcmp(title, "[work]"));
   eina_stringshare_del(title);

   assert(!termtymux_title_compose(NULL, "vim"));
   assert(!termtymux_title_compose("", "vim"));
   assert(!termtymux_title_compose(NULL, NULL));
   assert(!termtymux_title_compose("", ""));

   return 0;
}

#endif /* BINARY_TYTEST */
