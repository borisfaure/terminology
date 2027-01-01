#include "private.h"

#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stddef.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include "termtymux.h"
#include "termptyops.h"
#include "backlog.h"
#include "backlog_view.h"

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

   /* One entry per entry of the daemon's backlog pages, so scrolling,
    * selection, search and the miniview work exactly as on a locally
    * spawned terminal. The daemon keeps up to a page more than its
    * scrollback before it evicts the oldest one, and the size of its pages
    * is only known from the first one that arrives: the ring is sized for
    * the largest page. The ring keeps one slot free, so it takes one more
    * to hold a whole page when the scrollback is 0. Without a config
    * (unit tests building a bare shadow pty) it is left at 0, to be sized
    * once by the test. */
   ty->backlog_external_only = 1;
   if (config)
     termpty_backlog_size_set(ty, config->scrollback +
                              TERMSRV_BACKLOG_ENTRIES_MAX + 1);

   return ty;
}

/* ── sending ────────────────────────────────────────────────────────── */

/* What control messages may queue up before the daemon is deemed stuck,
 * the bound tymuxd puts on a client that does not keep up. Input is not
 * bounded, see _input_send(). */
#define OUT_QUEUE_MAX (1u << 20)

/* How long the queue may wait without the daemon taking any of it before
 * it is deemed stuck. Not a constant so that the tests can shorten it. */
static double _out_stuck_timeout = 20.0;

static size_t
_out_length(const TermTymux *ts)
{
   return ts->out ? eina_binbuf_length_get(ts->out) : 0;
}

static size_t
_input_length(const TermTymux *ts)
{
   return ts->input ? eina_binbuf_length_get(ts->input) - ts->input_off : 0;
}

/* Returns how many bytes of iov the socket took without blocking, or -1 if
 * the connection failed. */
static ssize_t
_sock_write(int fd, struct iovec *iov, size_t iov_count)
{
   struct msghdr msg = { .msg_iov = iov, .msg_iovlen = iov_count };
   ssize_t n;

   do
     n = sendmsg(fd, &msg, MSG_DONTWAIT | MSG_NOSIGNAL);
   while (n < 0 && errno == EINTR);
   if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
     return 0;
   return n;
}

static void
_send_error_log(const TermTymux *ts, int err)
{
   /* the daemon hung up: the end of the stream reports it */
   if (err == EPIPE || err == ECONNRESET)
     DBG("termtymux: tymuxd for '%s' hung up: %s", ts->name, strerror(err));
   else
     ERR("termtymux: send to tymuxd for '%s': %s", ts->name, strerror(err));
}

/* Drops the input not framed yet: the daemon reads nothing after DETACH */
static void
_input_drop(TermTymux *ts)
{
   if (ts->input) eina_binbuf_reset(ts->input);
   ts->input_off = 0;
}

static void
_out_clear(TermTymux *ts)
{
   if (ts->out) eina_binbuf_reset(ts->out);
   _input_drop(ts);
   if (ts->out_timer)
     {
        ecore_timer_del(ts->out_timer);
        ts->out_timer = NULL;
     }
}

/* Stops sending and makes the main loop see the end of the stream, where
 * _cb_fd() detaches: this may run within a callback whose caller still
 * holds ts, so it must not fire cb.exited itself. The daemon sees the
 * client go as well. */
static void
_send_fail(TermTymux *ts)
{
   ts->send_failed = EINA_TRUE;
   _out_clear(ts);
   shutdown(ts->sock_fd, SHUT_RDWR);
   if (ts->handler)
     ecore_main_fd_handler_active_set(ts->handler,
                                      ECORE_FD_READ | ECORE_FD_ERROR);
}

static Eina_Bool _out_send(TermTymux *ts, Eina_Bool *progress);

static Eina_Bool
_cb_out_stuck(void *data)
{
   TermTymux *ts = data;
   Eina_Bool progress = EINA_FALSE;

   ts->out_timer = NULL;
   /* the socket may have taken more since the write callback last ran */
   if (!_out_send(ts, &progress) || progress)
     return ECORE_CALLBACK_CANCEL;
   ERR("termtymux: tymuxd for '%s' took nothing for %.0f s, detaching",
       ts->name, _out_stuck_timeout);
   _send_fail(ts);
   return ECORE_CALLBACK_CANCEL;
}

/* Watches for the socket to take what waits, and for the daemon to stop
 * taking it */
static void
_out_watch(TermTymux *ts)
{
   Eina_Bool waiting = _out_length(ts) > 0 || _input_length(ts) > 0;

   if (ts->handler)
     ecore_main_fd_handler_active_set(ts->handler,
                                      ECORE_FD_READ | ECORE_FD_ERROR |
                                      (waiting ? ECORE_FD_WRITE : 0));
   if (!waiting && ts->out_timer)
     {
        ecore_timer_del(ts->out_timer);
        ts->out_timer = NULL;
     }
   else if (waiting && !ts->out_timer)
     ts->out_timer = ecore_timer_add(_out_stuck_timeout, _cb_out_stuck, ts);
}

/* Queues the bytes of iov past the first skip ones */
static Eina_Bool
_out_append(TermTymux *ts, const struct iovec *iov, size_t iov_count,
            size_t skip)
{
   size_t i;

   if (!ts->out)
     ts->out = eina_binbuf_new();
   if (!ts->out)
     goto fail;
   for (i = 0; i < iov_count; i++)
     {
        if (skip >= iov[i].iov_len)
          {
             skip -= iov[i].iov_len;
             continue;
          }
        if (!eina_binbuf_append_length(ts->out,
                                       (const unsigned char *)iov[i].iov_base +
                                       skip, iov[i].iov_len - skip))
          goto fail;
        skip = 0;
     }
   return EINA_TRUE;

fail:
   ERR("termtymux: out of memory queuing for tymuxd for '%s'", ts->name);
   _send_fail(ts);
   return EINA_FALSE;
}

/* Frames unframed input into INPUT messages while the queue holds less
 * than a message's worth, so that control messages queued meanwhile do not
 * wait behind all of a paste. */
static Eina_Bool
_input_frame(TermTymux *ts)
{
   size_t len;

   while ((len = _input_length(ts)) > 0 &&
          _out_length(ts) < TERMSRV_MAX_MSG_PAYLOAD)
     {
        TermSrvMsgHdr hdr = { .type = TSRV_MSG_INPUT,
                              .size = MIN(len, TERMSRV_MAX_MSG_PAYLOAD) };
        struct iovec iov[2] = {
             { .iov_base = &hdr, .iov_len = sizeof(hdr) },
             { .iov_base = (void *)(eina_binbuf_string_get(ts->input) +
                                    ts->input_off),
               .iov_len = hdr.size },
        };

        if (!_out_append(ts, iov, 2, 0))
          return EINA_FALSE;
        ts->input_off += hdr.size;
     }
   if (ts->input_off > 0 &&
       ts->input_off >= eina_binbuf_length_get(ts->input) / 2)
     {
        eina_binbuf_remove(ts->input, 0, ts->input_off);
        ts->input_off = 0;
     }
   return EINA_TRUE;
}

/* Sends what waits, as much as the socket takes, and watches for it to
 * take more. *progress tells whether it took any. Returns EINA_FALSE if
 * the connection failed. */
static Eina_Bool
_out_send(TermTymux *ts, Eina_Bool *progress)
{
   *progress = EINA_FALSE;
   for (;;)
     {
        struct iovec iov;
        ssize_t n;

        if (!_input_frame(ts))
          return EINA_FALSE;
        iov.iov_len = _out_length(ts);
        if (iov.iov_len == 0)
          break;
        iov.iov_base = (void *)eina_binbuf_string_get(ts->out);
        n = _sock_write(ts->sock_fd, &iov, 1);
        if (n < 0)
          {
             _send_error_log(ts, errno);
             _send_fail(ts);
             return EINA_FALSE;
          }
        if (n == 0)
          break;
        eina_binbuf_remove(ts->out, 0, (size_t)n);
        *progress = EINA_TRUE;
     }
   if (*progress && ts->out_timer)
     ecore_timer_reset(ts->out_timer);
   _out_watch(ts);
   return EINA_TRUE;
}

static Eina_Bool
_out_flush(TermTymux *ts)
{
   Eina_Bool progress;

   return _out_send(ts, &progress);
}

/* Sends a message, or queues what the socket does not take of it, behind
 * which every later message waits so that the daemon reads them whole and
 * in order. A bounded message is refused once OUT_QUEUE_MAX bytes wait.
 * Returns EINA_TRUE once the message is sent or queued, and EINA_FALSE if
 * nothing can be sent any more: the session then detaches from the main
 * loop. */
static Eina_Bool
_msg_write(TermTymux *ts, TermSrvMsgType type,
           const void *payload, uint32_t size, Eina_Bool bounded)
{
   TermSrvMsgHdr hdr = { .type = type, .size = payload ? size : 0 };
   struct iovec iov[2] = {
        { .iov_base = &hdr, .iov_len = sizeof(hdr) },
        { .iov_base = (void *)payload, .iov_len = hdr.size },
   };
   size_t iov_count = hdr.size ? 2 : 1;
   size_t queued, sent = 0, total = sizeof(hdr) + hdr.size;

   if (ts->sock_fd < 0 || ts->send_failed)
     return EINA_FALSE;
   queued = _out_length(ts);
   /* only when nothing is queued, or this message would overtake it */
   if (queued == 0)
     {
        ssize_t n = _sock_write(ts->sock_fd, iov, iov_count);

        if (n < 0)
          {
             _send_error_log(ts, errno);
             _send_fail(ts);
             return EINA_FALSE;
          }
        sent = (size_t)n;
        if (sent == total)
          return EINA_TRUE;
     }
   if (bounded && queued + total - sent > OUT_QUEUE_MAX)
     {
        ERR("termtymux: tymuxd for '%s' does not take what we send, "
            "detaching", ts->name);
        _send_fail(ts);
        return EINA_FALSE;
     }
   if (!_out_append(ts, iov, iov_count, sent))
     return EINA_FALSE;
   _out_watch(ts);
   return EINA_TRUE;
}

static Eina_Bool
_msg_send(TermTymux *ts, TermSrvMsgType type,
          const void *payload, uint32_t size)
{
   return _msg_write(ts, type, payload, size, EINA_TRUE);
}

/* Sends input after the input before it. It is never refused for its
 * size, as a local pty's write buffer is not either, so that a paste is
 * never cut: what cannot be framed yet waits in ts->input, and goes out as
 * the daemon takes the rest. */
static Eina_Bool
_input_send(TermTymux *ts, const char *buf, size_t len)
{
   if (ts->sock_fd < 0 || ts->send_failed)
     return EINA_FALSE;
   while (len > 0 && _input_length(ts) == 0 &&
          _out_length(ts) < TERMSRV_MAX_MSG_PAYLOAD)
     {
        uint32_t chunk = MIN(len, TERMSRV_MAX_MSG_PAYLOAD);

        if (!_msg_write(ts, TSRV_MSG_INPUT, buf, chunk, EINA_FALSE))
          return EINA_FALSE;
        buf += chunk;
        len -= chunk;
     }
   if (len == 0)
     return EINA_TRUE;
   if (!ts->input)
     ts->input = eina_binbuf_new();
   if (!ts->input ||
       !eina_binbuf_append_length(ts->input, (const unsigned char *)buf, len))
     {
        ERR("termtymux: out of memory queuing input for tymuxd for '%s'",
            ts->name);
        _send_fail(ts);
        return EINA_FALSE;
     }
   _out_watch(ts);
   return EINA_TRUE;
}

/* ── backlog pages ──────────────────────────────────────────────────── */

static Eina_Bool
_page_id_send(TermTymux *ts, TermSrvMsgType type, uint32_t id)
{
   TermSrvMsgBacklogPageId msg = { id };

   return _msg_send(ts, type, &msg, sizeof(msg));
}

static Eina_Bool
_backlog_page_request(void *data, uint32_t page_id)
{
   return _page_id_send(data, TSRV_MSG_BACKLOG_PAGE_REQ, page_id);
}

/* The daemon does not count our hold on a page it evicted any more */
static void
_backlog_page_release(void *data, uint32_t page_id)
{
   TermTymux *ts = data;

   if (page_id >= ts->backlog_first_id)
     _page_id_send(ts, TSRV_MSG_BACKLOG_PAGE_RELEASE, page_id);
}

static Eina_Bool
_backlog_map_request(void *data, uint32_t first, uint32_t count)
{
   TermTymux *ts = data;
   TermSrvMsgBacklogMapReq req = { first, count };

   return _msg_send(ts, TSRV_MSG_BACKLOG_MAP_REQ, &req, sizeof(req));
}

static const BacklogViewSource _backlog_source =
{
   _backlog_page_request,
   _backlog_page_release,
   _backlog_map_request
};

/* The daemon holds the pages [first_id, first_id + count), the last one
 * being the head. */
static void
_backlog_range_set(TermTymux *ts, uint32_t first_id, uint32_t count)
{
   ts->backlog_first_id = first_id;
   backlog_view_range_set(ts->view, first_id, count);
}
#define PAGE_HEADER_SIZE_MAX (1u << 20)

/* Whether hdr, read from the first bytes of a memfd of file_size bytes, is
 * the header of backlog page id that the cells can be trusted to follow. */
static Eina_Bool
_page_header_valid(const TermSrvBacklogPage *hdr, uint32_t id,
                   uint64_t file_size)
{
   if (hdr->magic != TERMSRV_BACKLOG_MAGIC ||
       hdr->version != TERMSRV_BACKLOG_VERSION ||
       hdr->page_id != id)
     return EINA_FALSE;
   if (hdr->entries_per_page < TERMSRV_BACKLOG_ENTRIES_MIN ||
       hdr->entries_per_page > TERMSRV_BACKLOG_ENTRIES_MAX)
     return EINA_FALSE;
   if (hdr->header_size % TERMSRV_BACKLOG_HEADER_ALIGN ||
       hdr->header_size > PAGE_HEADER_SIZE_MAX ||
       hdr->header_size <
       termsrv_backlog_header_size(hdr->entries_per_page,
                                   TERMSRV_BACKLOG_HEADER_ALIGN))
     return EINA_FALSE;
   return file_size == termsrv_backlog_page_size(hdr->header_size);
}

static Eina_Bool
_fd_shrink_sealed(int fd)
{
   int seals = fcntl(fd, F_GET_SEALS);

   return (seals >= 0) && (seals & F_SEAL_SHRINK);
}

/* Maps the memfd of page id, NULL if it is not a backlog page or if its
 * size is not sealed, as a peer could then truncate it under the mapping
 * and make us raise SIGBUS. The geometry of the page is returned in
 * *header_size and *entries_per_page. */
static TermSrvBacklogPage *
_page_map(uint32_t id, int fd, uint32_t *header_size,
          uint32_t *entries_per_page)
{
   TermSrvBacklogPage *mapped, hdr;
   struct stat st;

   if (fstat(fd, &st) < 0 ||
       !_fd_shrink_sealed(fd) ||
       pread(fd, &hdr, sizeof(hdr), 0) != (ssize_t)sizeof(hdr) ||
       !_page_header_valid(&hdr, id, st.st_size))
     {
        ERR("termtymux: page %u is not a backlog page", id);
        return NULL;
     }
   mapped = mmap(NULL, st.st_size, PROT_READ, MAP_SHARED, fd, 0);
   if (mapped == MAP_FAILED)
     {
        ERR("termtymux: mmap page %u: %s", id, strerror(errno));
        return NULL;
     }
   *header_size = hdr.header_size;
   *entries_per_page = hdr.entries_per_page;
   return mapped;
}

static void
_page_received(TermTymux *ts, const void *payload, uint32_t size, int fd)
{
   Termpty *ty = ts->shadow_pty;
   TermSrvBacklogPage *mapped = NULL;
   uint32_t id, header_size = 0, entries_per_page = 0;

   if (size != sizeof(TermSrvMsgBacklogPageId))
     {
        if (fd >= 0) close(fd);
        return;
     }
   id = ((const TermSrvMsgBacklogPageId *)payload)->page_id;
   if (fd < 0)
     {
        /* the daemon could not export the page */
        backlog_view_page_set(ts->view, id, NULL, 0);
        return;
     }
   if (backlog_view_page_find(ts->view, id))
     mapped = _page_map(id, fd, &header_size, &entries_per_page);
   close(fd);
   if (!mapped)
     {
        /* not asked again before the next NOTIFY or viewport move */
        _page_id_send(ts, TSRV_MSG_BACKLOG_PAGE_RELEASE, id);
        backlog_view_page_set(ts->view, id, NULL, 0);
        return;
     }
   backlog_view_page_set(ts->view, id, mapped,
                         termsrv_backlog_page_size(header_size));
   if (backlog_view_sync(ts->view) && ty->cb.change.func)
     ty->cb.change.func(ty->cb.change.data);
}

static void
_map_received(TermTymux *ts, const void *payload, uint32_t size)
{
   Termpty *ty = ts->shadow_pty;

   backlog_view_map_set(ts->view, payload, size);
   if (backlog_view_sync(ts->view) && ty->cb.change.func)
     ty->cb.change.func(ty->cb.change.data);
}

/* ── wire protocol client ───────────────────────────────────────────── */

static Eina_Bool
_write_chunk_send(void *data, const char *buf, int len)
{
   return _input_send(data, buf, (size_t)len);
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
          * this same call is not forwarded either, nor is the input still
          * waiting to be framed. The daemon drops this
          * client once it sees DETACH (termd_tymux.c
          * _client_msg_handle()) instead of answering, so the detach is
          * only complete once the socket closes: _cb_fd() then sees EOF
          * and fires cb.exited with end_reason left at its default,
          * TERMTYMUX_END_DETACHED. */
         _input_drop(ts);
         _msg_send(ts, TSRV_MSG_DETACH, NULL, 0);
         break;
      case TERMTYMUX_INPUT_DROP:
         /* termio shows the pause overlay (cb_pause, wired in termio.c);
          * the frames the daemon still sends keep being shown underneath
          * it. */
         break;
      case TERMTYMUX_INPUT_FORWARD:
         termtymux_input_chunks_send(
            (const char *)eina_binbuf_string_get(ts->chord_out),
            (int)eina_binbuf_length_get(ts->chord_out),
            _write_chunk_send, ts);
         break;
     }
   return EINA_TRUE;
}

/* Returns EINA_TRUE for TSRV_MSG_EXIT: the caller must stop reading (no
 * more messages are coming) and call _fire_exited(), which may free ts.
 * fd, the descriptor that came with the message or -1, is taken over. */
static Eina_Bool
_msg_handle(TermTymux *ts, int type, void *payload, uint32_t size, int fd)
{
   Termpty *ty = ts->shadow_pty;

   switch (type)
     {
      case TSRV_MSG_NOTIFY:
        {
           const TermSrvMsgNotify *notify = payload;
           TermSrvFrame frame;
           Eina_Bool changed = EINA_FALSE;

           if (size < offsetof(TermSrvMsgNotify, reserved))
             break;
           if (size >= sizeof(TermSrvMsgNotify))
             {
                _backlog_range_set(ts, notify->first_page_id,
                                   notify->page_count);
                changed = backlog_view_sync(ts->view);
             }
           if ((termtymux_frame_read(ts->shm, &frame, &ts->frame_cells,
                                     &ts->frame_cells_cap) == 0) &&
               termtymux_frame_apply(ty, &frame, ts->frame_cells))
             {
                termtymux_modes_apply(ty, notify);
                changed = EINA_TRUE;
             }
           if (changed && ty->cb.change.func)
             ty->cb.change.func(ty->cb.change.data);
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
      case TSRV_MSG_BACKLOG_PAGE:
        _page_received(ts, payload, size, fd);
        fd = -1;
        break;
      case TSRV_MSG_BACKLOG_MAP:
        _map_received(ts, payload, size);
        break;
      case TSRV_MSG_BELL:
        if (ty->cb.bell.func) ty->cb.bell.func(ty->cb.bell.data);
        break;
      case TSRV_MSG_EXIT:
        ty->pid = -1;
        ts->end_reason = TERMTYMUX_END_EXITED;
        if (size == sizeof(TermSrvMsgExit))
          ty->exit_code = ((TermSrvMsgExit *)payload)->exit_code;
        if (fd >= 0) close(fd);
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
   if (fd >= 0) close(fd);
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
   /* nothing is sent to the daemon any more, page releases included */
   backlog_view_source_lost(ts->view);
   _out_clear(ts);
   if (ts->sock_fd >= 0)
     {
        close(ts->sock_fd);
        ts->sock_fd = -1;
     }
   if (func) func(cb_data);
}

static Eina_Bool
_cb_fd(void *data, Ecore_Fd_Handler *handler)
{
   TermTymux *ts = data;
   void *payload;
   uint32_t size;
   int type, fd;

   /* a failed flush ends the stream: the read below then detaches */
   if (ecore_main_fd_handler_active_get(handler, ECORE_FD_WRITE))
     _out_flush(ts);
   if (!ecore_main_fd_handler_active_get(handler, ECORE_FD_READ |
                                         ECORE_FD_ERROR))
     return ECORE_CALLBACK_RENEW;
   if (termsrv_reader_fill(&ts->reader, ts->sock_fd) < 0)
     {
        ts->shadow_pty->pid = -1;
        _fire_exited(ts);
        return ECORE_CALLBACK_CANCEL;
     }
   while ((type = termsrv_reader_next_fd(&ts->reader, &payload, &size,
                                         &fd)) > 0)
     {
        Eina_Bool exited = _msg_handle(ts, type, payload, size, fd);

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
   ts->view = backlog_view_new(ty, &_backlog_source, ts);
   if (!ts->chord_out || !ts->view)
     {
        backlog_view_free(ts->view);
        eina_binbuf_free(ts->chord_out);
        free(ts);
        termpty_free(ty);
        munmap(shm, TERMSRV_SHM_TOTAL_SIZE);
        close(sock);
        return NULL;
     }
   ts->sock_fd = sock;
   ts->shm = shm;
   ts->shadow_pty = ty;
   ty->backlog_view = ts->view;
   ts->shell_pid = (attached.shell_pid > 0) ? (pid_t)attached.shell_pid : -1;

   termpty_write_hook_set(ty, _write_hook, ts);

   flags = fcntl(sock, F_GETFL, 0);
   if (flags < 0 || fcntl(sock, F_SETFL, flags | O_NONBLOCK) < 0)
     WRN("termtymux: could not set O_NONBLOCK: %s", strerror(errno));

   ts->handler = ecore_main_fd_handler_add(sock, ECORE_FD_READ | ECORE_FD_ERROR,
                                           _cb_fd, ts, NULL, NULL);
   if (!ts->handler)
     {
        backlog_view_free(ts->view);
        eina_binbuf_free(ts->chord_out);
        free(ts);
        termpty_free(ty);
        munmap(shm, TERMSRV_SHM_TOTAL_SIZE);
        close(sock);
        return NULL;
     }

   ts->name = eina_stringshare_add(name);
   _backlog_range_set(ts, attached.first_page_id, attached.page_count);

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
        /* one last chance for what is framed, the daemon taking an
         * unfinished message cut by the close as a hang-up */
        _input_drop(ts);
        if (_msg_send(ts, TSRV_MSG_DETACH, NULL, 0))
          _out_flush(ts);
        close(ts->sock_fd);
        ts->sock_fd = -1;
     }
   _out_clear(ts);
   if (ts->out) eina_binbuf_free(ts->out);
   if (ts->input) eina_binbuf_free(ts->input);
   if (ts->shm) munmap(ts->shm, TERMSRV_SHM_TOTAL_SIZE);
   backlog_view_free(ts->view);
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
   _msg_send(ts, TSRV_MSG_RESIZE, &resize, sizeof(resize));
}

#if defined(BINARY_TYTEST)

#include <assert.h>
#include <sys/ioctl.h>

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

/* Gives page the mapping that _tt_page_sized_new() made. */
static void
_tt_page_attach(BacklogViewPage *page, TermSrvBacklogPage *mapped)
{
   page->mapped = mapped;
   page->map_size = termsrv_backlog_page_size(mapped->header_size);
   page->mapped_size = page->map_size;
   page->header_size = mapped->header_size;
   page->entries_per_page = mapped->entries_per_page;
}

/* A page image as the daemon would publish it, n entries of widths[] cells,
 * entry k starting with the codepoint first + k. Anonymous memory rather
 * than heap, as the view unmaps a page it drops. */
static TermSrvBacklogPage *
_tt_page_sized_new(uint32_t id, uint32_t n, const uint32_t *widths,
                   Eina_Unicode first, uint32_t entries_per_page)
{
   TermSrvBacklogPage *page;
   Termcell *cells;
   uint32_t k, off = 0;
   uint32_t header_size = termsrv_backlog_header_size(entries_per_page, 4096);

   page = mmap(NULL, termsrv_backlog_page_size(header_size),
               PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
   assert(page != MAP_FAILED);
   cells = (Termcell *)((char *)page + header_size);
   page->magic = TERMSRV_BACKLOG_MAGIC;
   page->version = TERMSRV_BACKLOG_VERSION;
   page->page_id = id;
   page->header_size = header_size;
   page->entries_per_page = entries_per_page;
   for (k = 0; k < n; k++)
     {
        termsrv_backlog_entry_off(page)[k] = off;
        if (widths[k] > 0)
          cells[off].codepoint = first + k;
        atomic_store(&termsrv_backlog_entry_w(page, entries_per_page)[k],
                      widths[k]);
        off += widths[k];
     }
   atomic_store(&page->num_entries, n);
   return page;
}

/* ts talks to *peer, a socket the test reads what ts sends from */
static void
_tt_tymux_connect(TermTymux *ts, int *peer)
{
   int sv[2];

   assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) == 0);
   assert(fcntl(sv[1], F_SETFL, O_NONBLOCK) == 0);
   ts->sock_fd = sv[0];
   *peer = sv[1];
}

/* How many messages of type ts sent since the last call, the payload of the
 * last one copied to last (of size bytes) if not NULL. */
static int
_tt_sent(int peer, int type, void *last, size_t size)
{
   TermSrvReader reader = { 0 };
   void *payload;
   uint32_t got;
   int t, n = 0;

   assert(termsrv_reader_fill(&reader, peer) == 0 || reader.eof);
   while ((t = termsrv_reader_next(&reader, &payload, &got)) > 0)
     {
        if (t == type)
          {
             n++;
             if (last)
               {
                  assert(got == size);
                  memcpy(last, payload, size);
               }
          }
        free(payload);
     }
   termsrv_reader_clear(&reader);
   return n;
}

/* Test: a shadow pty's backlog keeps its size and its entries: resizing
 * the screen neither pulls the newest entry back nor saves rows into it. */
int
tytest_termtymux_backlog_external_only(void)
{
   static Termcell cells[4];
   Termpty *ty = _tt_test_pty_new(4, 2);
   int x, y;

   assert(ty);
   assert(ty->backlog_external_only);
   termpty_backlog_size_set(ty, 8);
   termpty_backlog_size_set(ty, 100);
   assert(ty->backsize == 8);

   for (x = 0; x < 4; x++)
     cells[x].codepoint = 'a' + x;
   /* continued on the screen */
   cells[3].att.autowrapped = 1;
   termpty_backlog_external_push(ty, cells, 4);
   for (y = 0; y < 2; y++)
     for (x = 0; x < 4; x++)
       TERMPTY_SCREEN(ty, x, y).codepoint = 'x';
   ty->cursor_state.cy = 1;

   termpty_resize(ty, 3, 1);
   assert(BACKLOG_ROW_GET(ty, 1)->cells == cells);
   assert(BACKLOG_ROW_GET(ty, 1)->w == 4);
   assert(BACKLOG_ROW_GET(ty, 2)->cells == NULL);

   termpty_free(ty);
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

   /* the daemon sends RESUME */
   assert(!_msg_handle(ts, TSRV_MSG_RESUME, NULL, 0, -1));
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

   assert(_msg_handle(&ts, TSRV_MSG_PAUSE, NULL, 0, -1) == EINA_FALSE);
   assert(ts.paused == EINA_TRUE);
   assert(record.calls == 1);
   assert(record.paused == EINA_TRUE);

   assert(_msg_handle(&ts, TSRV_MSG_RESUME, NULL, 0, -1) == EINA_FALSE);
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
                      sizeof(msg_exit), -1) == EINA_TRUE);
   assert(ts.end_reason == TERMTYMUX_END_EXITED);
   assert(termtymux_end_reason_get(&ts) == TERMTYMUX_END_EXITED);
   assert(ty->pid == -1);
   assert(ty->exit_code == 42);

   termpty_free(ty);
   return 0;
}

/* Test: when the non-blocking socket cannot take the DETACH message, the
 * write hook queues it instead of losing it, so the user is not left
 * stuck in the session: the message goes out when the socket drains. */
int
tytest_termtymux_write_hook_detach_shutdown(void)
{
   TermTymux *ts;
   Termpty *ty;
   int sv[2];
   char buf[65536];
   ssize_t n;

   ecore_init();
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

   /* the socket being full, the hook queued the DETACH: it is not lost */
   assert(_out_length(ts) > 0);

   close(sv[1]);
   termsrv_reader_clear(&ts->reader);
   eina_binbuf_free(ts->chord_out);
   termpty_free(ty);
   _out_clear(ts);
   close(sv[0]);
   if (ts->out) eina_binbuf_free(ts->out);
   free(ts);
   ecore_shutdown();
   return 0;
}

/* A memfd holding a backlog page header with the given fields, of
 * file_size bytes. */
static int
_tt_page_memfd_new(uint32_t id, uint32_t header_size, uint32_t entries,
                   size_t file_size)
{
   TermSrvBacklogPage hdr = { 0 };
   int fd = memfd_create("tt-page", MFD_CLOEXEC | MFD_ALLOW_SEALING);

   assert(fd >= 0);
   assert(ftruncate(fd, file_size) == 0);
   hdr.magic = TERMSRV_BACKLOG_MAGIC;
   hdr.version = TERMSRV_BACKLOG_VERSION;
   hdr.page_id = id;
   hdr.header_size = header_size;
   hdr.entries_per_page = entries;
   assert(pwrite(fd, &hdr, sizeof(hdr), 0) == (ssize_t)sizeof(hdr));
   assert(fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW) == 0);
   return fd;
}

/* Test: the geometry of a page comes from its header, which is refused
 * unless it is consistent with itself and with the size of the memfd. */
int
tytest_termtymux_backlog_header_checks(void)
{
   const struct
   {
      uint32_t header_size, entries;
      size_t   file_size;
      Eina_Bool valid;
   } cases[] = {
      { 4096, 128, termsrv_backlog_page_size(4096), EINA_TRUE },
      { 4096, 64, termsrv_backlog_page_size(4096), EINA_TRUE },
      { 36864, 4096, termsrv_backlog_page_size(36864), EINA_TRUE },
      /* bigger than needed, still a multiple of the page */
      { 8192, 128, termsrv_backlog_page_size(8192), EINA_TRUE },
      { 4096, 63, termsrv_backlog_page_size(4096), EINA_FALSE },
      { 4096, 0, termsrv_backlog_page_size(4096), EINA_FALSE },
      { 36864, 4097, termsrv_backlog_page_size(36864), EINA_FALSE },
      { 4100, 128, termsrv_backlog_page_size(4100), EINA_FALSE },
      { 0, 128, termsrv_backlog_page_size(0), EINA_FALSE },
      /* the entries do not fit in the header */
      { 4096, 1024, termsrv_backlog_page_size(4096), EINA_FALSE },
      { (1u << 20) + 4096, 128, termsrv_backlog_page_size((1u << 20) + 4096),
        EINA_FALSE },
      /* the memfd is not the size the header says */
      { 4096, 128, termsrv_backlog_page_size(4096) - 1, EINA_FALSE },
      { 4096, 128, termsrv_backlog_page_size(4096) + 4096, EINA_FALSE },
      { 4096, 128, 4096, EINA_FALSE },
   };
   Termpty *ty = _tt_test_pty_new(10, 2);
   TermSrvMsgBacklogPageId reply = { 0 };
   BacklogViewPage *page;
   TermTymux ts;
   unsigned int i;
   int peer;

   assert(ty);
   termpty_backlog_size_set(ty, 32);
   memset(&ts, 0, sizeof(ts));
   ts.shadow_pty = ty;
   ts.view = backlog_view_new(ty, &_backlog_source, &ts);
   assert(ts.view);
   _tt_tymux_connect(&ts, &peer);
   for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
     {
        uint32_t header_size = 0, entries = 0;
        TermSrvBacklogPage *mapped;
        int fd = _tt_page_memfd_new(0, cases[i].header_size,
                                    cases[i].entries, cases[i].file_size);

        mapped = _page_map(0, fd, &header_size, &entries);
        assert((mapped != NULL) == cases[i].valid);
        if (mapped)
          {
             assert(header_size == cases[i].header_size);
             assert(entries == cases[i].entries);
             munmap(mapped, cases[i].file_size);
          }
        close(fd);
     }

   /* a refused page is marked, and not asked for again */
   _backlog_range_set(&ts, 0, 1);
   page = backlog_view_page_find(ts.view, 0);
   reply.page_id = 0;
   _page_received(&ts, &reply, sizeof(reply),
                  _tt_page_memfd_new(0, 4096, 63,
                                     termsrv_backlog_page_size(4096)));
   assert(page->failed && !page->mapped);
   _tt_sent(peer, TSRV_MSG_BACKLOG_PAGE_RELEASE, NULL, 0);

   /* another page's id in the header */
   page->failed = EINA_FALSE;
   _page_received(&ts, &reply, sizeof(reply),
                  _tt_page_memfd_new(3, 4096, 128,
                                     termsrv_backlog_page_size(4096)));
   assert(page->failed && !page->mapped);

   /* widths for more entries than the page the daemon then exports holds */
   page->failed = EINA_FALSE;
   page->widths = calloc(100, sizeof(uint32_t));
   page->num_widths = 100;
   _page_received(&ts, &reply, sizeof(reply),
                  _tt_page_memfd_new(0, 4096, 64,
                                     termsrv_backlog_page_size(4096)));
   assert(page->failed && !page->mapped);
   assert(page->widths && page->num_widths == 100);

   /* as many as it holds is fine */
   page->failed = EINA_FALSE;
   page->num_widths = 64;
   _page_received(&ts, &reply, sizeof(reply),
                  _tt_page_memfd_new(0, 4096, 64,
                                     termsrv_backlog_page_size(4096)));
   assert(!page->failed && page->mapped);
   assert(page->entries_per_page == 64);

   backlog_view_free(ts.view);
   close(ts.sock_fd);
   close(peer);
   termpty_free(ty);
   return 0;
}

/* Test: a page memfd that a peer can still shrink or grow is refused and
 * marked failed, as touching its mapping could then raise SIGBUS. */
int
tytest_termtymux_backlog_unsealed_refused(void)
{
   TermSrvBacklogPage hdr = { 0 };
   TermSrvMsgBacklogPageId reply = { 0 };
   const struct
   {
      unsigned int flags, seals;
      Eina_Bool    accepted;
   } cases[] = {
      { 0, 0, EINA_FALSE },
      { MFD_ALLOW_SEALING, 0, EINA_FALSE },
      { MFD_ALLOW_SEALING, F_SEAL_GROW, EINA_FALSE },
      { MFD_ALLOW_SEALING, F_SEAL_SHRINK, EINA_TRUE },
      { MFD_ALLOW_SEALING, F_SEAL_SHRINK | F_SEAL_GROW, EINA_TRUE },
   };
   Termpty *ty = _tt_test_pty_new(10, 2);
   BacklogViewPage *page;
   TermTymux ts;
   unsigned int i;
   int peer;

   assert(ty);
   termpty_backlog_size_set(ty, 32);
   memset(&ts, 0, sizeof(ts));
   ts.shadow_pty = ty;
   ts.view = backlog_view_new(ty, &_backlog_source, &ts);
   assert(ts.view);
   _tt_tymux_connect(&ts, &peer);
   hdr.magic = TERMSRV_BACKLOG_MAGIC;
   hdr.version = TERMSRV_BACKLOG_VERSION;
   hdr.page_id = 0;
   hdr.header_size = 4096;
   hdr.entries_per_page = 128;
   /* a plain file, which no peer sealed: on tmpfs it reports F_SEAL_SEAL,
    * elsewhere it cannot be sealed at all */
   {
      char path[] = "/tmp/tt-page-XXXXXX";
      int fd = mkstemp(path), seals;

      assert(fd >= 0);
      unlink(path);
      assert(ftruncate(fd, termsrv_backlog_page_size(4096)) == 0);
      assert(pwrite(fd, &hdr, sizeof(hdr), 0) == (ssize_t)sizeof(hdr));
      seals = fcntl(fd, F_GET_SEALS);
      assert(seals < 0 || !(seals & F_SEAL_SHRINK));
      _backlog_range_set(&ts, 0, 1);
      page = backlog_view_page_find(ts.view, 0);
      page->failed = EINA_FALSE;
      _page_received(&ts, &reply, sizeof(reply), fd);
      assert(page->failed && !page->mapped);
      _tt_sent(peer, TSRV_MSG_BACKLOG_PAGE_RELEASE, NULL, 0);
   }

   for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
     {
        int fd = memfd_create("tt-page", MFD_CLOEXEC | cases[i].flags);

        assert(fd >= 0);
        assert(ftruncate(fd, termsrv_backlog_page_size(4096)) == 0);
        assert(pwrite(fd, &hdr, sizeof(hdr), 0) == (ssize_t)sizeof(hdr));
        if (cases[i].seals)
          assert(fcntl(fd, F_ADD_SEALS, cases[i].seals) == 0);
        _backlog_range_set(&ts, 0, 1);
        page = backlog_view_page_find(ts.view, 0);
        page->failed = EINA_FALSE;
        _page_received(&ts, &reply, sizeof(reply), fd);
        assert(page->failed == !cases[i].accepted);
        assert((page->mapped != NULL) == cases[i].accepted);
        if (!cases[i].accepted)
          _tt_sent(peer, TSRV_MSG_BACKLOG_PAGE_RELEASE, NULL, 0);
     }

   backlog_view_free(ts.view);
   close(ts.sock_fd);
   close(peer);
   termpty_free(ty);
   return 0;
}

/* Test: the ring of the shadow pty holds the scrollback and a page of the
 * largest size the daemon can make, as the size of its pages is only known
 * once one arrives. */
int
tytest_termtymux_backlog_ring_size(void)
{
   uint32_t widths[TERMSRV_BACKLOG_ENTRIES_MAX], k;
   Config config = { 0 };
   Termpty *ty;
   TermTymux ts;

   config.scrollback = 100;
   ty = _shadow_pty_new(10, 2, &config);
   assert(ty);
   assert(ty->backsize == 100 + TERMSRV_BACKLOG_ENTRIES_MAX + 1);

   /* a whole page of the largest size is held, with the scrollback to spare */
   for (k = 0; k < TERMSRV_BACKLOG_ENTRIES_MAX; k++)
     widths[k] = 1;
   memset(&ts, 0, sizeof(ts));
   ts.sock_fd = -1;
   ts.shadow_pty = ty;
   ts.view = backlog_view_new(ty, &_backlog_source, &ts);
   assert(ts.view);
   _backlog_range_set(&ts, 0, 1);
   _tt_page_attach(&ts.view->pages[0],
                   _tt_page_sized_new(0, TERMSRV_BACKLOG_ENTRIES_MAX, widths,
                                      'a', TERMSRV_BACKLOG_ENTRIES_MAX));
   assert(backlog_view_sync(ts.view));
   assert(ts.view->pages[0].pushed == TERMSRV_BACKLOG_ENTRIES_MAX);
   assert(ts.view->pushed_total == TERMSRV_BACKLOG_ENTRIES_MAX);

   backlog_view_free(ts.view);
   ty->config = NULL;
   termpty_free(ty);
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

/* A client whose socket takes as little as the kernel allows, watched by
 * the main loop as termtymux_new() does, talking to *peer. */
static void
_tt_tymux_small_connect(TermTymux *ts, Termpty *ty, int *peer)
{
   int sv[2], size = 0;

   ecore_init();
   memset(ts, 0, sizeof(*ts));
   ts->shadow_pty = ty;
   ts->view = backlog_view_new(ty, &_backlog_source, ts);
   assert(ts->view);
   assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) == 0);
   assert(setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &size, sizeof(size)) == 0);
   assert(fcntl(sv[0], F_SETFL, O_NONBLOCK) == 0);
   assert(fcntl(sv[1], F_SETFL, O_NONBLOCK) == 0);
   ts->sock_fd = sv[0];
   ts->handler = ecore_main_fd_handler_add(sv[0],
                                           ECORE_FD_READ | ECORE_FD_ERROR,
                                           _cb_fd, ts, NULL, NULL);
   assert(ts->handler);
   *peer = sv[1];
}

static void
_tt_tymux_small_close(TermTymux *ts, int peer)
{
   _out_clear(ts);
   if (ts->handler) ecore_main_fd_handler_del(ts->handler);
   if (ts->sock_fd >= 0) close(ts->sock_fd);
   close(peer);
   if (ts->out) eina_binbuf_free(ts->out);
   if (ts->input) eina_binbuf_free(ts->input);
   termsrv_reader_clear(&ts->reader);
   backlog_view_free(ts->view);
   ecore_shutdown();
}

#define _TT_SEND_COUNT 300

/* Message i of tytest_termtymux_send_partial() cycles through every kind
 * the client sends. They add up to less than one INPUT's worth, so none of
 * the input is held back unframed and every message keeps its place. */
static int
_tt_send_type(int i)
{
   static const int types[] = {
      TSRV_MSG_INPUT, TSRV_MSG_BACKLOG_PAGE_REQ, TSRV_MSG_INPUT,
      TSRV_MSG_BACKLOG_PAGE_RELEASE, TSRV_MSG_BACKLOG_MAP_REQ
   };

   return types[i % EINA_C_ARRAY_LENGTH(types)];
}

static uint32_t
_tt_send_size(int i)
{
   return 1 + ((uint32_t)i * 97u) % 300u;
}

static void
_tt_send_fill(unsigned char *buf, int i, uint32_t size)
{
   uint32_t k;

   for (k = 0; k < size; k++)
     buf[k] = (unsigned char)(i * 7 + k);
}

static void
_tt_send_one(TermTymux *ts, int i, Eina_Bool *all_sent, size_t *total)
{
   unsigned char buf[300];
   uint32_t size = sizeof(TermSrvMsgBacklogPageId);

   switch (_tt_send_type(i))
     {
      case TSRV_MSG_INPUT:
         size = _tt_send_size(i);
         _tt_send_fill(buf, i, size);
         *all_sent &= _write_chunk_send(ts, (const char *)buf, (int)size);
         break;
      case TSRV_MSG_BACKLOG_PAGE_REQ:
         *all_sent &= _backlog_page_request(ts, (uint32_t)i);
         break;
      case TSRV_MSG_BACKLOG_PAGE_RELEASE:
         _backlog_page_release(ts, (uint32_t)i);
         break;
      case TSRV_MSG_BACKLOG_MAP_REQ:
         *all_sent &= _backlog_map_request(ts, (uint32_t)i, 1);
         size = sizeof(TermSrvMsgBacklogMapReq);
         break;
     }
   *total += sizeof(TermSrvMsgHdr) + size;
}

/* Takes what peer has of the messages of tytest_termtymux_send_partial(),
 * checking each is the next one, whole */
static void
_tt_partial_read(TermSrvReader *reader, int peer, int *got)
{
   unsigned char buf[300];
   void *payload;
   uint32_t size;
   int type;

   assert(termsrv_reader_fill(reader, peer) == 0);
   while ((type = termsrv_reader_next(reader, &payload, &size)) > 0)
     {
        assert(*got < _TT_SEND_COUNT);
        assert(type == _tt_send_type(*got));
        switch (type)
          {
           case TSRV_MSG_INPUT:
              assert(size == _tt_send_size(*got));
              _tt_send_fill(buf, *got, size);
              assert(!memcmp(payload, buf, size));
              break;
           case TSRV_MSG_BACKLOG_MAP_REQ:
              assert(size == sizeof(TermSrvMsgBacklogMapReq));
              assert(((TermSrvMsgBacklogMapReq *)payload)->first_page_id ==
                     (uint32_t)*got);
              assert(((TermSrvMsgBacklogMapReq *)payload)->count == 1);
              break;
           default:
              assert(size == sizeof(TermSrvMsgBacklogPageId));
              assert(((TermSrvMsgBacklogPageId *)payload)->page_id ==
                     (uint32_t)*got);
              break;
          }
        free(payload);
        (*got)++;
     }
   assert(type == 0);
}

/* Test: messages of every kind sent while the socket cannot take them all
 * wait their turn, through flushes that only partly empty the queue, and
 * the daemon gets every one whole and in order. */
int
tytest_termtymux_send_partial(void)
{
   Termpty *ty = _tt_test_pty_new(10, 2);
   TermSrvReader reader = { 0 };
   Eina_Bool all_sent = EINA_TRUE, queued = EINA_FALSE;
   size_t total = 0;
   TermTymux ts;
   int i, got = 0, rounds, peer, unread = 0;

   assert(ty);
   termpty_backlog_size_set(ty, 32);
   _tt_tymux_small_connect(&ts, ty, &peer);

   for (i = 0; i < _TT_SEND_COUNT; i++)
     {
        _tt_send_one(&ts, i, &all_sent, &total);
        queued |= _out_length(&ts) > 0;
        if (i % 25 == 24)
          {
             _tt_partial_read(&reader, peer, &got);
             ecore_main_loop_iterate();
          }
     }
   assert(queued);
   assert(_input_length(&ts) == 0);

   for (rounds = 0; got < _TT_SEND_COUNT && rounds < 100000; rounds++)
     {
        _tt_partial_read(&reader, peer, &got);
        ecore_main_loop_iterate();
     }
   assert(got == _TT_SEND_COUNT);
   assert(all_sent);

   /* nothing more comes */
   ecore_main_loop_iterate();
   assert(ioctl(peer, FIONREAD, &unread) == 0);
   assert(unread == 0);
   assert(reader.base + reader.start == total);
   assert(!ts.out_timer);

   termsrv_reader_clear(&reader);
   _tt_tymux_small_close(&ts, peer);
   termpty_free(ty);
   return 0;
}

/* What the peer of a client got: the bytes of every INPUT, and how many of
 * them came before the first PAGE_REQ */
typedef struct
{
   TermSrvReader reader;
   Eina_Binbuf  *input;
   size_t        input_before_req;
   Eina_Bool     req_seen;
} Tt_Received;

static void
_tt_received_read(Tt_Received *received, int peer)
{
   void *payload;
   uint32_t size;
   int type;

   assert(termsrv_reader_fill(&received->reader, peer) == 0);
   while ((type = termsrv_reader_next(&received->reader,
                                      &payload, &size)) > 0)
     {
        if (type == TSRV_MSG_INPUT)
          {
             assert(size > 0 && size <= TERMSRV_MAX_MSG_PAYLOAD);
             assert(eina_binbuf_append_length(received->input, payload,
                                              size));
          }
        else
          {
             assert(type == TSRV_MSG_BACKLOG_PAGE_REQ);
             assert(!received->req_seen);
             received->req_seen = EINA_TRUE;
             received->input_before_req =
                eina_binbuf_length_get(received->input);
          }
        free(payload);
     }
   assert(type == 0);
}

/* Reads from peer, letting ts send, until want bytes of input came */
static void
_tt_received_wait(Tt_Received *received, int peer, size_t want)
{
   int rounds;

   for (rounds = 0;
        eina_binbuf_length_get(received->input) < want && rounds < 1000000;
        rounds++)
     {
        _tt_received_read(received, peer);
        ecore_main_loop_iterate();
     }
   _tt_received_read(received, peer);
}

#define _TT_PASTE_SIZE (4u << 20)

static char *
_tt_paste_new(void)
{
   char *paste = malloc(_TT_PASTE_SIZE);
   size_t k;

   assert(paste);
   for (k = 0; k < _TT_PASTE_SIZE; k++)
     paste[k] = 'a' + (char)((k + k / 4099) % 26);
   return paste;
}

static int _tt_exited_count;

static void
_tt_exited_cb(void *data EINA_UNUSED)
{
   _tt_exited_count++;
}

/* Test: a paste far bigger than the queue bound reaches a daemon that
 * keeps reading, every byte in order in whole INPUT messages, and the
 * session stays attached. */
int
tytest_termtymux_send_paste(void)
{
   Termpty *ty = _tt_test_pty_new(10, 2);
   Tt_Received received = { 0 };
   char *paste = _tt_paste_new();
   TermTymux ts;
   int peer;

   assert(ty);
   termpty_backlog_size_set(ty, 32);
   _tt_tymux_small_connect(&ts, ty, &peer);
   ts.chord_out = eina_binbuf_new();
   received.input = eina_binbuf_new();
   assert(ts.chord_out && received.input);
   ty->cb.exited.func = _tt_exited_cb;
   _tt_exited_count = 0;

   ty->paste_active = 1;
   assert(_write_hook(&ts, ty, paste, (int)_TT_PASTE_SIZE));
   ty->paste_active = 0;
   assert(_input_length(&ts) > 0);
   _tt_received_wait(&received, peer, _TT_PASTE_SIZE);

   assert(eina_binbuf_length_get(received.input) == _TT_PASTE_SIZE);
   assert(!memcmp(eina_binbuf_string_get(received.input), paste,
                  _TT_PASTE_SIZE));
   assert(_tt_exited_count == 0);
   assert(ts.sock_fd >= 0 && !ts.send_failed);
   assert(_out_length(&ts) == 0 && _input_length(&ts) == 0);
   assert(!ts.out_timer);

   termsrv_reader_clear(&received.reader);
   eina_binbuf_free(received.input);
   eina_binbuf_free(ts.chord_out);
   _tt_tymux_small_close(&ts, peer);
   termpty_free(ty);
   free(paste);
   return 0;
}

/* Test: a request sent during a paste overtakes the part of it still
 * waiting to be framed, and the paste still arrives whole and in order. */
int
tytest_termtymux_send_control_first(void)
{
   Termpty *ty = _tt_test_pty_new(10, 2);
   Tt_Received received = { 0 };
   char *paste = _tt_paste_new();
   TermTymux ts;
   int peer;

   assert(ty);
   termpty_backlog_size_set(ty, 32);
   _tt_tymux_small_connect(&ts, ty, &peer);
   received.input = eina_binbuf_new();
   assert(received.input);

   assert(_input_send(&ts, paste, _TT_PASTE_SIZE));
   assert(_backlog_page_request(&ts, 7));
   _tt_received_wait(&received, peer, _TT_PASTE_SIZE);

   assert(received.req_seen);
   /* behind what was framed already, at most two INPUTs' worth */
   assert(received.input_before_req <= 2 * TERMSRV_MAX_MSG_PAYLOAD);
   assert(eina_binbuf_length_get(received.input) == _TT_PASTE_SIZE);
   assert(!memcmp(eina_binbuf_string_get(received.input), paste,
                  _TT_PASTE_SIZE));

   termsrv_reader_clear(&received.reader);
   eina_binbuf_free(received.input);
   _tt_tymux_small_close(&ts, peer);
   termpty_free(ty);
   free(paste);
   return 0;
}

/* Iterates the main loop until cb.exited fired or timeout seconds went */
static void
_tt_exited_wait(double timeout)
{
   double end = ecore_time_get() + timeout;

   while (!_tt_exited_count && ecore_time_get() < end)
     {
        ecore_main_loop_iterate();
        usleep(1000);
     }
}

/* Test: a daemon that takes nothing of the queue for the stuck timeout
 * gets the client detached once, from the main loop rather than from
 * within a send whose caller still holds ts. Input is never refused for
 * its size before that. */
int
tytest_termtymux_send_stuck(void)
{
   Termpty *ty = _tt_test_pty_new(10, 2);
   char *paste = _tt_paste_new();
   double timeout = _out_stuck_timeout;
   char drain[4096];
   TermTymux ts;
   int peer, i;
   ssize_t n;

   assert(ty);
   termpty_backlog_size_set(ty, 32);
   _tt_tymux_small_connect(&ts, ty, &peer);
   ty->cb.exited.func = _tt_exited_cb;
   _tt_exited_count = 0;
   _out_stuck_timeout = 0.2;

   for (i = 0; i < 4; i++)
     assert(_input_send(&ts, paste, _TT_PASTE_SIZE));
   assert(_backlog_page_request(&ts, 1));
   assert(_tt_exited_count == 0);

   _tt_exited_wait(5.0);
   assert(_tt_exited_count == 1);
   assert(ts.sock_fd == -1 && !ts.handler && !ts.out_timer);
   assert(_out_length(&ts) == 0 && _input_length(&ts) == 0);
   assert(termtymux_end_reason_get(&ts) == TERMTYMUX_END_DETACHED);
   assert(!_backlog_page_request(&ts, 2));
   assert(!_input_send(&ts, "x", 1));
   for (i = 0; i < 50; i++)
     {
        ecore_main_loop_iterate();
        usleep(10000);
     }
   assert(_tt_exited_count == 1);

   /* the daemon sees the client go */
   while ((n = read(peer, drain, sizeof(drain))) > 0)
     ;
   assert(n == 0);

   _out_stuck_timeout = timeout;
   _tt_tymux_small_close(&ts, peer);
   termpty_free(ty);
   free(paste);
   return 0;
}

/* Test: the stuck timer only detaches from a daemon that still takes
 * nothing: what the socket took since the write callback last ran keeps
 * the client attached, and its queue going out. */
int
tytest_termtymux_send_stuck_flush(void)
{
   Termpty *ty = _tt_test_pty_new(10, 2);
   Tt_Received received = { 0 };
   char *paste = _tt_paste_new();
   TermTymux ts;
   int peer;

   assert(ty);
   termpty_backlog_size_set(ty, 32);
   _tt_tymux_small_connect(&ts, ty, &peer);
   received.input = eina_binbuf_new();
   assert(received.input);
   ty->cb.exited.func = _tt_exited_cb;
   _tt_exited_count = 0;

   assert(_input_send(&ts, paste, _TT_PASTE_SIZE));
   assert(ts.out_timer);
   /* the daemon reads, but the main loop does not run before the timer */
   _tt_received_read(&received, peer);
   assert(_cb_out_stuck(&ts) == ECORE_CALLBACK_CANCEL);
   assert(!ts.send_failed && ts.out_timer);
   _tt_received_wait(&received, peer, _TT_PASTE_SIZE);
   assert(eina_binbuf_length_get(received.input) == _TT_PASTE_SIZE);
   assert(_tt_exited_count == 0 && !ts.send_failed);

   termsrv_reader_clear(&received.reader);
   eina_binbuf_free(received.input);
   _tt_tymux_small_close(&ts, peer);
   termpty_free(ty);
   free(paste);
   return 0;
}

/* Test: the detach chord drops the input still waiting to be framed, as
 * the daemon reads nothing after DETACH: the client sends DETACH last. */
int
tytest_termtymux_send_detach_drops_input(void)
{
   Termpty *ty = _tt_test_pty_new(10, 2);
   char *paste = _tt_paste_new();
   TermSrvReader reader = { 0 };
   void *payload;
   uint32_t size;
   TermTymux ts;
   int peer, type, last = 0, rounds;

   assert(ty);
   termpty_backlog_size_set(ty, 32);
   _tt_tymux_small_connect(&ts, ty, &peer);
   ts.chord_out = eina_binbuf_new();
   assert(ts.chord_out);

   assert(_input_send(&ts, paste, _TT_PASTE_SIZE));
   assert(_input_length(&ts) > 0);
   assert(_write_hook(&ts, ty, "\x02" "d", 2));
   assert(_input_length(&ts) == 0);
   for (rounds = 0; _out_length(&ts) > 0 && rounds < 100000; rounds++)
     {
        assert(termsrv_reader_fill(&reader, peer) == 0);
        while ((type = termsrv_reader_next(&reader, &payload, &size)) > 0)
          {
             last = type;
             free(payload);
          }
        ecore_main_loop_iterate();
     }
   assert(termsrv_reader_fill(&reader, peer) == 0);
   while ((type = termsrv_reader_next(&reader, &payload, &size)) > 0)
     {
        last = type;
        free(payload);
     }
   assert(last == TSRV_MSG_DETACH);

   termsrv_reader_clear(&reader);
   eina_binbuf_free(ts.chord_out);
   _tt_tymux_small_close(&ts, peer);
   termpty_free(ty);
   free(paste);
   return 0;
}

/* Test: control messages are bounded, and an EXIT the daemon sent before
 * the client gave up on it is still read: the session ended, it was not
 * detached. */
int
tytest_termtymux_send_exit_wins(void)
{
   Termpty *ty = _tt_test_pty_new(10, 2);
   TermSrvMsgExit exit_msg = { 3 };
   size_t accepted = 0;
   TermTymux ts;
   int peer;

   assert(ty);
   termpty_backlog_size_set(ty, 32);
   _tt_tymux_small_connect(&ts, ty, &peer);
   ty->cb.exited.func = _tt_exited_cb;
   _tt_exited_count = 0;

   assert(termsrv_msg_send(peer, TSRV_MSG_EXIT,
                           &exit_msg, sizeof(exit_msg)) == 0);
   while (_backlog_page_request(&ts, 1))
     {
        accepted += sizeof(TermSrvMsgHdr) + sizeof(TermSrvMsgBacklogPageId);
        assert(accepted < 2 * OUT_QUEUE_MAX);
     }
   assert(accepted >= OUT_QUEUE_MAX);
   assert(_tt_exited_count == 0);

   _tt_exited_wait(5.0);
   assert(_tt_exited_count == 1);
   assert(termtymux_end_reason_get(&ts) == TERMTYMUX_END_EXITED);
   assert(ty->exit_code == 3);

   _tt_tymux_small_close(&ts, peer);
   termpty_free(ty);
   return 0;
}

#endif /* BINARY_TYTEST */
