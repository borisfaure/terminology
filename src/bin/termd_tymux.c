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
   Eina_Bool         dirty : 1;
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
static void _client_free(Client *client);

/* For a client that missed a message, when it cannot be deleted right away:
 * its fd handler sees the end of file and deletes it. */
static void
_client_hang_up(Client *client)
{
   WRN("dropping client %d", client->fd);
   shutdown(client->fd, SHUT_RDWR);
}

/* Send what the socket takes without blocking, watching for it to take
 * more if needed. Returns EINA_FALSE if the client is gone. */
static Eina_Bool
_client_flush(Client *client)
{
   size_t len = eina_binbuf_length_get(client->out);
   ssize_t n;

   if (len > 0)
     {
        n = send(client->fd, eina_binbuf_string_get(client->out), len,
                 MSG_DONTWAIT | MSG_NOSIGNAL);
        if (n < 0)
          {
             if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
               return EINA_FALSE;
             n = 0;
          }
        eina_binbuf_remove(client->out, 0, n);
        len -= n;
        if (n > 0)
          client->last_progress = ecore_loop_time_get();
     }
   ecore_main_fd_handler_active_set(client->handler,
                                    ECORE_FD_READ | (len ? ECORE_FD_WRITE : 0));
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

static void
_cb_pty_exited(void *data)
{
   TermDTymux *td = data;
   TermSrvMsgExit msg_exit = { .exit_code = td->pty->exit_code };

   if (td->dirty)
     _flush_and_notify(td);
   _broadcast(td, TSRV_MSG_EXIT, &msg_exit, sizeof(msg_exit));
   ecore_main_loop_quit();
}

static void
_client_attach(Client *client, TermSrvAttachMode mode)
{
   TermDTymux *td = client->td;
   Termpty *ty = td->pty;
   Eina_List *l;
   Client *other;

   if (termsrv_send_attached(client->fd, td->shm_fd, ty->w, ty->h,
                             ty->pid > 0 ? ty->pid : -1) < 0)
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
   if (client->handler)
     ecore_main_fd_handler_del(client->handler);
   close(client->fd);
   eina_binbuf_free(client->out);
   termsrv_reader_clear(&client->reader);
   free(client);
}

static void
_client_del(Client *client)
{
   TermDTymux *td = client->td;

   if (client->dead)
     return;
   client->dead = EINA_TRUE;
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
