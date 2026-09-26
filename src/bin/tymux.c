#include "private.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/param.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <Eina.h>
#include <Ecore.h>
#include "termsrv.h"

typedef struct
{
   int                     sock;
   const TermSrvShmHeader *shm;
   /* copy of the screen being drawn, and of the last one drawn to only
    * send what changed, each with room for cells_cap cells */
   TermSrvCell            *cur, *prev;
   size_t                  cells_cap;
   bool                    prev_valid;
   uint32_t                prev_cols, prev_rows;
   TermSrvChord            chord;
   Eina_Binbuf            *chord_out; /* reused across _input_handle() calls */
   bool                    paused;
   bool                    running;
   TermSrvReader           reader;
   int                     exit_code;
   Ecore_Fd_Handler       *fdh_stdin, *fdh_sock, *fdh_winch;
   Ecore_Event_Handler    *eh_exit, *eh_hup;
   int                     winch_pipe[2];
} Proxy;

/* The attributes the terminal draws with */
typedef struct
{
   TermSrvAtt att;
   bool       valid;
} Pen;

static struct termios _orig_termios;
static bool _raw_mode = false;
/* the only fd handler allowed to touch: SIGWINCH has no Ecore event, so its
 * handler only wakes the main loop through this self-pipe */
static int _winch_pipe_write_fd = -1;

/* Output for the outer terminal is queued and written without blocking:
 * a slow terminal must not stall the main loop, which also has to read the
 * session's socket, or the daemon sees this client stop keeping up and
 * drops it. */
static Eina_Strbuf *_out_queue = NULL;
static Ecore_Fd_Handler *_out_fdh = NULL;
static Proxy *_proxy = NULL;
/* past this the outer terminal is not consuming anything at all */
#define OUT_QUEUE_MAX (8 << 20)

static void _out_pump(void);

static Eina_Bool
_cb_out_writable(void *data EINA_UNUSED, Ecore_Fd_Handler *fdh EINA_UNUSED)
{
   _out_pump();
   return ECORE_CALLBACK_RENEW;
}

static void
_out_pump(void)
{
   size_t len = eina_strbuf_length_get(_out_queue);

   if (len > 0)
     {
        ssize_t n = write(STDOUT_FILENO,
                          eina_strbuf_string_get(_out_queue), len);

        if (n < 0)
          {
             if (errno == EINTR)
               return;
             if (errno != EAGAIN && errno != EWOULDBLOCK)
               {
                  /* the outer terminal is gone */
                  if (_proxy)
                    _proxy->running = false;
                  return;
               }
             n = 0;
          }
        eina_strbuf_remove(_out_queue, 0, n);
        len -= n;
     }
   if (len > 0)
     {
        if (!_out_fdh)
          _out_fdh = ecore_main_fd_handler_add(STDOUT_FILENO,
                                                ECORE_FD_WRITE,
                                                _cb_out_writable, NULL,
                                                NULL, NULL);
     }
   else if (_out_fdh)
     {
        ecore_main_fd_handler_del(_out_fdh);
        _out_fdh = NULL;
     }
}

static void
_raw_mode_enter(void)
{
   struct termios t;

   if (tcgetattr(STDIN_FILENO, &_orig_termios) < 0)
     return;
   t = _orig_termios;
   cfmakeraw(&t);
   if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &t) == 0)
     _raw_mode = true;
}

static void
_raw_mode_leave(void)
{
   if (!_raw_mode)
     return;
   tcsetattr(STDIN_FILENO, TCSAFLUSH, &_orig_termios);
   _raw_mode = false;
}

/* async-signal-safe: only writes one byte to the self-pipe an Ecore_Fd_Handler
 * watches, to have the resize handled from the main loop like everything
 * else. */
static void
_cb_sigwinch(int sig __attribute__((unused)))
{
   if (_winch_pipe_write_fd >= 0)
     (void)!write(_winch_pipe_write_fd, "", 1);
}

static void
_write_all(const char *buf, size_t len)
{
   eina_strbuf_append_length(_out_queue, buf, len);
   if (eina_strbuf_length_get(_out_queue) > OUT_QUEUE_MAX && _proxy)
     _proxy->running = false;
   _out_pump();
}

static void
_write_str(const char *s)
{
   _write_all(s, strlen(s));
}

static void
_out_flush(Eina_Strbuf *out)
{
   _write_all(eina_strbuf_string_get(out), eina_strbuf_length_get(out));
   eina_strbuf_reset(out);
}

static void
_out_printf(Eina_Strbuf *out, const char *fmt, ...)
   __attribute__((format(printf, 2, 3)));

static void
_out_printf(Eina_Strbuf *out, const char *fmt, ...)
{
   va_list args;

   va_start(args, fmt);
   eina_strbuf_append_vprintf(out, fmt, args);
   va_end(args);
}

static void
_out_codepoint(Eina_Strbuf *out, uint32_t cp)
{
   char utf8[5] = { 0 };

   if (cp < 0x80)
     utf8[0] = cp;
   else if (cp < 0x800)
     {
        utf8[0] = 0xc0 | (cp >> 6);
        utf8[1] = 0x80 | (cp & 0x3f);
     }
   else if (cp < 0x10000)
     {
        utf8[0] = 0xe0 | (cp >> 12);
        utf8[1] = 0x80 | ((cp >> 6) & 0x3f);
        utf8[2] = 0x80 | (cp & 0x3f);
     }
   else
     {
        utf8[0] = 0xf0 | (cp >> 18);
        utf8[1] = 0x80 | ((cp >> 12) & 0x3f);
        utf8[2] = 0x80 | ((cp >> 6) & 0x3f);
        utf8[3] = 0x80 | (cp & 0x3f);
     }
   _out_printf(out, "%s", utf8);
}

/* color is 0xRRGGBB when is_rgb is set, otherwise it follows termpty's COL_*
 * numbering, or is an index in the 256 color palette when is256 is set. */
static void
_out_color(Eina_Strbuf *out, unsigned int color, bool is_rgb, bool is256,
           bool intense, bool is_bg)
{
   if (is_rgb)
     _out_printf(out, "\033[%d;2;%u;%u;%um", is_bg ? 48 : 38,
                 (color >> 16) & 0xff, (color >> 8) & 0xff, color & 0xff);
   else if (is256)
     _out_printf(out, "\033[%d;5;%um", is_bg ? 48 : 38, color);
   else if (color >= 1 && color <= 8)
     _out_printf(out, "\033[%um",
                 (is_bg ? (intense ? 100 : 40) : (intense ? 90 : 30))
                 + color - 1);
   else
     _out_printf(out, "\033[%dm", is_bg ? 49 : 39);
}

static void
_out_att(Eina_Strbuf *out, Pen *pen, const TermSrvAtt *att)
{
   const TermSrvAtt *p = pen->valid ? &pen->att : NULL;

   if (!p ||
       att->bold != p->bold || att->faint != p->faint ||
       att->italic != p->italic || att->underline != p->underline ||
       att->blink != p->blink || att->blink2 != p->blink2 ||
       att->inverse != p->inverse || att->invisible != p->invisible ||
       att->strike != p->strike || att->fraktur != p->fraktur ||
       att->framed != p->framed || att->encircled != p->encircled ||
       att->overlined != p->overlined)
     {
        _out_printf(out, "\033[0%s%s%s%s%s%s%s%s%s%s%s%s%sm",
                    att->bold ? ";1" : "",
                    att->faint ? ";2" : "",
                    att->italic ? ";3" : "",
                    att->underline ? ";4" : "",
                    att->blink ? ";5" : "",
                    att->blink2 ? ";6" : "",
                    att->inverse ? ";7" : "",
                    att->invisible ? ";8" : "",
                    att->strike ? ";9" : "",
                    att->fraktur ? ";20" : "",
                    att->framed ? ";51" : "",
                    att->encircled ? ";52" : "",
                    att->overlined ? ";53" : "");
        p = NULL;
     }
   if (!p || att->fg != p->fg || att->fgrgb != p->fgrgb ||
       att->fg256 != p->fg256 || att->fgintense != p->fgintense)
     _out_color(out, att->fg, att->fgrgb, att->fg256, att->fgintense, false);
   if (!p || att->bg != p->bg || att->bgrgb != p->bgrgb ||
       att->bg256 != p->bg256 || att->bgintense != p->bgintense)
     _out_color(out, att->bg, att->bgrgb, att->bg256, att->bgintense, true);
   pen->att = *att;
   pen->valid = true;
}

/* The right half of a double width character, drawn along with its left
 * half */
static bool
_cell_is_dblwidth_tail(const TermSrvCell *row, uint32_t x)
{
   return x > 0 && row[x].codepoint == 0 && row[x].att.dblwidth &&
      row[x - 1].codepoint != 0 && row[x - 1].att.dblwidth;
}

static void
_out_cell(Eina_Strbuf *out, Pen *pen, const TermSrvCell *cell)
{
   _out_att(out, pen, &cell->att);
   if (cell->codepoint < ' ' || cell->codepoint == 0x7f)
     _out_printf(out, " ");
   else
     _out_codepoint(out, cell->codepoint);
}

static bool
_cells_grow(Proxy *proxy, size_t cells)
{
   TermSrvCell *cur = realloc(proxy->cur, cells * sizeof(TermSrvCell));
   TermSrvCell *prev;

   if (!cur)
     return false;
   proxy->cur = cur;
   prev = realloc(proxy->prev, cells * sizeof(TermSrvCell));
   if (!prev)
     return false;
   proxy->prev = prev;
   proxy->cells_cap = cells;
   return true;
}

/* Draw the screen of the tymux, only the cells that changed since the last
 * frame unless full is set. What does not fit in the terminal is left out. */
static void
_screen_draw(Proxy *proxy, bool full)
{
   Pen pen = { .valid = false };
   TermSrvFrame frame;
   TermSrvCell *swap;
   uint32_t cols, rows, vis_cols, vis_rows, x, y;
   int32_t pen_x = -1, pen_y = -1;
   int res;
   struct winsize ws;
   Eina_Strbuf *out;

   /* a frame missed now is drawn fully with the next one */
   if (full)
     proxy->prev_valid = false;
   /* the daemon may resize again before the frame is read */
   while ((res = termsrv_shm_read(proxy->shm, &frame, proxy->cur,
                                  proxy->cells_cap)) > 0)
     {
        if (!_cells_grow(proxy, (size_t)frame.cols * frame.rows))
          return;
     }
   if (res < 0)
     return;
   out = eina_strbuf_new();
   EINA_SAFETY_ON_NULL_RETURN(out);
   cols = frame.cols;
   rows = frame.rows;
   vis_cols = cols;
   vis_rows = rows;
   if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 &&
       ws.ws_col > 0 && ws.ws_row > 0)
     {
        vis_cols = MIN(cols, ws.ws_col);
        vis_rows = MIN(rows, ws.ws_row);
     }
   if (!proxy->prev_valid ||
       cols != proxy->prev_cols || rows != proxy->prev_rows)
     full = true;

   /* Synchronized Output (mode 2026): the terminal shows the frame at once
    * instead of while it is being drawn. Terminals without it ignore it. */
   _out_printf(out, "\033[?2026h\033[?25l");
   if (full)
     _out_printf(out, "\033[0m\033[2J");

   for (y = 0; y < vis_rows; y++)
     {
        const TermSrvCell *row = proxy->cur + y * cols;
        const TermSrvCell *prev_row = proxy->prev + y * cols;

        for (x = 0; x < vis_cols; x++)
          {
             bool changed = full ||
                memcmp(&row[x], &prev_row[x], sizeof(TermSrvCell));

             if (!changed && row[x].att.dblwidth && x + 1 < cols)
               changed = memcmp(&row[x + 1], &prev_row[x + 1],
                                sizeof(TermSrvCell));
             if (!changed || _cell_is_dblwidth_tail(row, x))
               continue;
             if (pen_x != (int32_t)x || pen_y != (int32_t)y)
               _out_printf(out, "\033[%u;%uH", y + 1, x + 1);
             _out_cell(out, &pen, &row[x]);
             pen_y = y;
             pen_x = x + ((row[x].att.dblwidth && row[x].codepoint) ? 2 : 1);
          }
     }
   swap = proxy->prev;
   proxy->prev = proxy->cur;
   proxy->cur = swap;
   proxy->prev_valid = true;
   proxy->prev_cols = cols;
   proxy->prev_rows = rows;

   _out_printf(out, "\033[0m");
   if (frame.cursor_visible &&
       frame.cursor_x < vis_cols && frame.cursor_y < vis_rows)
     _out_printf(out, "\033[%u;%uH\033[?25h",
                 frame.cursor_y + 1, frame.cursor_x + 1);
   _out_printf(out, "\033[?2026l");
   _out_flush(out);
   eina_strbuf_free(out);
}

static void
_paused_draw(void)
{
   struct winsize ws = { .ws_col = 80, .ws_row = 24 };
   int x, y;
   char buf[64];

   ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws);
   y = ws.ws_row / 2;
   x = (ws.ws_col - (int)strlen(" PAUSED ")) / 2 + 1;
   snprintf(buf, sizeof(buf), "\033[0m\033[2J\033[%d;%dH\033[7m PAUSED \033[0m",
            MAX(y, 1), MAX(x, 1));
   _write_str(buf);
}

static void
_resize_send(Proxy *proxy)
{
   struct winsize ws;
   TermSrvMsgResize resize;

   if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) < 0 ||
       ws.ws_col == 0 || ws.ws_row == 0)
     return;
   resize.cols = MIN(ws.ws_col, TERMSRV_MAX_COLS);
   resize.rows = MIN(ws.ws_row, TERMSRV_MAX_ROWS);
   if (termsrv_msg_send(proxy->sock, TSRV_MSG_RESIZE,
                        &resize, sizeof(resize)) < 0)
     proxy->running = false;
}

static void
_detach(Proxy *proxy)
{
   termsrv_msg_send(proxy->sock, TSRV_MSG_DETACH, NULL, 0);
   proxy->running = false;
}

/* Forward what was typed, minus the detach chord (termsrv_chord_filter(),
 * shared with the native client's key input in termtymux.c). While paused,
 * only the chord is honored. */
static void
_input_handle(Proxy *proxy)
{
   char in[4096];
   ssize_t n;

   n = read(STDIN_FILENO, in, sizeof(in));
   if (n < 0 && errno == EINTR)
     return;
   if (n <= 0)
     {
        _detach(proxy);
        return;
     }
   eina_binbuf_reset(proxy->chord_out);
   if (termsrv_chord_filter(&proxy->chord, in, (int)n, proxy->chord_out))
     {
        _detach(proxy);
        return;
     }
   if (eina_binbuf_length_get(proxy->chord_out) > 0 && !proxy->paused &&
       termsrv_msg_send(proxy->sock, TSRV_MSG_INPUT,
                        eina_binbuf_string_get(proxy->chord_out),
                        (uint32_t)eina_binbuf_length_get(proxy->chord_out)) < 0)
     proxy->running = false;
}

static void
_title_set(const char *title, uint32_t size)
{
   uint32_t i;

   for (i = 0; i < size && title[i]; i++)
     {
        /* would end the sequence early */
        if ((unsigned char)title[i] < ' ' || title[i] == 0x7f)
          return;
     }
   _write_str("\033]2;");
   _write_all(title, i);
   _write_str("\a");
}

/* Returns true if the screen changed */
static bool
_msg_handle(Proxy *proxy, int type, void *payload, uint32_t size)
{
   switch (type)
     {
      case TSRV_MSG_NOTIFY:
         return true;
      case TSRV_MSG_TITLE:
         _title_set(payload, size);
         break;
      case TSRV_MSG_BELL:
         _write_str("\a");
         break;
      case TSRV_MSG_EXIT:
         if (size == sizeof(TermSrvMsgExit))
           proxy->exit_code = ((TermSrvMsgExit *)payload)->exit_code;
         proxy->running = false;
         break;
      case TSRV_MSG_PAUSE:
         proxy->paused = true;
         _paused_draw();
         break;
      case TSRV_MSG_RESUME:
         proxy->paused = false;
         _resize_send(proxy);
         _screen_draw(proxy, true);
         break;
      default:
         break;
     }
   return false;
}

/* Handle all the messages that arrived, drawing the screen once for them */
static void
_msgs_handle(Proxy *proxy)
{
   bool changed = false;
   void *payload;
   uint32_t size;
   int type = 0;

   if (termsrv_reader_fill(&proxy->reader, proxy->sock) < 0)
     proxy->running = false;
   while (proxy->running &&
          (type = termsrv_reader_next(&proxy->reader, &payload, &size)) > 0)
     {
        changed |= _msg_handle(proxy, type, payload, size);
        free(payload);
     }
   if (type < 0 || proxy->reader.eof)
     proxy->running = false;
   if (changed && proxy->running && !proxy->paused)
     _screen_draw(proxy, false);
}

static void
_winch_handler_set(void (*handler)(int))
{
   struct sigaction sa;

   memset(&sa, 0, sizeof(sa));
   sigemptyset(&sa.sa_mask);
   sa.sa_handler = handler;
   sigaction(SIGWINCH, &sa, NULL);
}

static Eina_Bool
_cb_fd_stdin(void *data, Ecore_Fd_Handler *fdh __attribute__((unused)))
{
   Proxy *proxy = data;

   _input_handle(proxy);
   if (!proxy->running)
     ecore_main_loop_quit();
   return ECORE_CALLBACK_RENEW;
}

static Eina_Bool
_cb_fd_sock(void *data, Ecore_Fd_Handler *fdh __attribute__((unused)))
{
   Proxy *proxy = data;

   _msgs_handle(proxy);
   if (!proxy->running)
     ecore_main_loop_quit();
   return ECORE_CALLBACK_RENEW;
}

static Eina_Bool
_cb_fd_winch(void *data, Ecore_Fd_Handler *fdh)
{
   Proxy *proxy = data;
   char drain[64];
   int fd = ecore_main_fd_handler_fd_get(fdh);
   ssize_t n;

   /* the pipe is non-blocking: this drains it down to EAGAIN, not to a
    * literal 0-byte read, since the write end is never closed */
   do
     n = read(fd, drain, sizeof(drain));
   while (n > 0 || (n < 0 && errno == EINTR));
   if (!proxy->paused)
     {
        _resize_send(proxy);
        _screen_draw(proxy, true);
        if (!proxy->running)
          ecore_main_loop_quit();
     }
   return ECORE_CALLBACK_RENEW;
}

static Eina_Bool
_cb_sig_exit(void *data, int type __attribute__((unused)),
            void *event __attribute__((unused)))
{
   Proxy *proxy = data;

   _detach(proxy);
   ecore_main_loop_quit();
   return ECORE_CALLBACK_DONE;
}

/* Take over the terminal to show the tymux until detached or until its
 * shell exits. Returns the exit code of the shell. */
static int
_proxy_run(int sock)
{
   Proxy proxy = { .sock = sock, .running = true };
   TermSrvMsgAttached attached;
   void *shm;
   int shm_fd, out_flags;
   struct timeval timeout = { .tv_sec = 5, .tv_usec = 0 };

   _out_queue = eina_strbuf_new();
   _proxy = &proxy;
   out_flags = fcntl(STDOUT_FILENO, F_GETFL, 0);
   if (out_flags >= 0)
     fcntl(STDOUT_FILENO, F_SETFL, out_flags | O_NONBLOCK);

   /* do not hang on a daemon that does not answer */
   setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
   if (termsrv_recv_attached(sock, &shm_fd, &attached) < 0)
     {
        fprintf(stderr, "tymux: no valid answer from tymuxd\n");
        goto err_early;
     }
   timeout.tv_sec = 0;
   setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
   shm = mmap(NULL, TERMSRV_SHM_TOTAL_SIZE, PROT_READ, MAP_SHARED, shm_fd, 0);
   close(shm_fd);
   if (shm == MAP_FAILED)
     {
        perror("tymux: mmap");
        goto err_early;
     }
   proxy.shm = shm;
   if (proxy.shm->magic != TERMSRV_SHM_MAGIC ||
       proxy.shm->version != TERMSRV_SHM_VERSION)
     {
        fprintf(stderr, "tymux: tymuxd speaks another protocol version\n");
        munmap(shm, TERMSRV_SHM_TOTAL_SIZE);
        goto err_early;
     }
   proxy.chord_out = eina_binbuf_new();
   if (!proxy.chord_out)
     {
        perror("tymux: malloc");
        munmap(shm, TERMSRV_SHM_TOTAL_SIZE);
        goto err_early;
     }

   if (pipe2(proxy.winch_pipe, O_CLOEXEC | O_NONBLOCK) < 0)
     {
        perror("tymux: pipe");
        free(proxy.cur);
        free(proxy.prev);
        eina_binbuf_free(proxy.chord_out);
        munmap(shm, TERMSRV_SHM_TOTAL_SIZE);
        goto err_early;
     }
   _winch_pipe_write_fd = proxy.winch_pipe[1];

   signal(SIGPIPE, SIG_IGN);
   _winch_handler_set(_cb_sigwinch);
   proxy.eh_exit = ecore_event_handler_add(ECORE_EVENT_SIGNAL_EXIT,
                                           _cb_sig_exit, &proxy);
   proxy.eh_hup = ecore_event_handler_add(ECORE_EVENT_SIGNAL_HUP,
                                          _cb_sig_exit, &proxy);
   proxy.fdh_stdin = ecore_main_fd_handler_add(STDIN_FILENO,
                                               ECORE_FD_READ | ECORE_FD_ERROR,
                                               _cb_fd_stdin, &proxy,
                                               NULL, NULL);
   proxy.fdh_sock = ecore_main_fd_handler_add(sock,
                                              ECORE_FD_READ | ECORE_FD_ERROR,
                                              _cb_fd_sock, &proxy,
                                              NULL, NULL);
   proxy.fdh_winch = ecore_main_fd_handler_add(proxy.winch_pipe[0],
                                               ECORE_FD_READ,
                                               _cb_fd_winch, &proxy,
                                               NULL, NULL);
   _raw_mode_enter();
   _resize_send(&proxy);
   _screen_draw(&proxy, true);

   if (proxy.running)
     ecore_main_loop_begin();

   _raw_mode_leave();
   /* blocking again for the final write, so it cannot be cut short */
   if (out_flags >= 0)
     fcntl(STDOUT_FILENO, F_SETFL, out_flags);
   _winch_handler_set(SIG_DFL);
   _winch_pipe_write_fd = -1;
   if (proxy.fdh_stdin) ecore_main_fd_handler_del(proxy.fdh_stdin);
   if (proxy.fdh_sock) ecore_main_fd_handler_del(proxy.fdh_sock);
   if (proxy.fdh_winch) ecore_main_fd_handler_del(proxy.fdh_winch);
   if (_out_fdh) ecore_main_fd_handler_del(_out_fdh);
   _out_fdh = NULL;
   if (proxy.eh_exit) ecore_event_handler_del(proxy.eh_exit);
   if (proxy.eh_hup) ecore_event_handler_del(proxy.eh_hup);
   close(proxy.winch_pipe[0]);
   close(proxy.winch_pipe[1]);
   _write_str("\033[0m\033[?25h\r\n");
   free(proxy.cur);
   free(proxy.prev);
   eina_binbuf_free(proxy.chord_out);
   termsrv_reader_clear(&proxy.reader);
   munmap(shm, TERMSRV_SHM_TOTAL_SIZE);
   eina_strbuf_free(_out_queue);
   _out_queue = NULL;
   _proxy = NULL;
   return proxy.exit_code;

err_early:
   if (out_flags >= 0)
     fcntl(STDOUT_FILENO, F_SETFL, out_flags);
   eina_strbuf_free(_out_queue);
   _out_queue = NULL;
   _proxy = NULL;
   return 1;
}

/* Whether to ask a Terminology window that is running us to take this
 * session over natively (see _native_handoff_try()) instead of running
 * the inline proxy below.
 *
 * TERMINOLOGY is set by Terminology in the environment of the shells it
 * spawns, so its presence means our stdout is very likely a Terminology
 * terminal. $TMUX and $STY rule out the cases where that terminal is
 * multiplexed behind tmux or screen: the escape would only reach
 * whichever pane is currently attached to *that* multiplexer, not
 * necessarily us, and demoting the wrong pane's shell would be a
 * surprising thing to do. TYMUX_NO_NATIVE is the escape hatch for anyone
 * who wants the inline proxy regardless (e.g. scripting the CLI attach
 * from within Terminology itself). */
static bool
_native_handoff_allowed(void)
{
   if (getenv("TYMUX_NO_NATIVE")) return false;
   if (!getenv("TERMINOLOGY")) return false;
   if (getenv("TMUX") || getenv("STY")) return false;
   return true;
}

/* Emits Terminology's private native hand-off escape and returns true if
 * it was sent. For new_tab == false, the caller must exit without running
 * the inline proxy, as Terminology receiving it replaces this process's
 * controlling terminal with a shadow pty and closing our pty master will
 * end us via SIGHUP. For new_tab == true this process's own terminal is
 * left untouched (Terminology opens a new tab instead), so the caller
 * exits normally once the escape is sent. */
static bool
_native_handoff_try(const char *name, TermSrvAttachMode mode, bool new_tab)
{
   char esc[128];
   const char *variant;
   int n;

   if (!_native_handoff_allowed()) return false;

   switch (mode)
     {
      case TSRV_ATTACH_SHARED:
        variant = new_tab ? "atns;" : "ats;";
        break;
      case TSRV_ATTACH_READONLY:
        variant = new_tab ? "atnr;" : "atr;";
        break;
      default:
        variant = new_tab ? "atn;" : "at;";
        break;
     }
   n = snprintf(esc, sizeof(esc), "\033}%s%s", variant, name);
   if (n <= 0 || (size_t)n >= sizeof(esc)) return false;

   /* +1 to also send the NUL that terminates a Terminology escape. */
   if (fwrite(esc, 1, (size_t)n + 1, stdout) != (size_t)n + 1) return false;
   if (fflush(stdout) != 0) return false;
   return true;
}

static int
_attach(const char *name, TermSrvAttachMode mode, bool new_tab)
{
   const char *current = getenv("TYMUX_NAME");
   uint8_t mode_byte = mode;
   int sock, ret;

   if (current)
     fprintf(stderr, "tymux: warning: already inside tymux '%s'\n", current);
   sock = termsrv_connect(name);
   if (sock < 0)
     {
        fprintf(stderr, "tymux: no tymux named '%s'\n", name);
        return 1;
     }
   /* Checked liveness above so we never hand off a session that does not
    * exist; Terminology has no way to report that failure back to us. */
   if (_native_handoff_try(name, mode, new_tab))
     {
        close(sock);
        return 0;
     }
   if (new_tab)
     {
        /* Opening a new tab only makes sense as a hand-off to a running
         * Terminology: the inline proxy below takes over *this* terminal,
         * which is the opposite of what --new-tab asked for. Fail loudly
         * instead of silently falling back to a plain attach. */
        fprintf(stderr,
                "tymux: --new-tab only works inside Terminology"
                " (see tymux(1))\n");
        close(sock);
        return 1;
     }
   if (termsrv_msg_send(sock, TSRV_MSG_ATTACH, &mode_byte, 1) < 0)
     {
        perror("tymux: send");
        close(sock);
        return 1;
     }
   /* no use for power/timezone/D-Bus system monitoring in a terminal proxy,
    * and it would open a D-Bus connection on every attach */
   ecore_app_no_system_modules();
   ecore_init();
   ret = _proxy_run(sock);
   ecore_shutdown();
   close(sock);
   return ret;
}

static int
_cmd_attach(int argc, char **argv)
{
   TermSrvAttachMode mode = TSRV_ATTACH_HIJACK;
   const char *name = NULL;
   bool new_tab = false;
   int i;

   for (i = 2; i < argc; i++)
     {
        if (!strcmp(argv[i], "-s") || !strcmp(argv[i], "--shared"))
          mode = TSRV_ATTACH_SHARED;
        else if (!strcmp(argv[i], "-r") || !strcmp(argv[i], "--readonly"))
          mode = TSRV_ATTACH_READONLY;
        else if (!strcmp(argv[i], "--new-tab"))
          new_tab = true;
        else if (argv[i][0] == '-' || name)
          {
             fprintf(stderr, "tymux attach: unexpected argument '%s'\n",
                     argv[i]);
             return 1;
          }
        else
          name = argv[i];
     }
   if (!name)
     {
        fprintf(stderr,
                "Usage: tymux attach [--shared|--readonly] [--new-tab]"
                " NAME\n");
        return 1;
     }
   return _attach(name, mode, new_tab);
}

static int
_cmd_new(int argc, char **argv)
{
   const char *name = (argc > 2) ? argv[2] : "default";
   int sock;

   if (argc > 3 || termsrv_name_check(name) < 0)
     {
        fprintf(stderr, "Usage: tymux new [NAME]\n"
                "NAME must not start with '-', contain '/' or be longer"
                " than %d bytes\n", TERMSRV_NAME_MAX);
        return 1;
     }
   sock = termsrv_connect(name);
   if (sock >= 0)
     {
        close(sock);
        fprintf(stderr, "tymux: '%s' is already running, use:"
                " tymux attach %s\n", name, name);
        return 1;
     }
   if (termsrv_daemon_spawn(name) < 0)
     {
        fprintf(stderr, "tymux: could not start tymuxd for '%s'\n", name);
        return 1;
     }
   return _attach(name, TSRV_ATTACH_HIJACK, false);
}

static int
_cmd_list(void)
{
   const size_t suffix_len = strlen(".sock");
   char dir_path[4096];
   Eina_Iterator *it;
   const Eina_File_Direct_Info *info;

   if (termsrv_tymux_dir(dir_path, sizeof(dir_path)) < 0)
     return 1;
   it = eina_file_direct_ls(dir_path);
   if (!it)
     return 0;
   EINA_ITERATOR_FOREACH(it, info)
     {
        const char *base = info->path + info->name_start;
        char name[TERMSRV_NAME_MAX + 1];
        size_t len = info->name_length;
        int sock;

        if (len <= suffix_len || len - suffix_len > TERMSRV_NAME_MAX ||
            strcmp(base + len - suffix_len, ".sock"))
          continue;
        memcpy(name, base, len - suffix_len);
        name[len - suffix_len] = '\0';
        sock = termsrv_connect(name);
        if (sock < 0)
          continue;
        close(sock);
        printf("%s\n", name);
     }
   eina_iterator_free(it);
   return 0;
}

static int
_cmd_kill(int argc, char **argv)
{
   const struct timespec delay = { .tv_sec = 0, .tv_nsec = 10 * 1000 * 1000 };
   int sock, i;

   if (argc != 3)
     {
        fprintf(stderr, "Usage: tymux kill NAME\n");
        return 1;
     }
   sock = termsrv_connect(argv[2]);
   if (sock < 0)
     {
        fprintf(stderr, "tymux: no tymux named '%s'\n", argv[2]);
        return 1;
     }
   if (termsrv_daemon_kill(sock) < 0)
     {
        perror("tymux: kill");
        close(sock);
        return 1;
     }
   close(sock);
   for (i = 0; i < 300; i++)
     {
        nanosleep(&delay, NULL);
        sock = termsrv_connect(argv[2]);
        if (sock < 0)
          return 0;
        close(sock);
     }
   fprintf(stderr, "tymux: '%s' did not exit\n", argv[2]);
   return 1;
}

static void
_usage(const char *argv0)
{
   printf("Usage: %s COMMAND [ARGS]\n"
          "Keep shells running in the background and use them from any\n"
          "terminal.\n"
          "\n"
          "Commands:\n"
          "  new [NAME]            Start a shell called NAME (\"default\")\n"
          "                        and attach to it\n"
          "  attach [-s|-r] [--new-tab] NAME\n"
          "                        Show NAME in this terminal, pausing the\n"
          "                        terminal it was attached to\n"
          "    -s, --shared        Type along with the other terminals\n"
          "    -r, --readonly      Only watch\n"
          "    --new-tab           Open a new tab instead (only works\n"
          "                        inside Terminology)\n"
          "  list                  List the running shells\n"
          "  kill NAME             Hang up the shell called NAME\n"
          "\n"
          "Detach with Ctrl+b d. See tymux(1).\n",
          argv0);
}

static int
_run(int argc, char **argv)
{
   const char *cmd = (argc > 1) ? argv[1] : NULL;

   if (!cmd)
     {
        _usage(argv[0]);
        return 1;
     }
   if (!strcmp(cmd, "new"))
     return _cmd_new(argc, argv);
   if (!strcmp(cmd, "attach"))
     return _cmd_attach(argc, argv);
   if (!strcmp(cmd, "list"))
     return _cmd_list();
   if (!strcmp(cmd, "kill"))
     return _cmd_kill(argc, argv);
   if (!strcmp(cmd, "-h") || !strcmp(cmd, "--help"))
     {
        _usage(argv[0]);
        return 0;
     }
   fprintf(stderr, "tymux: unknown command '%s'\n", cmd);
   _usage(argv[0]);
   return 1;
}

int
main(int argc, char **argv)
{
   int ret;

   eina_init();
   ret = _run(argc, argv);
   eina_shutdown();
   return ret;
}
