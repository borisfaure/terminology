#include "private.h"
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <Elementary.h>
#include "config.h"
#include "termpty.h"
#include "termsrv.h"
#include "backlog.h"
#include "termd_tymux.h"

_Static_assert(sizeof(Termcell) == sizeof(TermSrvCell),
               "TermSrvCell must mirror Termcell");

#define BACKLOG_MAINTAIN_SECONDS 1.0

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
/* The input side: what a client sent that the shell has not read yet waits
 * in the pty's write buffer. Past CLIENT_IN_MAX tymuxd stops reading the
 * sockets of the clients that may send input, so that the rest waits in
 * the kernel socket buffer, and reads again once the buffer is down to
 * CLIENT_IN_RESUME. A shell that keeps reading is never a reason to drop a
 * client: if the shell took nothing for CLIENT_IN_GRACE seconds, only the
 * clients that still have input waiting are dropped.
 * The pause holds back every message of those clients (RESIZE, page
 * requests, DETACH), not only INPUT. It is not instant: each client can
 * still have a socket read (READER_FILL_MAX) pending. CLIENT_IN_HARD_MAX bounds the buffer
 * regardless. */
#define CLIENT_IN_MAX (1 << 20)
#define CLIENT_IN_RESUME (CLIENT_IN_MAX / 2)
#define CLIENT_IN_HARD_MAX (4 << 20)
#define CLIENT_IN_GRACE 2.0

typedef struct
{
   size_t offset;
   /* bytes of the message: the fd must not go out with more than that */
   size_t length;
   int    fd;
} QueuedFd;

typedef struct
{
   uint32_t  page_id;
   Eina_Bool hold_taken; /* the client did not hold the page before */
} ClientPageReq;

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
   double            attached_at;   /* when the client chose its mode */
   Eina_Bool         dispatching : 1;
   Eina_Bool         dead : 1;
   Eina_Bool         page_waiting : 1; /* the store has page_reqs' oldest */
   Eina_Bool         page_reqs_running : 1;
   /* ids of the backlog pages this client holds, as uintptr_t, ascending */
   Eina_List        *held_pages;
   /* PAGE_REQs not answered yet, oldest first: only the oldest waits on the
    * store, so that the replies keep their order */
   Eina_List        *page_reqs;
   /* memfds waiting to go out with their message, in order: each rides on
    * the first byte of the message that starts at offset in out */
   Eina_List        *queued_fds;
} Client;

struct tag_TermDTymux
{
   Termpty          *pty;
   Config           *config;
   int               shm_fd;
   TermSrvShmHeader *shm;
   Eina_List        *clients;
   /* clients paused by a hijack, most recent first */
   Eina_List        *paused;
   Ecore_Animator   *notify_anim;
   Ecore_Timer      *queue_timer;
   Ecore_Timer      *backlog_timer;
   double            input_progress; /* last time the shell took input */
   Eina_Bool         dirty : 1;
   Eina_Bool         input_paused : 1; /* input clients are not read */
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
static Eina_Bool _client_send(Client *client, TermSrvMsgType type,
                              const void *payload, uint32_t size);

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

static Eina_Bool
_client_may_send_input(const Client *client)
{
   return client->role == CLIENT_PRIMARY || client->role == CLIENT_SHARED;
}

/* Whether the client sent input that tymuxd has not read yet */
static Eina_Bool
_client_has_input_waiting(const Client *client)
{
   int queued = 0;

   if (client->reader.buf &&
       eina_binbuf_length_get(client->reader.buf) > client->reader.start)
     return EINA_TRUE;
   return ioctl(client->fd, FIONREAD, &queued) == 0 && queued > 0;
}

/* The events the client's socket is watched for: it is read, unless it may
 * send input and input is paused, and written to while output is queued. */
static void
_client_watch(Client *client)
{
   int active = 0;

   if (!(client->td->input_paused && _client_may_send_input(client)))
     active |= ECORE_FD_READ;
   if (eina_binbuf_length_get(client->out) > 0)
     active |= ECORE_FD_WRITE;
   ecore_main_fd_handler_active_set(client->handler, active);
}

static void
_input_watch_all(TermDTymux *td)
{
   Eina_List *l;
   Client *client;

   EINA_LIST_FOREACH(td->clients, l, client)
     _client_watch(client);
}

static void
_input_pause(TermDTymux *td)
{
   td->input_paused = EINA_TRUE;
   td->input_progress = ecore_loop_time_get();
   _input_watch_all(td);
}

static void
_cb_pty_write_progress(void *data)
{
   TermDTymux *td = data;

   if (!td->input_paused)
     return;
   td->input_progress = ecore_loop_time_get();
   if (termpty_write_buffer_len(td->pty) <= CLIENT_IN_RESUME)
     {
        td->input_paused = EINA_FALSE;
        _input_watch_all(td);
     }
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
   _client_watch(client);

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

   notify.first_page_id = backlog_store_first_id(ty->backlog_store);
   notify.page_count = backlog_store_count(ty->backlog_store);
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

static void
_client_attach(Client *client, TermSrvAttachMode mode)
{
   TermDTymux *td = client->td;
   Termpty *ty = td->pty;
   Eina_List *l;
   Client *other;

   if (termsrv_send_attached(client->fd, td->shm_fd, ty->w, ty->h,
                             ty->pid > 0 ? ty->pid : -1,
                             backlog_store_first_id(ty->backlog_store),
                             backlog_store_count(ty->backlog_store)) < 0)
     {
        _client_del(client);
        return;
     }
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
   client->attached_at = ecore_loop_time_get();
   _client_watch(client);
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
   termpty_resize(td->pty, resize->cols, resize->rows);
   /* termpty_resize() ends any synchronized update without calling the
    * change callback: flush now so that clients get the new size. */
   _flush_and_notify(td);
}

static Eina_Bool
_client_page_held(const Client *client, uint32_t page_id)
{
   /* page ids start at 0, so look for the node, not the data */
   return eina_list_data_find_list(client->held_pages,
                                   (void *)(uintptr_t)page_id) != NULL;
}

/* Release the holds on pages the store evicted since: the client has no
 * reason to, the list must not grow with the session, and the store keeps
 * an evicted page mapped until its last hold goes. */
static void
_client_pages_prune(Client *client)
{
   BacklogStore *backlog = client->td->pty->backlog_store;
   uint32_t first = backlog_store_first_id(backlog);

   while (client->held_pages &&
          (uintptr_t)eina_list_data_get(client->held_pages) < first)
     {
        uint32_t page_id = (uintptr_t)eina_list_data_get(client->held_pages);

        backlog_store_release(backlog, page_id);
        client->held_pages = eina_list_remove_list(client->held_pages,
                                                   client->held_pages);
     }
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

static void
_client_page_hold(Client *client, uint32_t page_id)
{
   client->held_pages = eina_list_sorted_insert(client->held_pages,
                                                _page_id_cmp,
                                                (void *)(uintptr_t)page_id);
   backlog_store_hold(client->td->pty->backlog_store, page_id);
}

static void _client_page_release(Client *client, uint32_t page_id);

/* If TYMUXD_PAGE_QUEUE_LOG names a file, append to it how many bytes of
 * output a PAGE reply waits behind. The daemon has no stderr to log to, and
 * the live tests have to see that a reply really queued, which no client
 * can tell from the bytes it receives: the socket buffer holds some of
 * them too. */
static void
_client_page_queue_log(size_t bytes_ahead)
{
   static const char *path;
   static Eina_Bool looked_up;
   char line[48];
   int fd, len;

   if (!looked_up)
     {
        path = getenv("TYMUXD_PAGE_QUEUE_LOG");
        looked_up = EINA_TRUE;
     }

   if (!path)
     return;
   fd = open(path, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0600);
   if (fd < 0)
     return;
   len = snprintf(line, sizeof(line), "page queued behind %zu\n",
                  bytes_ahead);
   if (write(fd, line, len) < 0)
     WRN("could not write '%s': %s", path, strerror(errno));
   close(fd);
}

/* Queue the reply in the output, ahead of what comes later, with a read-only
 * fd of the page memfd that _client_flush() passes along with it, so that a
 * full socket only delays the page. Returns EINA_FALSE if it was not
 * sent. The output limits are not checked here: past CLIENT_OUT_MAX the
 * queue timer drops a client that made no progress for CLIENT_OUT_GRACE,
 * and _client_send() drops it at once past CLIENT_OUT_HARD_MAX. */
static Eina_Bool
_client_page_fd_send(Client *client, const TermSrvMsgBacklogPageId *reply,
                     int page_fd)
{
   size_t length;
   QueuedFd *queued;

   if (eina_list_count(client->queued_fds) >= TERMSRV_READER_FDS_MAX)
     {
        WRN("client %d asks for too many pages", client->fd);
        _client_hang_up(client);
        return EINA_FALSE;
     }
   length = sizeof(TermSrvMsgHdr) + sizeof(*reply);
   queued = malloc(sizeof(*queued));
   if (!queued)
     {
        _client_page_refuse(client, reply);
        return EINA_FALSE;
     }
   queued->fd = termsrv_fd_read_only(page_fd);
   if (queued->fd < 0)
     {
        free(queued);
        _client_page_refuse(client, reply);
        return EINA_FALSE;
     }
   /* in the FIFO before the message: sending it already tries to flush, and
    * queued may be gone when that returns */
   queued->offset = eina_binbuf_length_get(client->out);
   queued->length = length;
   _client_page_queue_log(queued->offset);
   client->queued_fds = eina_list_append(client->queued_fds, queued);
   if (!_client_send(client, TSRV_MSG_BACKLOG_PAGE, reply, sizeof(*reply)))
     {
        _client_hang_up(client);
        return EINA_FALSE;
     }
   return EINA_TRUE;
}

/* Answer the oldest PAGE_REQ with fd, the memfd of its page or -1. A page
 * that exists but cannot be exported is answered without a memfd, so the
 * client stops waiting for it. An evicted page gets no reply. A client holds
 * every page it was sent: the hold of a refused request goes, and a later
 * request for the same page that is sent takes it again. */
static void
_client_page_answer(Client *client, int fd)
{
   ClientPageReq *req = eina_list_data_get(client->page_reqs);
   TermSrvMsgBacklogPageId reply = { req->page_id };
   Eina_Bool sent = EINA_FALSE;

   client->page_reqs = eina_list_remove_list(client->page_reqs,
                                             client->page_reqs);
   client->page_waiting = EINA_FALSE;
   if (fd >= 0)
     sent = _client_page_fd_send(client, &reply, fd);
   else if (backlog_store_page_exists(client->td->pty->backlog_store,
                                      req->page_id))
     _client_page_refuse(client, &reply);
   if (!sent && req->hold_taken)
     _client_page_release(client, req->page_id);
   else if (sent && !_client_page_held(client, req->page_id))
     _client_page_hold(client, req->page_id);
   free(req);
}

static void _client_page_reqs_run(Client *client);

/* The store has the memfd of page_id ready. Every client whose oldest
 * request waits on that page gets the same, so the first one found takes
 * it: each request that waited is called back once, those of the clients
 * gone since included. */
static void
_client_page_ready(void *data, uint32_t page_id, int fd)
{
   TermDTymux *td = data;
   Eina_List *l;
   Client *client;

   EINA_LIST_FOREACH(td->clients, l, client)
     {
        ClientPageReq *req = eina_list_data_get(client->page_reqs);

        if (!client->page_waiting || (req->page_id != page_id))
          continue;
        _client_page_answer(client, fd);
        _client_page_reqs_run(client);
        return;
     }
}

/* Ask the store for the page of the oldest request, then for the next
 * ones, as long as it has them at once. */
static void
_client_page_reqs_run(Client *client)
{
   if (client->page_reqs_running)
     return;
   client->page_reqs_running = EINA_TRUE;
   while (!client->dead && !client->page_waiting && client->page_reqs)
     {
        ClientPageReq *req = eina_list_data_get(client->page_reqs);

        client->page_waiting = EINA_TRUE;
        if (!backlog_store_page_fd_async(client->td->pty->backlog_store,
                                         req->page_id, _client_page_ready,
                                         client->td))
          _client_page_answer(client, -1);
     }
   client->page_reqs_running = EINA_FALSE;
}

/* Drop the requests for pages evicted since: a reset replaces the store,
 * whose pages are never answered for. Their holds go with the client's. */
static void
_client_page_reqs_prune(Client *client)
{
   uint32_t first = backlog_store_first_id(client->td->pty->backlog_store);
   Eina_List *l, *l_next;
   ClientPageReq *req;

   EINA_LIST_FOREACH_SAFE(client->page_reqs, l, l_next, req)
     {
        if (req->page_id >= first)
          continue;
        if (l == client->page_reqs)
          client->page_waiting = EINA_FALSE;
        client->page_reqs = eina_list_remove_list(client->page_reqs, l);
        free(req);
     }
}

/* The client holds the page from its request on, so that the store keeps
 * the memfd it rebuilds for it. An unknown or evicted page gets no
 * reply. */
static void
_client_page_request(Client *client, uint32_t page_id)
{
   BacklogStore *backlog = client->td->pty->backlog_store;
   ClientPageReq *req;

   _client_pages_prune(client);
   _client_page_reqs_prune(client);
   if (!backlog_store_page_exists(backlog, page_id))
     return;
   if (eina_list_count(client->page_reqs) >= TERMSRV_READER_FDS_MAX)
     {
        WRN("client %d asks for too many pages", client->fd);
        _client_hang_up(client);
        return;
     }
   req = malloc(sizeof(*req));
   if (!req)
     {
        TermSrvMsgBacklogPageId reply = { page_id };

        _client_page_refuse(client, &reply);
        return;
     }
   req->page_id = page_id;
   req->hold_taken = !_client_page_held(client, page_id);
   if (req->hold_taken)
     _client_page_hold(client, page_id);
   client->page_reqs = eina_list_append(client->page_reqs, req);
   _client_page_reqs_run(client);
}

static void
_client_page_release(Client *client, uint32_t page_id)
{
   if (!_client_page_held(client, page_id))
     return;
   client->held_pages = eina_list_remove(client->held_pages,
                                         (void *)(uintptr_t)page_id);
   backlog_store_release(client->td->pty->backlog_store, page_id);
}

static void
_client_map_send(Client *client, const TermSrvMsgBacklogMapReq *req)
{
   unsigned char *buf;
   uint32_t len;

   buf = malloc(TERMSRV_MAX_MSG_PAYLOAD);
   if (!buf)
      return;
   len = backlog_store_map_write(client->td->pty->backlog_store,
                                 req->first_page_id, req->count, buf,
                                 TERMSRV_MAX_MSG_PAYLOAD);
   if (len > 0 && !_client_send(client, TSRV_MSG_BACKLOG_MAP, buf, len))
     _client_hang_up(client);
   free(buf);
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
         if (_client_may_send_input(client))
           {
              TermDTymux *td = client->td;

              if (termpty_write_buffer_len(td->pty) + size >
                  CLIENT_IN_HARD_MAX)
                {
                   WRN("client %d overran the input buffer", client->fd);
                   return EINA_FALSE;
                }
              termpty_write(td->pty, payload, size);
              if (!td->input_paused &&
                  termpty_write_buffer_len(td->pty) > CLIENT_IN_MAX)
                _input_pause(td);
           }
         break;
      case TSRV_MSG_RESIZE:
         if (size == sizeof(TermSrvMsgResize))
           _client_resize(client, payload);
         break;
      case TSRV_MSG_BACKLOG_PAGE_REQ:
         if (size == sizeof(TermSrvMsgBacklogPageId))
           _client_page_request(client,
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
   ClientPageReq *req;
   QueuedFd *queued;

   if (client->handler)
     ecore_main_fd_handler_del(client->handler);
   close(client->fd);
   eina_binbuf_free(client->out);
   termsrv_reader_clear(&client->reader);
   eina_list_free(client->held_pages);
   EINA_LIST_FREE(client->page_reqs, req)
     free(req);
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
        _client_watch(resumed);
        if (!_client_send(resumed, TSRV_MSG_RESUME, NULL, 0))
          _client_hang_up(resumed);
     }
   if (!client->dispatching)
     _client_free(client);
}

/* Drop the clients whose output queue is past the soft limit while they
 * made no progress for the grace period: a stopped client frees its
 * memory, a slow one that keeps reading is left alone. The same goes for
 * the clients with input waiting for a shell that stopped reading. Runs on
 * a timer so a client is dropped even when no more messages arrive. */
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
   if (td->input_paused && now - td->input_progress > CLIENT_IN_GRACE)
     {
        EINA_LIST_FOREACH_SAFE(td->clients, l, l_next, client)
          {
             if (!_client_may_send_input(client) ||
                 now - MAX(td->input_progress, client->attached_at) <=
                 CLIENT_IN_GRACE ||
                 !_client_has_input_waiting(client))
               continue;
             WRN("client %d has input the shell does not read",
                 client->fd);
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

static Eina_Bool
_cb_backlog_timer(void *data)
{
   TermDTymux *td = data;

   /* Nothing reads the daemon's ring between resizes: follow the head here,
    * so that its view lets go of the heads it left. */
   termpty_backlog_follow(td->pty);
   backlog_store_maintain(td->pty->backlog_store, ecore_time_get());
   return ECORE_CALLBACK_RENEW;
}

uint32_t
termd_tymux_scrollback_get(void)
{
   Config *config;
   int scrollback;

   config_init();
   config = config_load();
   scrollback = config ? config->scrollback : 0;
   config_del(config);
   config_shutdown();
   return scrollback < 1 ? 1 : scrollback;
}

TermDTymux *
termd_tymux_new(const char *name, const char *cmd)
{
   TermDTymux *td;
   char memfd_name[128];
   int rw_fd = -1;

   td = calloc(1, sizeof(*td));
   if (!td)
     return NULL;
   td->shm_fd = -1;

   td->config = calloc(1, sizeof(Config));
   if (!td->config)
     goto err;
   td->config->term_type = TERM_TYPE_XTERM_256COLOR;

   snprintf(memfd_name, sizeof(memfd_name), "tymux-%s", name);
   rw_fd = memfd_create(memfd_name, MFD_CLOEXEC | MFD_ALLOW_SEALING);
   if (rw_fd < 0)
     {
        ERR("memfd_create: %s", strerror(errno));
        goto err;
     }
   if (ftruncate(rw_fd, TERMSRV_SHM_TOTAL_SIZE) < 0)
     {
        ERR("ftruncate: %s", strerror(errno));
        goto err;
     }
   td->shm = mmap(NULL, TERMSRV_SHM_TOTAL_SIZE, PROT_READ | PROT_WRITE,
                  MAP_SHARED, rw_fd, 0);
   if (td->shm == MAP_FAILED)
     {
        ERR("mmap: %s", strerror(errno));
        td->shm = NULL;
        goto err;
     }
   if (termsrv_memfd_seal(rw_fd) < 0)
     {
        ERR("sealing the screen memfd: %s", strerror(errno));
        goto err;
     }
#if defined(F_SEAL_FUTURE_WRITE)
   if (!(fcntl(rw_fd, F_GET_SEALS) & F_SEAL_FUTURE_WRITE))
#endif
     WRN("no F_SEAL_FUTURE_WRITE (Linux < 5.1): a client that reopens its "
         "memfds can write to them");
   /* what clients get: they only read the screen */
   td->shm_fd = termsrv_fd_read_only(rw_fd);
   if (td->shm_fd < 0)
     {
        ERR("read-only screen memfd: %s", strerror(errno));
        goto err;
     }
   close(rw_fd);
   rw_fd = -1;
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
   td->pty->cb.write_progress.func = _cb_pty_write_progress;
   td->pty->cb.write_progress.data = td;
   /* termpty_new() made no store for the scrollback of 0 it was given:
    * the session's is in memfds, for the clients to map */
   termpty_backlog_store_backing_set(td->pty, BACKLOG_STORE_MEMFD);
   td->pty->backlog_head_only = 1;
   td->config->scrollback = termd_tymux_scrollback_get();
   termpty_backlog_size_set(td->pty, td->config->scrollback);
   if (!td->pty->backlog_store)
     goto err;
   td->backlog_timer = ecore_timer_add(BACKLOG_MAINTAIN_SECONDS,
                                       _cb_backlog_timer, td);
   if (!td->backlog_timer)
     goto err;

   td->queue_timer = ecore_timer_add(1.0, _cb_queue_check, td);

   _screen_flush(td);
   return td;

err:
   if (rw_fd >= 0)
     close(rw_fd);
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
   if (td->backlog_timer)
     ecore_timer_del(td->backlog_timer);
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
   free(td->config);
   free(td);
}

#if defined(BINARY_TYTEST)
#include <assert.h>

static Eina_Bool
_test_fd_cb(void *data EINA_UNUSED, Ecore_Fd_Handler *handler EINA_UNUSED)
{
   return EINA_TRUE;
}

/* Test: a page reply never drops a client at the soft output limit. The
 * policy documented at the top of this file drops a client past
 * CLIENT_OUT_MAX only after CLIENT_OUT_GRACE seconds without progress,
 * which the queue timer enforces, and at once only past
 * CLIENT_OUT_HARD_MAX. The socket is filled first so _client_flush()
 * takes no byte and the queue stays where the test put it; a shutdown()
 * would make the next send fail with EPIPE, a full socket with EAGAIN. */
int
tytest_termd_tymux_page_reply_soft_limit(void)
{
   TermDTymux td;
   Termpty ty;
   Client client;
   BacklogStore *bs;
   Termcell row[4];
   QueuedFd *queued;
   Eina_List *l, *l_next;
   char buf[65536], byte = 'x', *fill;
   ssize_t n;
   int sv[2];

   /* _client_flush() sets the fd handler active, which needs ecore up;
    * the unit-test path runs before main() ever initializes it. */
   ecore_init();
   memset(&td, 0, sizeof(td));
   memset(&ty, 0, sizeof(ty));
   memset(&client, 0, sizeof(client));
   td.pty = &ty;
   bs = backlog_store_new("test", BACKLOG_STORE_MEMFD, 1000);
   assert(bs);
   ty.backlog_store = bs;
   memset(row, 0, sizeof(row));
   row[0].codepoint = 'a';
   assert(backlog_store_append(bs, row, 4, BACKLOG_STORE_NEW, EINA_FALSE,
                               NULL));
   assert(backlog_store_page_exists(bs, backlog_store_first_id(bs)));

   assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
   client.fd = sv[0];
   client.td = &td;
   td.clients = eina_list_append(td.clients, &client);
   client.out = eina_binbuf_new();
   assert(client.out);
   client.handler = ecore_main_fd_handler_add(sv[0], ECORE_FD_READ,
                                              _test_fd_cb, NULL, NULL, NULL);
   assert(client.handler);

   /* fill the socket, so the flush cannot take any byte away */
   assert(fcntl(sv[0], F_SETFL, O_NONBLOCK) == 0);
   do
     n = send(sv[0], buf, sizeof(buf), MSG_NOSIGNAL);
   while (n > 0);
   assert(n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK));

   /* past the soft limit, under the hard one: the reply queues with its
    * memfd and the client stays connected */
   fill = malloc(CLIENT_OUT_MAX + 4096);
   assert(fill);
   memset(fill, 'y', CLIENT_OUT_MAX + 4096);
   eina_binbuf_append_length(client.out, (unsigned char *)fill,
                             CLIENT_OUT_MAX + 4096);
   free(fill);

   _client_page_request(&client, backlog_store_first_id(bs));

   n = send(sv[0], &byte, 1, MSG_DONTWAIT | MSG_NOSIGNAL);
   assert(n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK));
   assert(eina_list_count(client.queued_fds) == 1);

   /* past the hard limit the client is still dropped at once */
   eina_binbuf_reset(client.out);
   fill = malloc(CLIENT_OUT_HARD_MAX + 4096);
   assert(fill);
   memset(fill, 'y', CLIENT_OUT_HARD_MAX + 4096);
   eina_binbuf_append_length(client.out, (unsigned char *)fill,
                             CLIENT_OUT_HARD_MAX + 4096);
   free(fill);

   _client_page_request(&client, backlog_store_first_id(bs));

   n = send(sv[0], &byte, 1, MSG_DONTWAIT | MSG_NOSIGNAL);
   assert(n < 0 && errno == EPIPE);

   EINA_LIST_FOREACH_SAFE(client.queued_fds, l, l_next, queued)
     {
        close(queued->fd);
        free(queued);
     }
   eina_list_free(client.queued_fds);
   eina_list_free(td.clients);
   ecore_main_fd_handler_del(client.handler);
   eina_binbuf_free(client.out);
   close(sv[0]);
   close(sv[1]);
   backlog_store_free(bs);
   return 0;
}
#endif /* BINARY_TYTEST */
