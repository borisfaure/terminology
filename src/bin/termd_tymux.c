#include "private.h"
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <Elementary.h>
#include "config.h"
#include "termpty.h"
#include "termsrv.h"
#include "termd_backlog.h"
#include "backlog.h"
#include "termd_tymux.h"

_Static_assert(sizeof(Termcell) == sizeof(TermSrvCell),
               "TermSrvCell must mirror Termcell");

typedef enum
{
   CLIENT_PENDING, /* connected, ATTACH not received yet */
   CLIENT_PRIMARY,
   CLIENT_SHARED,
   CLIENT_READONLY,
   CLIENT_PAUSED
} Client_Role;

/* What may wait in the output queue of a client that does not keep up
 * before it is dropped: it must not stall the shell and the other
 * clients. Past CLIENT_OUT_MAX a client that has sent nothing for
 * CLIENT_OUT_GRACE seconds is dropped; past CLIENT_OUT_HARD_MAX it is
 * dropped at once, so even a burst can never grow the queue without
 * bound. A client that is merely slow keeps flushing and is never
 * dropped for a burst. */
#define CLIENT_OUT_MAX (1 << 20)
#define CLIENT_OUT_HARD_MAX (8 << 20)
#define CLIENT_OUT_GRACE 2.0
/* Same bound on the input side: what a client sent that the shell has
 * not read yet waits in the pty's write buffer, and one that floods it
 * is detached rather than allowed to grow it without limit. */
#define CLIENT_IN_MAX (1 << 20)

/* Above this many queued bytes, a client stops receiving TSRV_MSG_BACKLOG
 * (NOTIFY and screen updates keep flowing) instead of being dropped: a
 * scrollback flood is not worth losing a healthy but slow reader over. */
#define CLIENT_BACKLOG_HIGH (CLIENT_OUT_MAX / 4)
/* Once the queue drains back under this, the client gets a
 * TSRV_MSG_BACKLOG_RESET and a fresh snapshot to replace what it missed. */
#define CLIENT_BACKLOG_LOW  (CLIENT_OUT_MAX / 16)

typedef struct
{
   size_t offset;
   /* bytes of the message: the fd must not go out with more than that */
   size_t length;
   int    fd;
} QueuedFd;

typedef struct
{
   int               fd;
   Ecore_Fd_Handler *handler;
   TermDTymux       *td;
   Client_Role       role;
   /* messages the socket did not take yet */
   Eina_Binbuf      *out;
   TermSrvReader     reader;
   double            last_progress; /* last time the socket took bytes */
   Eina_Bool         dispatching : 1;
   Eina_Bool         dead : 1;
   /* TSRV_MSG_BACKLOG is being withheld until the queue drains, see
    * CLIENT_BACKLOG_HIGH/LOW */
   Eina_Bool         backlog_out_of_sync : 1;
   /* ids of the backlog pages this client holds, as uintptr_t, ascending */
   Eina_List        *held_pages;
   /* memfds waiting to go out with their message, in order: each rides on
    * the first byte of the message that starts at offset in out */
   Eina_List        *queued_fds;
} Client;

struct tag_TermDTymux
{
   Termpty          *pty;
   TermDBacklog     *backlog;
   Config           *config;
   int               shm_fd;
   TermSrvShmHeader *shm;
   Eina_List        *clients;
   /* clients paused by a hijack, most recent first */
   Eina_List        *paused;
   Ecore_Animator   *notify_anim;
   Ecore_Timer      *queue_timer;
   /* lines that entered the backlog since the last TSRV_MSG_BACKLOG
    * broadcast, packed with termsrv_backlog_line_append() */
   Eina_Binbuf      *backlog_pending;
   /* the client whose RESIZE is being applied: the rows the resize spills
    * off the screen are not streamed to it, it saves them locally */
   Client           *backlog_skip;
   Eina_Bool         dirty : 1;
   Eina_Bool         backlog_append_failed : 1;
};

static uint64_t
_screen_flush(TermDTymux *td)
{
   Termpty *ty = td->pty;
   TermSrvShmHeader *shm = td->shm;
   TermSrvCell *dst = TERMSRV_SHM_CELLS(shm);
   int cols = MIN(ty->w, TERMSRV_MAX_COLS);
   int rows = MIN(ty->h, TERMSRV_MAX_ROWS);
   int y;

   termsrv_shm_write_begin(shm);
   shm->cols = cols;
   shm->rows = rows;
   shm->cursor_x = MIN(ty->cursor_state.cx, cols - 1);
   shm->cursor_y = MIN(ty->cursor_state.cy, rows - 1);
   shm->cursor_visible = !ty->termstate.hide_cursor;

   /* termpty_screen_swap() swaps the pointers, so ty->screen is the active
    * screen whether or not the alternate one is in use. */
   for (y = 0; y < rows; y++)
     memcpy(dst + y * cols,
            ty->screen + ((y + ty->circular_offset) % ty->h) * ty->w,
            cols * sizeof(TermSrvCell));
   return termsrv_shm_write_end(shm);
}

static void _client_del(Client *client);
static void _client_pages_prune(Client *client);
static void _client_free(Client *client);
static void _client_attach_backlog_send(Client *client);
static Eina_Bool _client_send(Client *client, TermSrvMsgType type,
                              const void *payload, uint32_t size);
static void _backlog_pending_flush(TermDTymux *td);

/* Called once a client's queue has drained back under CLIENT_BACKLOG_LOW
 * after it had fallen behind on TSRV_MSG_BACKLOG: tell it to discard its
 * now-stale shadow backlog and give it a fresh snapshot, the same one a
 * client attaching right now would get. */
static void
_client_backlog_resync(Client *client)
{
   /* Lines still sitting in td->backlog_pending are already part of
    * ty->back, so the snapshot below would include them: flush them to the
    * other clients first (client is still marked out of sync, so
    * _broadcast_backlog() skips it here) or the next ordinary flush would
    * hand them to this client a second time, right after its snapshot. */
   _backlog_pending_flush(client->td);
   client->backlog_out_of_sync = EINA_FALSE;
   if (!_client_send(client, TSRV_MSG_BACKLOG_RESET, NULL, 0))
     {
        _client_del(client);
        return;
     }
   if (client->dead)
     return;
   _client_attach_backlog_send(client);
}

/* For a client that missed a message, when it cannot be deleted right away:
 * its fd handler sees the end of file and deletes it. */
static void
_client_hang_up(Client *client)
{
   WRN("dropping client %d", client->fd);
   shutdown(client->fd, SHUT_RDWR);
}

/* Send the first bytes of the output queue, up to bytes_max: with the memfd
 * queued for its start if there is one, which then goes out on the first
 * byte taken. Returns the bytes taken, 0 if the socket is full, -1 if the
 * client is gone. */
static ssize_t
_client_out_send(Client *client, size_t bytes_max, QueuedFd *queued)
{
   const char *bytes = (const char *)eina_binbuf_string_get(client->out);
   struct iovec iov = { .iov_base = (void *)bytes, .iov_len = bytes_max };
   union {
      char buf[CMSG_SPACE(sizeof(int))];
      struct cmsghdr align;
   } control;
   struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1 };
   ssize_t n;

   if (queued)
     {
        struct cmsghdr *cm;

        memset(&control, 0, sizeof(control));
        msg.msg_control = control.buf;
        msg.msg_controllen = sizeof(control.buf);
        cm = CMSG_FIRSTHDR(&msg);
        cm->cmsg_level = SOL_SOCKET;
        cm->cmsg_type = SCM_RIGHTS;
        cm->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(cm), &queued->fd, sizeof(int));
     }
   do
     n = sendmsg(client->fd, &msg, MSG_DONTWAIT | MSG_NOSIGNAL);
   while (n < 0 && errno == EINTR);
   if (n < 0)
     return (errno == EAGAIN || errno == EWOULDBLOCK) ? 0 : -1;
   return n;
}

/* Send what the socket takes without blocking, watching for it to take
 * more if needed. Returns EINA_FALSE if the client is gone. */
static Eina_Bool
_client_flush(Client *client)
{
   size_t len = eina_binbuf_length_get(client->out);

   while (len > 0)
     {
        QueuedFd *head = eina_list_data_get(client->queued_fds);
        QueuedFd *with_fd = NULL;
        size_t bytes_max = len;
        ssize_t n;
        Eina_List *l;

        if (head && head->offset == 0)
          {
             with_fd = head;
             bytes_max = MIN(head->length, len);
          }
        else if (head)
          bytes_max = head->offset;
        n = _client_out_send(client, bytes_max, with_fd);
        if (n < 0)
          return EINA_FALSE;
        if (n == 0)
          break;
        if (with_fd)
          {
             close(with_fd->fd);
             free(with_fd);
             client->queued_fds = eina_list_remove_list(client->queued_fds,
                                                        client->queued_fds);
          }
        eina_binbuf_remove(client->out, 0, n);
        len -= n;
        if (n > 0)
          client->last_progress = ecore_loop_time_get();
        EINA_LIST_FOREACH(client->queued_fds, l, head)
          head->offset -= n;
     }
   ecore_main_fd_handler_active_set(client->handler,
                                    ECORE_FD_READ | (len ? ECORE_FD_WRITE : 0));

   if (client->backlog_out_of_sync && len <= CLIENT_BACKLOG_LOW)
     _client_backlog_resync(client);

   return EINA_TRUE;
}

/* Returns EINA_FALSE if the client is gone or does not keep up */
static Eina_Bool
_client_send(Client *client, TermSrvMsgType type,
             const void *payload, uint32_t size)
{
   TermSrvMsgHdr hdr = { .type = type, .size = size };

   if (eina_binbuf_length_get(client->out) + sizeof(hdr) + size >
       CLIENT_OUT_HARD_MAX)
     {
        WRN("client %d does not keep up", client->fd);
        return EINA_FALSE;
     }
   eina_binbuf_append_length(client->out, (unsigned char *)&hdr, sizeof(hdr));
   if (size > 0)
     eina_binbuf_append_length(client->out, payload, size);
   return _client_flush(client);
}

static void
_broadcast(TermDTymux *td, TermSrvMsgType type,
           const void *payload, uint32_t size)
{
   Eina_List *l, *l_next;
   Client *client;

   EINA_LIST_FOREACH_SAFE(td->clients, l, l_next, client)
     {
        if (client->role == CLIENT_PENDING)
          continue;
        if (!_client_send(client, type, payload, size))
          _client_del(client);
     }
}

/* Like _broadcast(), but for TSRV_MSG_BACKLOG: a client whose queue is
 * already past CLIENT_BACKLOG_HIGH is not sent this message (and not
 * dropped for it), and is instead marked out of sync so that
 * _client_flush() resyncs it with a TSRV_MSG_BACKLOG_RESET and a fresh
 * snapshot once it catches up. NOTIFY and screen updates go through the
 * ordinary _broadcast() and are unaffected. */
static void
_broadcast_backlog(TermDTymux *td, const void *payload, uint32_t size)
{
   Eina_List *l, *l_next;
   Client *client;

   EINA_LIST_FOREACH_SAFE(td->clients, l, l_next, client)
     {
        if (client->role == CLIENT_PENDING)
          continue;
        if (client->backlog_out_of_sync)
          continue;
        if (client == td->backlog_skip)
          continue;
        if (eina_binbuf_length_get(client->out) > CLIENT_BACKLOG_HIGH)
          {
             client->backlog_out_of_sync = EINA_TRUE;
             continue;
          }
        if (!_client_send(client, TSRV_MSG_BACKLOG, payload, size))
          _client_del(client);
     }
}

/* Broadcast whatever backlog lines piled up since the last flush, then
 * empty the accumulator. Lines are pushed in already-framed
 * (cols + cells) form by _cb_pty_backlog(), one TSRV_MSG_BACKLOG message
 * for the lot: _cb_pty_backlog() never lets it grow past the payload cap,
 * so it always fits in one message. */
static void
_backlog_pending_flush(TermDTymux *td)
{
   Eina_Binbuf *pending = td->backlog_pending;
   size_t len;

   if (!pending)
     return;
   len = eina_binbuf_length_get(pending);
   if (len == 0)
     {
        eina_binbuf_free(pending);
        td->backlog_pending = NULL;
        return;
     }
   /* Take the buffer out before broadcasting: the broadcast can re-enter
    * this function (a failed send deletes a client, resuming a paused one
    * whose backlog resync flushes again), and the re-entrant call must see
    * an empty pending -- not resend these lines, nor free them a second
    * time -- while the payload broadcast below must stay valid. */
   td->backlog_pending = NULL;
   _broadcast_backlog(td, eina_binbuf_string_get(pending), (uint32_t)len);
   eina_binbuf_free(pending);
}

static void
_flush_and_notify(TermDTymux *td)
{
   Termpty *ty = td->pty;
   Eina_List *l;
   Client *client;
   TermSrvMsgNotify notify = {
        .appcursor = ty->termstate.appcursor,
        .appkeypad = ty->termstate.alt_kp,
        .mouse_mode = ty->mouse_mode,
        .mouse_ext = ty->mouse_ext,
        .bracketed_paste = ty->bracketed_paste,
        .focus_reporting = ty->focus_reporting,
   };

   td->dirty = EINA_FALSE;
   if (td->notify_anim)
     {
        ecore_animator_del(td->notify_anim);
        td->notify_anim = NULL;
     }

   /* lines that scrolled off before this frame so a client applies them to
    * its backlog before the frame that no longer shows them */
   _backlog_pending_flush(td);

   notify.first_page_id = termd_backlog_first_id(td->backlog);
   notify.page_count = termd_backlog_count(td->backlog);
   EINA_LIST_FOREACH(td->clients, l, client)
     _client_pages_prune(client);

   notify.write_seq = _screen_flush(td);
   _broadcast(td, TSRV_MSG_NOTIFY, &notify, sizeof(notify));
}

static Eina_Bool
_cb_notify_anim(void *data)
{
   TermDTymux *td = data;

   td->notify_anim = NULL;
   _flush_and_notify(td);
   return ECORE_CALLBACK_CANCEL;
}

/* Called after every read from the pty: ship at most one frame per animator
 * tick instead of one per read. */
static void
_cb_pty_change(void *data)
{
   TermDTymux *td = data;

   td->dirty = EINA_TRUE;
   /* The application is drawing a synchronized update (mode 2026): wait for
    * its end, which calls us again, instead of shipping a partial frame. */
   if (td->pty->sync_output.active)
     return;
   if (!td->notify_anim)
     td->notify_anim = ecore_animator_add(_cb_notify_anim, td);
}

/* Whether any client has attached (or is still waiting for its own
 * TSRV_MSG_BACKLOG snapshot flow -- CLIENT_PENDING clients get theirs from
 * _client_attach_backlog_send(), not from here) so that keeping
 * td->backlog_pending fed is worth the cost. With no client at all, as in
 * the default tybenchd workload, _cb_pty_backlog() should cost nothing. */
static Eina_Bool
_td_has_backlog_client(TermDTymux *td)
{
   Eina_List *l;
   Client *client;

   EINA_LIST_FOREACH(td->clients, l, client)
     if (client->role != CLIENT_PENDING)
       return EINA_TRUE;
   return EINA_FALSE;
}

/* The daemon's own backlog was just cleared (CSI 3 J, RIS): the lines
 * still waiting in td->backlog_pending were saved before the clear and
 * are gone from ty->back, so they are dropped instead of broadcast. Every
 * attached client is told to discard its now-stale shadow backlog and gets
 * a fresh snapshot of what is left -- empty right after a clear, but sent
 * anyway so both sides hold exactly what ty->back holds. Without this,
 * the next row the daemon saves after the clear would start a new entry
 * there while a client's shadow still had the pre-clear top entry, and a
 * client merging onto a wrapped one would keep the two backlogs apart
 * forever. */
static void
_backlog_cleared(TermDTymux *td)
{
   Eina_List *l, *l_next;
   Client *client;

   if (td->backlog_pending)
     {
        eina_binbuf_free(td->backlog_pending);
        td->backlog_pending = NULL;
     }
   EINA_LIST_FOREACH_SAFE(td->clients, l, l_next, client)
     {
        if (client->role == CLIENT_PENDING)
          continue;
        if (client->backlog_out_of_sync)
          {
             /* already owed a reset plus snapshot: give it exactly that
              * (and do not send the snapshot twice) */
             _client_backlog_resync(client);
             continue;
          }
        if (!_client_send(client, TSRV_MSG_BACKLOG_RESET, NULL, 0))
          _client_del(client);
        else if (!client->dead)
          _client_attach_backlog_send(client);
     }
}

/* Called synchronously whenever a line permanently enters the daemon's own
 * backlog (termpty_text_save_top()), i.e. potentially many times between
 * two animator ticks under a flood such as `seq 1 1000000`. It always
 * goes to the page store, which clients map; then, for the clients that
 * still read the stream, pack it
 * straight into td->backlog_pending (no intermediate copy: CELLS is
 * exactly TermSrvCell laid out, per the _Static_assert above), flushing
 * what is there first if the line would not fit in one TSRV_MSG_BACKLOG
 * payload, so the accumulator never grows past TERMSRV_MAX_MSG_PAYLOAD and
 * a flood cannot build up an unbounded amount of memory or a single
 * oversized send. Older lines that get flushed this way are still
 * recoverable: they are already in ty->back and get sent to any client
 * attaching afterwards (see _client_attach_backlog_send()). W is at most
 * ty->w (see termpty_backlog_hook_set()'s contract), itself capped to
 * TERMSRV_MAX_COLS by _client_resize(), so it always fits in one message
 * on its own. A CELLS == NULL call reports that the backlog was just
 * cleared, see _backlog_cleared(). */
static void
_cb_pty_backlog(void *data, Termpty *ty EINA_UNUSED, const Termcell *cells, ssize_t w, Eina_Bool extends)
{
   TermDTymux *td = data;
   uint32_t off, cols = (uint32_t)w;
   uint64_t need = sizeof(cols) + (uint64_t)cols * sizeof(TermSrvCell);

   if (!cells)
     {
        _backlog_cleared(td);
        return;
     }
   if (!termd_backlog_append(td->backlog, cells, w, extends) &&
       !td->backlog_append_failed)
     {
        ERR("cannot store the backlog in pages");
        td->backlog_append_failed = EINA_TRUE;
     }
   if (!_td_has_backlog_client(td))
     return;

   if (!td->backlog_pending)
     td->backlog_pending = eina_binbuf_new();
   if (!td->backlog_pending)
     return;

   off = (uint32_t)eina_binbuf_length_get(td->backlog_pending);
   if (need > TERMSRV_MAX_MSG_PAYLOAD)
     return;
   if (off + need > TERMSRV_MAX_MSG_PAYLOAD)
     {
        _backlog_pending_flush(td);
        td->backlog_pending = eina_binbuf_new();
        if (!td->backlog_pending)
          return;
     }

   eina_binbuf_append_length(td->backlog_pending,
                             (const unsigned char *)&cols, sizeof(cols));
   eina_binbuf_append_length(td->backlog_pending,
                             (const unsigned char *)cells,
                             cols * sizeof(TermSrvCell));
}

static void
_cb_pty_title(void *data)
{
   TermDTymux *td = data;
   const char *title = td->pty->prop.title ? td->pty->prop.title : "";
   size_t size = strlen(title) + 1;

   if (size <= TERMSRV_MAX_MSG_PAYLOAD)
     _broadcast(td, TSRV_MSG_TITLE, title, size);
}

static void
_cb_pty_bell(void *data)
{
   TermDTymux *td = data;

   _broadcast(td, TSRV_MSG_BELL, NULL, 0);
}

/* Broadcasts TSRV_MSG_EXIT to every attached client, flushing first so
 * they see the session's final screen; shared by _cb_pty_exited() (the
 * shell exited on its own) and termd_tymux_signal_exit() (the daemon is
 * being killed). */
static void
_exit_broadcast(TermDTymux *td, int exit_code)
{
   TermSrvMsgExit msg_exit = { .exit_code = exit_code };

   if (td->dirty)
     _flush_and_notify(td);
   _broadcast(td, TSRV_MSG_EXIT, &msg_exit, sizeof(msg_exit));
}

static void
_cb_pty_exited(void *data)
{
   TermDTymux *td = data;

   _exit_broadcast(td, td->pty->exit_code);
   ecore_main_loop_quit();
}

void
termd_tymux_signal_exit(TermDTymux *td, int exit_code)
{
   if (!td) return;
   _exit_broadcast(td, exit_code);
}

/* Where the chunk of a backlog entry that starts at from ends. An entry is
 * as wide as the line it holds was before it wrapped, so it can be wider
 * than TERMSRV_MAX_COLS, which one wire line cannot carry. The client trims
 * the empty cells off the end of what it receives, with the same
 * termpty_line_length() used here, and that would take the wrap flag of the
 * chunk with them: the chunk ends on a cell that is not empty. */
static uint32_t
_backlog_chunk_end(const TermSrvCell *cells, uint32_t from, uint32_t total)
{
   ssize_t used;

   if (total - from <= TERMSRV_MAX_COLS)
     return total;
   used = termpty_line_length((const Termcell *)(cells + from),
                              TERMSRV_MAX_COLS);
   return from + (used > 0 ? used : TERMSRV_MAX_COLS);
}

/* Bytes the entry takes on the wire, in as many chunks as it needs */
static uint64_t
_backlog_entry_size(const Termsave *ts)
{
   const TermSrvCell *cells = (const TermSrvCell *)ts->cells;
   uint64_t size = 0;
   uint32_t from = 0, end;

   do
     {
        end = _backlog_chunk_end(cells, from, ts->w);
        size += sizeof(uint32_t) + (uint64_t)(end - from) * sizeof(*cells);
        from = end;
     }
   while (from < ts->w);
   return size;
}

/* Send the daemon's existing backlog to a client that just attached, oldest
 * first, so it can rebuild the same scrollback a client that had been there
 * all along would have. At most TERMD_TYMUX_ATTACH_BACKLOG_MAX lines, and no
 * more than CLIENT_BACKLOG_HIGH bytes: the most recent ones are kept. A
 * snapshot that filled the queue would get the client dropped before it
 * showed anything. The lines are packed into as few TSRV_MSG_BACKLOG
 * messages as the payload cap allows, and one wider than TERMSRV_MAX_COLS
 * is cut into chunks, all but the last flagged as wrapping onto the next so
 * that the client's backlog joins them again, the way it joins the rows a
 * long line wrapped over. Called synchronously while handling ATTACH, so it
 * always lands before any NOTIFY: the daemon does not send frames from
 * inside message handling, only from the animator. */
static void
_client_attach_backlog_send(Client *client)
{
   Termpty *ty = client->td->pty;
   ssize_t length = termpty_backlog_length(ty);
   ssize_t start, first = 0;
   int64_t budget;
   Eina_Binbuf *buf;

   if (length <= 0)
     return;
   /* length counts screen rows, which is at least the number of entries
    * and can pass the size of the ring, where BACKLOG_ROW_GET() wraps */
   if (length > (ssize_t)ty->backsize - 1)
     length = (ssize_t)ty->backsize - 1;
   if (length > TERMD_TYMUX_ATTACH_BACKLOG_MAX)
     length = TERMD_TYMUX_ATTACH_BACKLOG_MAX;

   /* the headers of the messages the lines are packed into */
   budget = (int64_t)CLIENT_BACKLOG_HIGH -
      (int64_t)eina_binbuf_length_get(client->out) -
      64 * (int64_t)sizeof(TermSrvMsgHdr);
   /* backlog_y counts back from 1 (most recent line) */
   for (start = 1; start <= length; start++)
     {
        const Termsave *ts = BACKLOG_ROW_GET(ty, start);
        uint64_t size;

        if (!ts->cells)
          continue;
        size = _backlog_entry_size(ts);
        if (budget < 0 || size > (uint64_t)budget)
          break;
        budget -= size;
        first = start;
     }
   if (first == 0)
     return;

   buf = eina_binbuf_new();
   if (!buf)
     return;

   for (start = first; start >= 1; start--)
     {
        const Termsave *ts = BACKLOG_ROW_GET(ty, start);
        const TermSrvCell *cells = (const TermSrvCell *)ts->cells;
        uint32_t from = 0, end;

        if (!cells)
          continue;
        do
          {
             unsigned char stage[sizeof(uint32_t) +
                                 TERMSRV_MAX_COLS * sizeof(TermSrvCell)];
             uint32_t stage_off = 0;
             size_t cur = eina_binbuf_length_get(buf);

             end = _backlog_chunk_end(cells, from, ts->w);
             if (termsrv_backlog_line_append(stage, sizeof(stage), &stage_off,
                                             end - from, cells + from) < 0)
               break;
             if (end < ts->w)
               {
                  unsigned char *last = stage + stage_off - sizeof(*cells);
                  TermSrvCell cell;

                  memcpy(&cell, last, sizeof(cell));
                  cell.att.autowrapped = 1;
                  memcpy(last, &cell, sizeof(cell));
               }
             if (cur + stage_off > TERMSRV_MAX_MSG_PAYLOAD)
               {
                  if (!_client_send(client, TSRV_MSG_BACKLOG,
                                    eina_binbuf_string_get(buf),
                                    (uint32_t)cur))
                    {
                       _client_del(client);
                       eina_binbuf_free(buf);
                       return;
                    }
                  eina_binbuf_reset(buf);
               }
             eina_binbuf_append_length(buf, stage, stage_off);
             from = end;
          }
        while (from < ts->w);
     }
   if (eina_binbuf_length_get(buf) > 0 &&
       !_client_send(client, TSRV_MSG_BACKLOG,
                     eina_binbuf_string_get(buf),
                     (uint32_t)eina_binbuf_length_get(buf)))
     _client_del(client);
   eina_binbuf_free(buf);
}

static void
_client_attach(Client *client, TermSrvAttachMode mode)
{
   TermDTymux *td = client->td;
   Termpty *ty = td->pty;
   Eina_List *l;
   Client *other;

   if (termsrv_send_attached(client->fd, td->shm_fd, ty->w, ty->h,
                             ty->pid > 0 ? ty->pid : -1,
                             termd_backlog_first_id(td->backlog),
                             termd_backlog_count(td->backlog)) < 0)
     {
        _client_del(client);
        return;
     }
   /* Lines still sitting in td->backlog_pending are already part of
    * ty->back, so the snapshot below would include them: flush them to the
    * already-attached clients first (client is still CLIENT_PENDING, so
    * _broadcast_backlog() skips it) or it would get them twice, once in
    * its snapshot and again in the next flush. */
   _backlog_pending_flush(td);
   _client_attach_backlog_send(client);
   if (client->dead)
     return;

   switch (mode)
     {
      case TSRV_ATTACH_HIJACK:
         EINA_LIST_FOREACH(td->clients, l, other)
           {
              if (other->role != CLIENT_PRIMARY)
                continue;
              other->role = CLIENT_PAUSED;
              td->paused = eina_list_prepend(td->paused, other);
              if (!_client_send(other, TSRV_MSG_PAUSE, NULL, 0))
                _client_hang_up(other);
              break;
           }
         client->role = CLIENT_PRIMARY;
         break;
      case TSRV_ATTACH_SHARED:
         client->role = CLIENT_SHARED;
         break;
      case TSRV_ATTACH_READONLY:
         client->role = CLIENT_READONLY;
         break;
     }
}

static void
_client_resize(Client *client, const TermSrvMsgResize *resize)
{
   TermDTymux *td = client->td;

   if (client->role != CLIENT_PRIMARY)
     return;
   if (resize->cols == 0 || resize->rows == 0 ||
       resize->cols > TERMSRV_MAX_COLS || resize->rows > TERMSRV_MAX_ROWS)
     return;
   /* Lines that scrolled off before the resize go to everyone, the resizer
    * included. The rows the resize itself spills off the screen enter the
    * backlog through the hook while termpty_resize() runs: the resizer
    * spills the same rows off its own shadow screen when it resizes
    * locally, so streaming them to it as well would duplicate them in its
    * scrollback. */
   _backlog_pending_flush(td);
   td->backlog_skip = client;
   termpty_resize(td->pty, resize->cols, resize->rows);
   /* termpty_resize() ends any synchronized update without calling the
    * change callback: flush now so that clients get the new size. The skip
    * stays set through this flush: that is where the spilled rows are
    * broadcast (or flushed earlier by the hook if they overflow one
    * message). */
   _flush_and_notify(td);
   td->backlog_skip = NULL;
}

static Eina_Bool
_client_page_held(const Client *client, uint32_t page_id)
{
   /* page ids start at 0, so look for the node, not the data */
   return eina_list_data_find_list(client->held_pages,
                                   (void *)(uintptr_t)page_id) != NULL;
}

/* Drop the holds on pages the store evicted since: the client has no reason
 * to release them, and the list must not grow with the session. */
static void
_client_pages_prune(Client *client)
{
   uint32_t first = termd_backlog_first_id(client->td->backlog);

   while (client->held_pages &&
          (uintptr_t)eina_list_data_get(client->held_pages) < first)
     client->held_pages = eina_list_remove_list(client->held_pages,
                                                client->held_pages);
}

static int
_page_id_cmp(const void *a, const void *b)
{
   uintptr_t ia = (uintptr_t)a, ib = (uintptr_t)b;

   return (ia > ib) - (ia < ib);
}

static void
_client_page_refuse(Client *client, const TermSrvMsgBacklogPageId *reply)
{
   if (!_client_send(client, TSRV_MSG_BACKLOG_PAGE, reply, sizeof(*reply)))
     _client_hang_up(client);
}

/* Queue the reply in the output, ahead of what comes later, with a duplicate
 * of the page memfd that _client_flush() passes along with it, so that a
 * full socket only delays the page. A page that exists but cannot be
 * exported is answered without a memfd, so the client stops waiting for
 * it. An unknown or evicted page gets no reply. */
static void
_client_page_send(Client *client, uint32_t page_id)
{
   TermSrvMsgBacklogPageId reply = { page_id };
   TermDTymux *td = client->td;
   size_t length;
   int page_fd;
   QueuedFd *queued;

   _client_pages_prune(client);
   if (!termd_backlog_page_exists(td->backlog, page_id))
     return;
   page_fd = termd_backlog_page_fd(td->backlog, page_id);
   if (page_fd < 0)
     {
        _client_page_refuse(client, &reply);
        return;
     }
   if (eina_list_count(client->queued_fds) >= TERMSRV_READER_FDS_MAX)
     {
        WRN("client %d asks for too many pages", client->fd);
        _client_hang_up(client);
        return;
     }
   length = sizeof(TermSrvMsgHdr) + sizeof(reply);
   if (eina_binbuf_length_get(client->out) + length > CLIENT_OUT_MAX)
     {
        WRN("client %d does not keep up", client->fd);
        _client_hang_up(client);
        return;
     }
   queued = malloc(sizeof(*queued));
   if (!queued)
     {
        _client_page_refuse(client, &reply);
        return;
     }
   queued->fd = fcntl(page_fd, F_DUPFD_CLOEXEC, 0);
   if (queued->fd < 0)
     {
        free(queued);
        _client_page_refuse(client, &reply);
        return;
     }
   /* in the FIFO before the message: sending it already tries to flush, and
    * queued may be gone when that returns */
   queued->offset = eina_binbuf_length_get(client->out);
   queued->length = length;
   client->queued_fds = eina_list_append(client->queued_fds, queued);
   if (!_client_send(client, TSRV_MSG_BACKLOG_PAGE, &reply, sizeof(reply)))
     {
        _client_hang_up(client);
        return;
     }
   /* the flush may have deleted the client, which let go of its holds */
   if (client->dead || _client_page_held(client, page_id))
     return;
   client->held_pages = eina_list_sorted_insert(client->held_pages,
                                                _page_id_cmp,
                                                (void *)(uintptr_t)page_id);
   termd_backlog_hold(td->backlog, page_id);
}

static void
_client_page_release(Client *client, uint32_t page_id)
{
   if (!_client_page_held(client, page_id))
     return;
   client->held_pages = eina_list_remove(client->held_pages,
                                         (void *)(uintptr_t)page_id);
   termd_backlog_release(client->td->backlog, page_id);
}

static void
_client_map_send(Client *client, const TermSrvMsgBacklogMapReq *req)
{
   unsigned char buf[TERMSRV_MAX_MSG_PAYLOAD];
   uint32_t len = termd_backlog_map_write(client->td->backlog,
                                          req->first_page_id, req->count,
                                          buf, sizeof(buf));

   if (len > 0 && !_client_send(client, TSRV_MSG_BACKLOG_MAP, buf, len))
     _client_hang_up(client);
}

/* Returns EINA_FALSE if the client must go */
static Eina_Bool
_client_msg_handle(Client *client, int type, void *payload, uint32_t size)
{
   TermSrvAttachMode mode;

   if (type == TSRV_MSG_DETACH)
     return EINA_FALSE;
   if (client->role == CLIENT_PENDING)
     {
        if (type != TSRV_MSG_ATTACH ||
            termsrv_attach_mode_parse(payload, size, &mode) < 0)
          {
             ERR("invalid ATTACH from client %d", client->fd);
             return EINA_FALSE;
          }
        _client_attach(client, mode);
        return EINA_TRUE;
     }
   switch (type)
     {
      case TSRV_MSG_INPUT:
         if (client->role == CLIENT_PRIMARY || client->role == CLIENT_SHARED)
           {
              if (termpty_write_buffer_len(client->td->pty) + size >
                  CLIENT_IN_MAX)
                {
                   WRN("client %d floods input the shell does not read",
                       client->fd);
                   return EINA_FALSE;
                }
              termpty_write(client->td->pty, payload, size);
           }
         break;
      case TSRV_MSG_RESIZE:
         if (size == sizeof(TermSrvMsgResize))
           _client_resize(client, payload);
         break;
      case TSRV_MSG_BACKLOG_PAGE_REQ:
         if (size == sizeof(TermSrvMsgBacklogPageId))
           _client_page_send(client,
                             ((TermSrvMsgBacklogPageId *)payload)->page_id);
         break;
      case TSRV_MSG_BACKLOG_PAGE_RELEASE:
         if (size == sizeof(TermSrvMsgBacklogPageId))
           _client_page_release(client,
                                ((TermSrvMsgBacklogPageId *)payload)->page_id);
         break;
      case TSRV_MSG_BACKLOG_MAP_REQ:
         if (size == sizeof(TermSrvMsgBacklogMapReq))
           _client_map_send(client, payload);
         break;
      default:
         break;
     }
   return EINA_TRUE;
}

static Eina_Bool
_cb_client_data(void *data, Ecore_Fd_Handler *fd_handler)
{
   Client *client = data;
   void *payload;
   uint32_t size;
   int type = 0;

   /* handling a message can delete the client: _client_del() then leaves
    * freeing it to us */
   client->dispatching = EINA_TRUE;
   if (ecore_main_fd_handler_active_get(fd_handler, ECORE_FD_WRITE) &&
       !_client_flush(client))
     _client_del(client);
   if (!client->dead &&
       ecore_main_fd_handler_active_get(fd_handler, ECORE_FD_READ))
     {
        if (termsrv_reader_fill(&client->reader, client->fd) < 0)
          _client_del(client);
        while (!client->dead &&
               (type = termsrv_reader_next(&client->reader,
                                           &payload, &size)) > 0)
          {
             if (!_client_msg_handle(client, type, payload, size))
               _client_del(client);
             free(payload);
          }
        if (type < 0 || client->reader.eof)
          _client_del(client);
     }
   client->dispatching = EINA_FALSE;

   if (!client->dead)
     return ECORE_CALLBACK_RENEW;
   /* _client_free() deletes the handler before it closes the socket.
    * Leaving that to ECORE_CALLBACK_CANCEL would make ecore remove a closed
    * fd from its epoll set: the EBADF makes it rebuild its whole loop, and
    * two rebuilds in one iteration leave a freed handler in its list of
    * prepare callbacks. What a handler that deleted itself returns is
    * ignored. */
   _client_free(client);
   return ECORE_CALLBACK_RENEW;
}

static void
_client_free(Client *client)
{
   QueuedFd *queued;

   if (client->handler)
     ecore_main_fd_handler_del(client->handler);
   close(client->fd);
   eina_binbuf_free(client->out);
   termsrv_reader_clear(&client->reader);
   eina_list_free(client->held_pages);
   EINA_LIST_FREE(client->queued_fds, queued)
     {
        close(queued->fd);
        free(queued);
     }
   free(client);
}

static void
_client_del(Client *client)
{
   TermDTymux *td = client->td;

   if (client->dead)
     return;
   client->dead = EINA_TRUE;
   while (client->held_pages)
     _client_page_release(client,
                          (uintptr_t)eina_list_data_get(client->held_pages));
   td->clients = eina_list_remove(td->clients, client);
   if (client->role == CLIENT_PAUSED)
     td->paused = eina_list_remove(td->paused, client);
   else if (client->role == CLIENT_PRIMARY && td->paused)
     {
        Client *resumed = eina_list_data_get(td->paused);

        td->paused = eina_list_remove_list(td->paused, td->paused);
        resumed->role = CLIENT_PRIMARY;
        if (!_client_send(resumed, TSRV_MSG_RESUME, NULL, 0))
          _client_hang_up(resumed);
     }
   if (!client->dispatching)
     _client_free(client);
}

/* Drop the clients whose output queue is past the soft limit while they
 * made no progress for the grace period: a stopped client frees its
 * memory, a slow one that keeps reading is left alone. Runs on a timer
 * so a client is dropped even when no more messages arrive. */
static Eina_Bool
_cb_queue_check(void *data)
{
   TermDTymux *td = data;
   Eina_List *l, *l_next;
   Client *client;
   double now = ecore_loop_time_get();

   EINA_LIST_FOREACH_SAFE(td->clients, l, l_next, client)
     {
        if (eina_binbuf_length_get(client->out) > CLIENT_OUT_MAX &&
            now - client->last_progress > CLIENT_OUT_GRACE)
          {
             WRN("client %d does not keep up", client->fd);
             _client_del(client);
          }
     }
   return ECORE_CALLBACK_RENEW;
}

void
termd_tymux_client_add(TermDTymux *td, int cfd)
{
   Client *client;

   client = calloc(1, sizeof(*client));
   if (!client)
     {
        close(cfd);
        return;
     }
   client->fd = cfd;
   client->td = td;
   client->role = CLIENT_PENDING;
   client->last_progress = ecore_loop_time_get();
   client->out = eina_binbuf_new();
   client->handler = ecore_main_fd_handler_add(cfd, ECORE_FD_READ,
                                               _cb_client_data, client,
                                               NULL, NULL);
   if (!client->out || !client->handler)
     {
        if (client->handler)
          ecore_main_fd_handler_del(client->handler);
        eina_binbuf_free(client->out);
        close(cfd);
        free(client);
        return;
     }
   td->clients = eina_list_append(td->clients, client);
}

TermDTymux *
termd_tymux_new(const char *name, const char *cmd)
{
   TermDTymux *td;
   char memfd_name[128];

   td = calloc(1, sizeof(*td));
   if (!td)
     return NULL;
   td->shm_fd = -1;

   td->config = calloc(1, sizeof(Config));
   if (!td->config)
     goto err;
   td->config->scrollback = 10000;
   td->config->term_type = TERM_TYPE_XTERM_256COLOR;

   td->backlog = termd_backlog_new(name, td->config->scrollback);
   if (!td->backlog)
     goto err;

   snprintf(memfd_name, sizeof(memfd_name), "tymux-%s", name);
   td->shm_fd = memfd_create(memfd_name, MFD_CLOEXEC);
   if (td->shm_fd < 0)
     {
        ERR("memfd_create: %s", strerror(errno));
        goto err;
     }
   if (ftruncate(td->shm_fd, TERMSRV_SHM_TOTAL_SIZE) < 0)
     {
        ERR("ftruncate: %s", strerror(errno));
        goto err;
     }
   td->shm = mmap(NULL, TERMSRV_SHM_TOTAL_SIZE, PROT_READ | PROT_WRITE,
                  MAP_SHARED, td->shm_fd, 0);
   if (td->shm == MAP_FAILED)
     {
        ERR("mmap: %s", strerror(errno));
        td->shm = NULL;
        goto err;
     }
   td->shm->magic = TERMSRV_SHM_MAGIC;
   td->shm->version = TERMSRV_SHM_VERSION;

   /* no font in a headless daemon: the pixel size of the winsize stays 0 */
   td->pty = termpty_new(cmd, EINA_FALSE, NULL, 80, 24, 0, 0,
                         td->config, name, 0);
   if (!td->pty)
     goto err;
   td->pty->cb.change.func = _cb_pty_change;
   td->pty->cb.change.data = td;
   td->pty->cb.set_title.func = _cb_pty_title;
   td->pty->cb.set_title.data = td;
   td->pty->cb.bell.func = _cb_pty_bell;
   td->pty->cb.bell.data = td;
   td->pty->cb.exited.func = _cb_pty_exited;
   td->pty->cb.exited.data = td;
   termpty_backlog_hook_set(td->pty, _cb_pty_backlog, td);

   td->queue_timer = ecore_timer_add(1.0, _cb_queue_check, td);

   _screen_flush(td);
   return td;

err:
   termd_tymux_free(td);
   return NULL;
}

void
termd_tymux_free(TermDTymux *td)
{
   Client *client;

   if (!td)
     return;
   if (td->notify_anim)
     ecore_animator_del(td->notify_anim);
   if (td->queue_timer)
     ecore_timer_del(td->queue_timer);
   if (td->backlog_pending)
     eina_binbuf_free(td->backlog_pending);
   EINA_LIST_FREE(td->clients, client)
     {
        struct timeval timeout = { .tv_sec = 0, .tv_usec = 200 * 1000 };
        size_t len = eina_binbuf_length_get(client->out);

        /* give the messages still queued, such as EXIT, a short chance */
        if (len > 0 &&
            fcntl(client->fd, F_SETFL, 0) == 0 &&
            setsockopt(client->fd, SOL_SOCKET, SO_SNDTIMEO,
                       &timeout, sizeof(timeout)) == 0)
          send(client->fd, eina_binbuf_string_get(client->out), len,
               MSG_NOSIGNAL);
        _client_free(client);
     }
   eina_list_free(td->paused);
   if (td->pty)
     termpty_free(td->pty);
   if (td->shm)
     munmap(td->shm, TERMSRV_SHM_TOTAL_SIZE);
   if (td->shm_fd >= 0)
     close(td->shm_fd);
   termd_backlog_free(td->backlog);
   free(td->config);
   free(td);
}

#if defined(BINARY_TYTEST)

#include <assert.h>

/* A client on one end of a socketpair, as termd_tymux_client_add() builds
 * one, without the accept path. */
static Client *
_td_test_client_new(TermDTymux *td, int *peer_fd_out)
{
   int sv[2];
   Client *client;

   assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
   client = calloc(1, sizeof(*client));
   assert(client);
   client->fd = sv[0];
   client->td = td;
   client->role = CLIENT_PRIMARY;
   client->last_progress = ecore_loop_time_get();
   client->out = eina_binbuf_new();
   client->handler = ecore_main_fd_handler_add(sv[0], ECORE_FD_READ,
                                                _cb_client_data, client,
                                                NULL, NULL);
   assert(client->out && client->handler);
   td->clients = eina_list_append(td->clients, client);
   *peer_fd_out = sv[1];
   return client;
}

static Termpty *
_td_test_pty_new(void)
{
   Termpty *ty = calloc(1, sizeof(*ty));

   assert(ty);
   ty->w = 10;
   ty->h = 5;
   ty->fd = -1;
   ty->slavefd = -1;
   ty->pid = -1;
   ty->screen = calloc(1, sizeof(Termcell) * 50);
   ty->screen2 = calloc(1, sizeof(Termcell) * 50);
   assert(ty->screen && ty->screen2);
   termpty_backlog_size_set(ty, 100);
   return ty;
}

static void
_td_test_client_free(Client *client)
{
   if (client->handler)
     ecore_main_fd_handler_del(client->handler);
   close(client->fd);
   eina_binbuf_free(client->out);
   termsrv_reader_clear(&client->reader);
   free(client);
}

/* Drain the peer end of a client's socket and count the messages per type;
 * every TSRV_MSG_BACKLOG payload must be the one expected. */
static void
_td_test_drain_msgs(int peer_fd, int counts[TSRV_MSG_LAST + 1],
                    uint32_t cols, const TermSrvCell *cell)
{
   TermSrvReader reader;
   void *payload;
   uint32_t size;
   int type;

   memset(&reader, 0, sizeof(reader));
   for (;;)
     {
        int progress = 0;

        if (termsrv_reader_fill(&reader, peer_fd) < 0)
          break;
        while ((type = termsrv_reader_next(&reader, &payload, &size)) > 0)
          {
             progress = 1;
             assert(type <= TSRV_MSG_LAST);
             counts[type]++;
             if (type == TSRV_MSG_BACKLOG)
               {
                  assert(size == sizeof(cols) + sizeof(*cell));
                  assert(!memcmp(payload, &cols, sizeof(cols)));
                  assert(!memcmp((const char *)payload + sizeof(cols),
                                 cell, sizeof(*cell)));
               }
             free(payload);
          }
        if (!progress)
          break;
     }
   termsrv_reader_clear(&reader);
}

/* Test: flushing the pending backlog lines stays correct when the broadcast
 * re-enters the flush. The first client's peer is gone, so its send fails
 * and it is deleted; it was the primary, so the paused client is resumed,
 * and the resumed client was out of sync with a drained queue, so its resync
 * calls _backlog_pending_flush() again, in the middle of the outer
 * broadcast. The lines must go to each remaining client exactly once (a
 * second delivery would come from the re-entrant flush reading the buffer
 * the outer one is about to free), and the pending buffer must be empty
 * afterwards. */
int
tytest_backlog_flush_reentrant(void)
{
   TermDTymux *td = calloc(1, sizeof(*td));
   Client *other, *paused_client;
   int peer_stuck, peer_other, peer_paused;
   Eina_Binbuf *pending;
   uint32_t cols = 1;
   TermSrvCell cell;

   eina_init();
   ecore_init();

   assert(td);
   td->pty = _td_test_pty_new();

   _td_test_client_new(td, &peer_stuck); /* deleted by the flush below */
   other = _td_test_client_new(td, &peer_other);
   other->role = CLIENT_SHARED;
   paused_client = _td_test_client_new(td, &peer_paused);
   paused_client->role = CLIENT_PAUSED;
   td->paused = eina_list_append(td->paused, paused_client);
   paused_client->backlog_out_of_sync = EINA_TRUE;
   /* the stuck client's peer is gone: its send() fails with EPIPE, so the
    * broadcast deletes it */
   close(peer_stuck);
   peer_stuck = -1;

   pending = eina_binbuf_new();
   assert(pending);
   memset(&cell, 0, sizeof(cell));
   cell.codepoint = 'a';
   eina_binbuf_append_length(pending, (const unsigned char *)&cols,
                             sizeof(cols));
   eina_binbuf_append_length(pending, (const unsigned char *)&cell,
                             sizeof(cell));
   td->backlog_pending = pending;

   _backlog_pending_flush(td);

   assert(td->backlog_pending == NULL);
   assert(eina_list_count(td->clients) == 2);
   assert(td->paused == NULL);
   assert(paused_client->role == CLIENT_PRIMARY);
   assert(paused_client->backlog_out_of_sync == EINA_FALSE);
   /* each remaining client got the pending line exactly once; the resumed
    * one was told first: RESUME, then RESET for its stale shadow backlog */
   {
      int other_counts[TSRV_MSG_LAST + 1] = {0};
      int paused_counts[TSRV_MSG_LAST + 1] = {0};

      _td_test_drain_msgs(peer_other, other_counts, cols, &cell);
      _td_test_drain_msgs(peer_paused, paused_counts, cols, &cell);
      assert(other_counts[TSRV_MSG_BACKLOG] == 1);
      assert(paused_counts[TSRV_MSG_BACKLOG] == 1);
      assert(paused_counts[TSRV_MSG_RESUME] == 1);
      assert(paused_counts[TSRV_MSG_BACKLOG_RESET] == 1);
   }

   if (peer_stuck >= 0) close(peer_stuck);
   close(peer_other);
   close(peer_paused);
   _td_test_client_free(other);
   _td_test_client_free(paused_client);
   eina_list_free(td->clients);
   termpty_backlog_free(td->pty);
   free(td->pty->screen);
   free(td->pty->screen2);
   free(td->pty);
   free(td);

   ecore_shutdown();
   eina_shutdown();
   return 0;
}

#endif /* BINARY_TYTEST */
