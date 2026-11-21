#include "private.h"
#include <Elementary.h>
#include <Ecore_Input.h>
#include <Ecore_IMF.h>
#include <Ecore_IMF_Evas.h>
#include "termpty.h"
#include "termptyesc.h"
#include "termptynotify.h"
#include "termptyops.h"
#include "termptystatus.h"
#include "backlog.h"
#include "termsrv.h"
#include "backlog_store.h"
#include "backlog_view.h"
#include "backlog_window.h"
#include "utf8.h"
#include "simd/simd.h"
#include "keyin.h"
#if !defined(BINARY_TYFUZZ) && !defined(BINARY_TYTEST)
# include "win.h"
#endif
#include "termio.h"
#include "tytest.h"
#include "tytest_common.h"
#include <sys/types.h>
#include <signal.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <stdlib.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <limits.h>
#include <stdint.h>
#include <termios.h>
#if defined (__sun) || defined (__sun__)
# include <stropts.h>
#endif
#include <assert.h>

/* specific log domain to help debug only terminal code parser */
int _termpty_log_dom = -1;

#undef CRITICAL
#undef ERR
#undef WRN
#undef INF
#undef DBG

#define CRITICAL(...) EINA_LOG_DOM_CRIT(_termpty_log_dom, __VA_ARGS__)
#define ERR(...)      EINA_LOG_DOM_ERR(_termpty_log_dom, __VA_ARGS__)
#define WRN(...)      EINA_LOG_DOM_WARN(_termpty_log_dom, __VA_ARGS__)
#define INF(...)      EINA_LOG_DOM_INFO(_termpty_log_dom, __VA_ARGS__)
#define DBG(...)      TERMPTY_DBG(__VA_ARGS__)

void
termpty_init(void)
{
   simd_init();

   if (_termpty_log_dom >= 0) return;

   _termpty_log_dom = eina_log_domain_register("termpty", NULL);
   if (_termpty_log_dom < 0)
     EINA_LOG_CRIT("Could not create logging domain '%s'", "termpty");
}

void
termpty_shutdown(void)
{
   if (_termpty_log_dom < 0) return;
   eina_log_domain_unregister(_termpty_log_dom);
   _termpty_log_dom = -1;
}


Eina_Bool
termpty_can_handle_key(const Termpty *ty,
                       const Keys_Handler *khdl,
                       const Evas_Event_Key_Down *ev,
                       Keyin_Action action)
{
   // if term app asked for kbd lock - don't handle here
   if (ty->termstate.kbd_lock)
     return EINA_FALSE;
   // if app asked us to not do autorepeat - ignore press if is it is the same
   // timestamp as last one
   if ((ty->termstate.no_autorepeat) &&
       ((action == KEYIN_ACTION_REPEAT) ||
        (ev->timestamp == khdl->last_keyup)))
     return EINA_FALSE;
   return EINA_TRUE;
}




void
termpty_handle_buf(Termpty *ty, const Eina_Unicode *codepoints, int len)
{
   Eina_Unicode *c, *ce, *c2, *b, *d;
   int n, bytes;

   c = (Eina_Unicode *)codepoints;
   ce = &(c[len]);

   if (ty->buf)
     {
        b = ty->buf;
        /* grown geometrically, else realloc() copies it on each small read */
        if (ty->buflen + len + 1 > ty->bufsize)
          {
             size_t size = MAX(ty->bufsize * 2, ty->buflen + len + 1);

             b = realloc(ty->buf, size * sizeof(Eina_Unicode));
             if (!b)
               {
                  ERR(_("memerr: %s"), strerror(errno));
                  return;
               }
             ty->bufsize = size;
             DBG("realloc to %zu codepoints", size);
          }
        if (!ty->buf_have_zero)
          {
             d = &(b[ty->buflen]);
             ce = (Eina_Unicode *)codepoints + len;
             for (c = (Eina_Unicode *)codepoints; c < ce; c++, d++)
               {
                  *d = *c;
                  if (*c == 0x0)
                    {
                       ty->buf_have_zero = EINA_TRUE;
                       break;
                    }
               }
             for (; c < ce; c++, d++) *d = *c;
          }
        else
          {
             bytes = len * sizeof(Eina_Unicode);
             memcpy(&(b[ty->buflen]), codepoints, bytes);
          }
        ty->buf = b;
        ty->buflen += len;
        ty->buf[ty->buflen] = 0;
        c = ty->buf;
        ce = c + ty->buflen;
        while (c < ce)
          {
             n = termpty_handle_seq(ty, c, ce);
             if (n == 0)
               {
                  Eina_Unicode *tmp = ty->buf;

                  if (c == ty->buf) break;
                  ty->buf = NULL;
                  ty->buflen = 0;
                  bytes = ((char *)ce - (char *)c) + sizeof(Eina_Unicode);
                  DBG("malloc till %i", (int)(bytes - sizeof(Eina_Unicode)));
                  ty->buf = malloc(bytes);
                  if (!ty->buf)
                    {
                       ERR(_("memerr: %s"), strerror(errno));
                       free(tmp);
                       ty->seq_scanned = 0;
                       return;
                    }
                  ty->bufsize = bytes / sizeof(Eina_Unicode);
                  ty->buf_have_zero = EINA_FALSE;
                  for (d = ty->buf, c2 = c; c2 < ce; c2++, d++)
                    {
                       *d = *c2;
                       if (*c2 == 0x0)
                         {
                            ty->buf_have_zero = EINA_TRUE;
                            break;
                         }
                    }
                  for (; c2 < ce; c2++, d++) *d = *c2;
                  bytes = (char *)ce - (char *)c;
                  ty->buflen = bytes / sizeof(Eina_Unicode);
                  ty->buf[ty->buflen] = 0;
                  free(tmp);
                  break;
               }
             c += n;
          }
        if (c == ce)
          {
             if (ty->buf)
               {
                  ty->buf_have_zero = EINA_FALSE;
                  free(ty->buf);
                  ty->buf = NULL;
               }
             ty->buflen = 0;
          }
     }
   else
     {
        ty->buf_have_zero = EINA_TRUE;
        while (c < ce)
          {
             n = termpty_handle_seq(ty, c, ce);
             if (n == 0)
               {
                  bytes = ((char *)ce - (char *)c) + sizeof(Eina_Unicode);
                  ty->buf_have_zero = EINA_FALSE;
                  ty->buf = malloc(bytes);
                  ty->bufsize = bytes / sizeof(Eina_Unicode);
                  DBG("malloc %i", (int)(bytes - sizeof(Eina_Unicode)));
                  if (!ty->buf)
                    {
                       ERR(_("memerr: %s"), strerror(errno));
                       ty->seq_scanned = 0;
                    }
                  else
                    {
                       ty->buf_have_zero = EINA_FALSE;
                       for (d = ty->buf, c2 = c; c2 < ce; c2++, d++)
                         {
                            *d = *c2;
                            if (*c2 == 0x0)
                              {
                                 ty->buf_have_zero = EINA_TRUE;
                                 break;
                              }
                         }
                       for (; c2 < ce; c2++, d++) *d = *c2;
                       bytes = (char *)ce - (char *)c;
                       ty->buflen = bytes / sizeof(Eina_Unicode);
                       ty->buf[ty->buflen] = 0;
                    }
                  break;
               }
             c += n;
          }
     }
}

/* text area in pixels (grid * cell size), 0 when out of ushort range */
static void
_pty_winsize_fill(const Termpty *ty, struct winsize *sz)
{
   int64_t xp = (int64_t)ty->w * ty->cell_w;
   int64_t yp = (int64_t)ty->h * ty->cell_h;

   sz->ws_col = ty->w;
   sz->ws_row = ty->h;
   sz->ws_xpixel = ((xp >= 0) && (xp <= USHRT_MAX)) ? xp : 0;
   sz->ws_ypixel = ((yp >= 0) && (yp <= USHRT_MAX)) ? yp : 0;
}

void
termpty_size_report(Termpty *ty)
{
   struct winsize sz;
   char buf[64];
   int len;

   _pty_winsize_fill(ty, &sz);
   len = snprintf(buf, sizeof(buf), "\033[48;%u;%u;%u;%ut",
                  (unsigned int)sz.ws_row, (unsigned int)sz.ws_col,
                  (unsigned int)sz.ws_ypixel, (unsigned int)sz.ws_xpixel);
   termpty_write(ty, buf, len);
}

static void
_pty_size(Termpty *ty)
{
   struct winsize sz;

   _pty_winsize_fill(ty, &sz);
   ty->winsize_pending = EINA_FALSE;
   if (ty->fd >= 0)
     if (ioctl(ty->fd, TIOCSWINSZ, &sz) < 0)
       ERR(_("Size set ioctl failed: %s"), strerror(errno));
   if (ty->in_band_resize)
     termpty_size_report(ty);
}

static Eina_Bool
_handle_read(Termpty *ty, Eina_Bool false_on_empty)
{
   int len, reads;

   // read up to 64 * 4096 bytes
   for (reads = 0; reads < 64; reads++)
     {
        Eina_Unicode codepoint[4097];
        char buf[4097];
        char *rbuf = buf;
        int i, j, consumed;
        len = sizeof(buf) - 1;

        for (i = 0; i < (int)sizeof(ty->oldbuf) && ty->oldbuf[i] & 0x80; i++)
          {
             *rbuf = ty->oldbuf[i];
             rbuf++;
             len--;
          }
        errno = 0;
        len = read(ty->fd, rbuf, len);
        if ((len < 0 && !(errno == EAGAIN || errno == EINTR)) ||
            (len == 0 && errno != 0))
          {
             /* Do not print error if the child has exited */
             if (ty->pid != -1)
               {
                  ERR("error while reading from tty slave fd: %s", strerror(errno));
               }
             /* ecore cannot take a closed fd off its epoll set: on the
              * EBADF it rebuilds its whole main loop */
             if (ty->hand_fd)
               ecore_main_fd_handler_del(ty->hand_fd);
             ty->hand_fd = NULL;
             close(ty->fd);
             ty->fd = -1;
             return ECORE_CALLBACK_CANCEL;
          }
        if (len <= 0) break;

        for (i = 0; i < (int)sizeof(ty->oldbuf); i++)
          ty->oldbuf[i] = 0;

        len += rbuf - buf;

        /*
        printf(" I: ");
        int jj;
        for (jj = 0; jj < len; jj++)
          {
             if ((buf[jj] < ' ') || (buf[jj] >= 0x7f))
               printf("\033[33m%02x\033[0m", (unsigned char)buf[jj]);
             else
               printf("%c", buf[jj]);
          }
        printf("\n");
        */
        buf[len] = 0;
        // convert UTF8 to codepoint integers
        j = utf8_to_codepoints(buf, len, codepoint, &consumed);
        /* Retain a multibyte sequence cut in half by the read boundary. */
        for (i = 0; (i < len - consumed) && (i < (int)sizeof(ty->oldbuf)); i++)
          ty->oldbuf[i] = buf[consumed + i];
        codepoint[j] = 0;
//        DBG("---------------- handle buf %i", j);
        termpty_handle_buf(ty, codepoint, j);
     }
   if (ty->cb.change.func)
     ty->cb.change.func(ty->cb.change.data);
#if defined(BINARY_TYFUZZ) || defined(BINARY_TYTEST)
   if (len <= 0)
     {
        ty->exit_code = 0;
        ty->pid = -1;

        if (ty->hand_exe_exit)
          ecore_event_handler_del(ty->hand_exe_exit);
        ty->hand_exe_exit = NULL;
        if (ty->hand_fd)
          ecore_main_fd_handler_del(ty->hand_fd);
        ty->hand_fd = NULL;
        ty->fd = -1;
        ty->slavefd = -1;
        /* the child is gone: its working, blocked and idle records are stale */
        termpty_program_status_drop_transient(ty);
        if (ty->cb.exited.func)
          ty->cb.exited.func(ty->cb.exited.data);
        return ECORE_CALLBACK_CANCEL;
     }
#endif
   if ((false_on_empty) && (len <= 0))
     return ECORE_CALLBACK_CANCEL;

   return ECORE_CALLBACK_RENEW;
}

static Eina_Bool
_handle_write(Termpty *ty)
{
   struct ty_sb *sb = &ty->write_buffer;
   ssize_t len;

   if (!sb->len)
     return ECORE_CALLBACK_RENEW;

   len = write(ty->fd, sb->buf, sb->len);
   if (len < 0 && (errno != EINTR && errno != EAGAIN))
     {
        ERR(_("Could not write to file descriptor %d: %s"),
            ty->fd, strerror(errno));
        return ECORE_CALLBACK_CANCEL;
     }
   ty_sb_lskip(sb, len);
   if (len > 0 && ty->cb.write_progress.func)
     ty->cb.write_progress.func(ty->cb.write_progress.data);

   if (!sb->len && ty->hand_fd)
     ecore_main_fd_handler_active_set(ty->hand_fd,
                                      ECORE_FD_ERROR |
                                      ECORE_FD_READ);

   return ECORE_CALLBACK_RENEW;
}

static Eina_Bool
_fd_do(Termpty *ty, Ecore_Fd_Handler *fd_handler, Eina_Bool false_on_empty)
{
   if (ecore_main_fd_handler_active_get(fd_handler, ECORE_FD_ERROR))
     {
        DBG("error while doing I/O on tty slave fd");
        ty->hand_fd = NULL;
        return ECORE_CALLBACK_CANCEL;
     }
   if (ty->fd == -1)
     {
        ty->hand_fd = NULL;
        return ECORE_CALLBACK_CANCEL;
     }

   // it seems one can not read from this side of the pair if the other side
   // is closed
   if (ty->pid == -1)
     return ECORE_CALLBACK_CANCEL;

   if (ecore_main_fd_handler_active_get(fd_handler, ECORE_FD_READ))
     {
        if (!_handle_read(ty, false_on_empty))
          return ECORE_CALLBACK_CANCEL;
     }

   if (ecore_main_fd_handler_active_get(fd_handler, ECORE_FD_WRITE))
     {
        if (!_handle_write(ty))
          return ECORE_CALLBACK_CANCEL;
     }

   return ECORE_CALLBACK_PASS_ON;
}

static Eina_Bool
_cb_fd(void *data, Ecore_Fd_Handler *fd_handler)
{
   return _fd_do(data, fd_handler, EINA_FALSE);
}

static Eina_Bool
_cb_exe_exit(void *data,
             int _type EINA_UNUSED,
             void *event)
{
   Ecore_Exe_Event_Del *ev = event;
   Termpty *ty = data;
   Eina_Bool res;

   DBG("got exit (code:%d) on pid %d (ty->pid=%d)", ev->exit_code, ev->pid, ty->pid);
   if (ev->pid != ty->pid)
     return ECORE_CALLBACK_PASS_ON;
   ty->exit_code = ev->exit_code;

   ty->pid = -1;

   if (ty->hand_exe_exit)
     ecore_event_handler_del(ty->hand_exe_exit);
   ty->hand_exe_exit = NULL;

   /* Read everything till the end */
   res = ECORE_CALLBACK_PASS_ON;
   while (ty->hand_fd && res != ECORE_CALLBACK_CANCEL)
     {
        res = _fd_do(ty, ty->hand_fd, EINA_TRUE);
     }

   if (ty->hand_fd)
     ecore_main_fd_handler_del(ty->hand_fd);
   ty->hand_fd = NULL;
   if (ty->fd >= 0)
     close(ty->fd);
   ty->fd = -1;
   if (ty->slavefd >= 0)
     close(ty->slavefd);
   ty->slavefd = -1;

   /* the child is gone: its working, blocked and idle records are stale */
   termpty_program_status_drop_transient(ty);
   if (ty->cb.exited.func)
     ty->cb.exited.func(ty->cb.exited.data);

   return ECORE_CALLBACK_PASS_ON;
}


static void
_limit_coord(Termpty *ty)
{
   TERMPTY_RESTRICT_FIELD(ty->termstate.had_cr_x, 0, ty->w);
   TERMPTY_RESTRICT_FIELD(ty->termstate.had_cr_y, 0, ty->h);

   TERMPTY_RESTRICT_FIELD(ty->cursor_state.cx, 0, ty->w);
   TERMPTY_RESTRICT_FIELD(ty->cursor_state.cy, 0, ty->h);

   TERMPTY_RESTRICT_FIELD(ty->cursor_save[0].cx, 0, ty->w);
   TERMPTY_RESTRICT_FIELD(ty->cursor_save[0].cy, 0, ty->h);
   TERMPTY_RESTRICT_FIELD(ty->cursor_save[1].cx, 0, ty->w);
   TERMPTY_RESTRICT_FIELD(ty->cursor_save[1].cy, 0, ty->h);
}

void
termpty_resize_tabs(Termpty *ty, int old_w, int new_w)
{
    unsigned int *new_tabs;
    int i;
    size_t nb_elems;

    if ((new_w == old_w) && ty->tabs) return;

    nb_elems = ROUND_UP(new_w, 8);
    new_tabs = calloc(nb_elems, sizeof(unsigned int));
    if (!new_tabs) return;

    if (ty->tabs)
      {
         size_t n = old_w;
         if (nb_elems < n) n = nb_elems;
         if (n > 0) memcpy(new_tabs, ty->tabs, n * sizeof(unsigned int));
         free(ty->tabs);
      }

    ty->tabs = new_tabs;
    for (i = ROUND_UP(ty->w, TAB_WIDTH); i < new_w; i += TAB_WIDTH)
      {
         TAB_SET(ty, i);
      }
}

static Eina_Bool
_is_shell_valid(const char *cmd)
{
    struct stat st;

   if (!cmd)
     return EINA_FALSE;
   if (cmd[0] == '\0')
     return EINA_FALSE;
   if (cmd[0] != '/')
     {
        ERR("shell command '%s' is not an absolute path", cmd);
        return EINA_FALSE;
     }
   if (stat(cmd, &st) != 0)
     {
        ERR("shell command '%s' can not be stat(): %s", cmd, strerror(errno));
        return EINA_FALSE;
     }
   if ((st.st_mode & S_IFMT) != S_IFREG)
     {
        ERR("shell command '%s' is not a regular file", cmd);
        return EINA_FALSE;
     }
   if ((st.st_mode & S_IXOTH) == 0)
     {
        ERR("shell command '%s' is not executable", cmd);
        return EINA_FALSE;
     }
   return EINA_TRUE;
}

Termpty *
termpty_new(const char *cmd, Eina_Bool login_shell, const char *cd,
            int w, int h, int cell_w, int cell_h,
            Config *config, const char *title,
            Ecore_Window window_id)
{
   Termpty *ty;
   const char *pty;
   int mode;
   struct termios t;
   Eina_Bool needs_shell;
   const char *shell = NULL;
   const char *args[4] = {NULL, NULL, NULL, NULL};
   const char *arg0;

   ty = calloc(1, sizeof(Termpty));
   if (!ty) return NULL;
   ty->config = config;
   ty->w = w;
   ty->h = h;
   /* before the fork, so the first TIOCSWINSZ already carries it */
   ty->cell_w = cell_w;
   ty->cell_h = cell_h;
   ty->backlog_scrollback = config->scrollback;

   ty->screen = calloc(1, sizeof(Termcell) * ty->w * ty->h);
   if (!ty->screen)
     {
        ERR("Allocation of term %s %ix%i failed: %s",
            "screen", ty->w, ty->h, strerror(errno));
        goto err;
     }
   ty->screen2 = calloc(1, sizeof(Termcell) * ty->w * ty->h);
   if (!ty->screen2)
     {
        ERR("Allocation of term %s %ix%i failed: %s",
            "screen2", ty->w, ty->h, strerror(errno));
        goto err;
     }

   ty->hl.bitmap = calloc(1, HL_LINKS_MAX / 8); /* bit map for 1 << 16 elements */
   if (!ty->hl.bitmap)
     {
        ERR("Allocation of %d bytes failed: %s",
            HL_LINKS_MAX / 8, strerror(errno));
        goto err;
     }
   /* Mark id 0 as set */
   ty->hl.bitmap[0] = 1;

   termpty_resize_tabs(ty, 0, w);

   termpty_reset_state(ty);

   ty->circular_offset = 0;

#if defined(BINARY_TYFUZZ) || defined(BINARY_TYTEST)
   ty->fd = STDIN_FILENO;
   ty->hand_fd = ecore_main_fd_handler_add(ty->fd,
                                           ECORE_FD_READ | ECORE_FD_ERROR,
                                           _cb_fd, ty,
                                           NULL, NULL);
   _pty_size(ty);
   termpty_save_register(ty);
   return ty;
#endif

   needs_shell = ((!cmd) ||
                  (strpbrk(cmd, " |&;<>()$`\\\"'*?#") != NULL));
   DBG("cmd='%s' needs_shell=%u", cmd ? cmd : "", needs_shell);

   if (needs_shell)
     {
        shell = getenv("SHELL");
        if (!_is_shell_valid(shell))
          shell = NULL;
        if (!shell)
          {
             uid_t uid = getuid();
             struct passwd *pw = getpwuid(uid);
             if (pw) shell = pw->pw_shell;
          }
        if (!shell)
          {
             WRN(_("Could not find shell, falling back to %s"), "/bin/sh");
             shell = "/bin/sh";
          }
     }

   if (!needs_shell)
     args[0] = cmd;
   else
     {
        args[0] = shell;
        if (cmd)
          {
             args[1] = "-c";
             args[2] = cmd;
          }
     }
   arg0 = strrchr(args[0], '/');
   if (!arg0) arg0 = args[0];
   else arg0++;

   if (title)
     {
        ty->prop.title = eina_stringshare_add(title);
        ty->prop.user_title = eina_stringshare_add(title);
     }
   else
     ty->prop.title = eina_stringshare_add(arg0);

   ty->fd = posix_openpt(O_RDWR | O_NOCTTY);
   if (ty->fd < 0)
     {
        ERR(_("Function %s failed: %s"), "posix_openpt()", strerror(errno));
        goto err;
     }
   if (grantpt(ty->fd) != 0)
     {
        WRN(_("Function %s failed: %s"), "grantpt()",  strerror(errno));
     }
   if (unlockpt(ty->fd) != 0)
     {
        ERR(_("Function %s failed: %s"), "unlockpt()", strerror(errno));
        goto err;
     }
   pty = ptsname(ty->fd);
   ty->slavefd = open(pty, O_RDWR | O_NOCTTY);
   if (ty->slavefd < 0)
     {
        ERR(_("open() of pty '%s' failed: %s"), pty, strerror(errno));
        goto err;
     }

   mode = fcntl(ty->fd, F_GETFL, 0);
   if (mode < 0)
     {
        ERR(_("fcntl() on pty '%s' failed: %s"), pty, strerror(errno));
        goto err;
     }
   if (!(mode & O_NDELAY))
     if (fcntl(ty->fd, F_SETFL, mode | O_NDELAY))
       {
          ERR(_("fcntl() on pty '%s' failed: %s"), pty, strerror(errno));
          goto err;
       }

#if defined (__sun) || defined (__sun__)
   if (ioctl(ty->slavefd, I_PUSH, "ptem") < 0
       || ioctl(ty->slavefd, I_PUSH, "ldterm") < 0
       || ioctl(ty->slavefd, I_PUSH, "ttcompat") < 0)
     {
        ERR(_("ioctl() on pty '%s' failed: %s"), pty, strerror(errno));
        goto err;
     }
# endif

   if (tcgetattr(ty->slavefd, &t) < 0)
     {
        ERR("unable to tcgetattr: %s", strerror(errno));
        goto err;
     }
   t.c_cc[VERASE] =  (config->erase_is_del) ? 0x7f : 0x8;
#ifdef IUTF8
   t.c_iflag |= IUTF8;
#endif
   if (tcsetattr(ty->slavefd, TCSANOW, &t) < 0)
     {
        ERR("unable to tcsetattr: %s", strerror(errno));
        goto err;
     }

   ty->hand_exe_exit = ecore_event_handler_add(ECORE_EXE_EVENT_DEL,
                                               _cb_exe_exit, ty);
   if (!ty->hand_exe_exit)
     {
        ERR("event handler add failed");
        goto err;
     }

   ty->pid = fork();
   if (ty->pid < 0)
     {
        ERR("unable to fork: %s", strerror(errno));
        goto err;
     }
   if (!ty->pid)
     {
        if (cd)
          {
             int ret = chdir(cd);
             if (ret != 0)
               {
                  ERR(_("Could not change current directory to '%s': %s"),
                        cd, strerror(errno));
                  cd = getenv("HOME");
                  if (cd)
                    {
                       ret = chdir(cd);
                       if (ret != 0)
                         {
                            ERR(_("Could not change current directory to '%s': %s"),
                                cd, strerror(errno));
                         }
                    }
                  if (ret != 0)
                    {
                       cd = "/";
                       if (chdir(cd) != 0)
                         {
                            ERR(_("Could not change current directory to '%s': %s"),
                                cd, strerror(errno));
                         }
                    }
               }
          }


#define NC(x) (args[x] != NULL ? args[x] : "")
        DBG("exec %s %s %s %s", NC(0), NC(1), NC(2), NC(3));
#undef NC

        setsid();

        dup2(ty->slavefd, 0);
        dup2(ty->slavefd, 1);
        dup2(ty->slavefd, 2);

        if (ioctl(ty->slavefd, TIOCSCTTY, NULL) < 0) exit(1);

        close(ty->slavefd);
        close(ty->fd);

        /* Unset env variables that no longer apply */
        unsetenv("TERMCAP");
        unsetenv("COLUMNS");
        unsetenv("LINES");
#if defined(HAVE_TEXTGRID_RGB)
        putenv("COLORTERM=truecolor");
#else
        unsetenv("COLORTERM");
#endif

        switch (config->term_type)
          {
           case TERM_TYPE_XTERM:
              putenv("TERM=xterm");
              break;
           case TERM_TYPE_TERMINOLOGY:
              putenv("TERM=xterm-terminology");
              break;
           case TERM_TYPE_XTERM_256COLOR:
           default:
              putenv("TERM=xterm-256color");
              break;
          }
        putenv("XTERM_256_COLORS=1");
        putenv("TERM_PROGRAM=terminology");
        putenv("TERM_PROGRAM_VERSION=" PACKAGE_VERSION);
#if defined(ENABLE_TEST_UI)
        putenv("IN_TY_TEST_UI=1" PACKAGE_VERSION);
#endif
        if (window_id)
          {
             char buf[256];

             snprintf(buf, sizeof(buf), "WINDOWID=%lu", (unsigned long)window_id);
             putenv(buf);
          }
#if ((EFL_VERSION_MAJOR > 1) || (EFL_VERSION_MINOR >= 24)) || ((EFL_VERSION_MAJOR == 1) && (EFL_VERSION_MINOR == 23) && (EFL_VERSION_MICRO == 99))
        eina_file_close_from(3, NULL);
#endif
        if (!login_shell)
          execvp(args[0], (char *const *)args);
        else
          {
             char *cmdfile, *cmd0;

             cmdfile = (char *)args[0];
             cmd0 = alloca(strlen(cmdfile) + 2);
             cmd0[0] = '-';
             strcpy(cmd0 + 1, cmdfile);
             args[0] = cmd0;
             execvp(cmdfile, (char *const *)args);
          }
        exit(127); /* same as system() for failed commands */
     }
   close(ty->slavefd);
   ty->slavefd = -1;

   ty->hand_fd = ecore_main_fd_handler_add(ty->fd, ECORE_FD_READ,
                                           _cb_fd, ty,
                                           NULL, NULL);
   /* ensure we're not missing a read */
   _cb_fd(ty, ty->hand_fd);

   _pty_size(ty);
   termpty_save_register(ty);
   return ty;
err:
   free(ty->screen);
   free(ty->screen2);
   free(ty->hl.bitmap);
   if (ty->fd >= 0) close(ty->fd);
   if (ty->slavefd >= 0) close(ty->slavefd);
   free(ty);
   return NULL;
}

void
termpty_sync_output_snapshot_free(Termpty *ty)
{
   int y;

   if (!ty->sync_output.shadow_rows)
     return;
   for (y = 0; y < ty->sync_output.shadow_h; y++)
     {
        free(ty->sync_output.shadow_rows[y]);
        ty->sync_output.shadow_rows[y] = NULL;
     }
   free(ty->sync_output.shadow_rows);
   ty->sync_output.shadow_rows = NULL;
   ty->sync_output.shadow_h = 0;
   ty->sync_output.shadow_w = 0;
}

void
termpty_free(Termpty *ty)
{
   Termexp *ex;

   termpty_save_unregister(ty);
   termpty_notify_free(ty);
   termpty_program_status_clear_all(ty);
   free(ty->osc52_long.data);
   EINA_LIST_FREE(ty->block.expecting, ex) free(ex);
   if (ty->block.blocks) eina_hash_free(ty->block.blocks);
   /* so that the backlog, freed below, has no block left to release */
   ty->block.blocks = NULL;
   if (ty->block.chid_map) eina_hash_free(ty->block.chid_map);
   if (ty->block.active) eina_list_free(ty->block.active);
   if (ty->fd >= 0)
     {
        close(ty->fd);
        ty->fd = -1;
     }
   if (ty->slavefd >= 0) close(ty->slavefd);
   if (ty->pid >= 0)
     {
        int i;

        // in case someone stopped the child - cont it
        kill(ty->pid, SIGCONT);
        // sighup the shell
        kill(ty->pid, SIGHUP);
        // try 400 time (sleeping for 1ms) to check for death of child
        for (i = 0; i < 400; i++)
          {
             int status = 0;

             // poll exit of child pid
             if (waitpid(ty->pid, &status, WNOHANG) == ty->pid)
               {
                  // if child exited - break loop and mark pid as done
                  ty->pid = -1;
                  break;
               }
             // after 100ms set sigint
             if      (i == 100) kill(ty->pid, SIGINT);
             // after 200ms send term signal
             else if (i == 200) kill(ty->pid, SIGTERM);
             // after 300ms send quit signal
             else if (i == 300) kill(ty->pid, SIGQUIT);
             usleep(1000); // sleep 1ms
          }
        // so 400ms and child not gone - KILL!
        if (ty->pid >= 0)
          {
             kill(ty->pid, SIGKILL);
             ty->pid = -1;
          }
     }
   /* Reset active first so accessor fall-through during teardown is safe. */
   ty->sync_output.active = EINA_FALSE;
   if (ty->sync_output.watchdog)
     {
        ecore_timer_del(ty->sync_output.watchdog);
        ty->sync_output.watchdog = NULL;
     }
   termpty_sync_output_snapshot_free(ty);
   if (ty->hand_exe_exit)
     ecore_event_handler_del(ty->hand_exe_exit);
   if (ty->hand_fd)
     ecore_main_fd_handler_del(ty->hand_fd);
   termpty_title_icon_stack_free(ty);
   eina_stringshare_del(ty->prop.title);
   eina_stringshare_del(ty->prop.user_title);
   eina_stringshare_del(ty->prop.icon);
   eina_stringshare_del(ty->prop.cwd);
   eina_stringshare_del(ty->prop.pointer);
   termpty_backlog_free(ty);
   free(ty->screen);
   free(ty->screen2);
   if (ty->hl.links)
     {
        uint32_t i;

        for (i = 0; i < ty->hl.size; i++)
          {
             Term_Link *l = ty->hl.links + i;

             term_link_free(ty, l);
          }
        free(ty->hl.links);
     }
   free(ty->hl.bitmap);
   free(ty->buf);
   free(ty->tabs);
   ty_sb_free(&ty->write_buffer);
   free(ty);
}

void
termpty_sync_output_reset(Termpty *ty)
{
   /* active must go FALSE before freeing the snapshot so that any accessor
    * call during teardown falls through to the live path. */
   ty->sync_output.active = EINA_FALSE;
   if (ty->sync_output.watchdog)
     {
        ecore_timer_del(ty->sync_output.watchdog);
        ty->sync_output.watchdog = NULL;
     }
   termpty_sync_output_snapshot_free(ty);
}

void
termpty_config_update(Termpty *ty, Config *config)
{
   ty->config = config;
   termpty_backlog_size_set(ty, config->scrollback);
}

void
termpty_palette_changed(Termpty *ty)
{
   /* shared by all terminals, so a reused address never matches the cache */
   static unsigned int generation;

   if (!ty)
     return;
   ty->palette_generation = ++generation;
}

static Eina_Bool
_termpty_cell_is_empty(const Termcell *cell)
{
   return ((cell->codepoint == 0) ||
           (cell->att.invisible) ||
           ((cell->att.fgrgb == 0) && (cell->att.fg256 == 0) &&
            (cell->att.fg == COL_INVIS))) &&
      (((cell->att.bgrgb == 0) && (cell->att.bg256 == 0) &&
        (cell->att.bg == COL_INVIS)) ||
       ((cell->att.bgrgb == 0) && (cell->att.bg == COL_DEF)));
}

static Eina_Bool
_termpty_line_is_empty(const Termcell *cells, ssize_t nb_cells)
{
   static const Termcell zero_cells[8] = {{0}};
   ssize_t pos;

   pos = nb_cells;

   while (pos >= 8 &&
          memcmp(&cells[pos - 8], zero_cells, 8 * sizeof(Termcell)) == 0)
     pos -= 8;

   for (pos = pos - 1; pos >= 0; pos--)
     {
        if (!_termpty_cell_is_empty(&cells[pos]))
          return EINA_FALSE;
     }

   return EINA_TRUE;
}


ssize_t
termpty_line_length(const Termcell *cells, ssize_t nb_cells)
{
   ssize_t pos;
   size_t used;

   if (!cells || nb_cells <= 0)
     return 0;

   /* An all-zero cell is always empty (COL_DEF is 0), so nothing past the last
    * non-zero byte can contribute. This only narrows the range; the per-cell
    * test below still decides. */
   used = simd_rscan_nonzero((const unsigned char *)cells,
                             (size_t)nb_cells * sizeof(Termcell));
   pos = (ssize_t) DIV_ROUND_UP(used, sizeof(Termcell));
   if (pos > nb_cells) pos = nb_cells;

   for (pos = pos - 1; pos >= 0; pos--)
     {
        if (!_termpty_cell_is_empty(&cells[pos]))
          return pos + 1;
     }

   return 0;
}


/* Flag a run of cells as continuing onto the next line. The byte carrying
 * att.autowrapped depends on the compiler's bitfield layout, so it is worked
 * out once from a cell that has the bit set. */
static void
_mark_autowrapped(Termcell *cells, ssize_t n)
{
   /* NOT_PROBED rather than a zero 'bit', so the probe runs exactly once even
    * if it ever comes up empty. */
#define NOT_PROBED ((size_t)-1)
   static size_t off = NOT_PROBED;
   static unsigned char bit;

   if (EINA_UNLIKELY(off == NOT_PROBED))
     {
        Termcell probe;
        size_t i;

        memset(&probe, 0, sizeof(probe));
        probe.att.autowrapped = 1;
        for (i = 0; i < sizeof(probe); i++)
          {
             if (((const unsigned char *)&probe)[i])
               {
                  off = i;
                  bit = ((const unsigned char *)&probe)[i];
                  break;
               }
          }
        assert(off != NOT_PROBED);
     }

   if (EINA_UNLIKELY(off == NOT_PROBED))
     {
        /* One bitfield bit always lands in some byte, so this is unreachable --
         * but assert() is gone under NDEBUG, and marking nothing at all would
         * silently stop wrapped lines from rejoining. Mark them the slow way
         * instead of trusting the layout. */
        ssize_t i;

        for (i = 0; i < n; i++)
          cells[i].att.autowrapped = 1;
        return;
     }

   _Static_assert(sizeof(Termcell) == 16,
                  "Termcell size changed: simd_records_or_byte() only "
                  "vectorises a 16-byte stride on every target and silently "
                  "falls back to scalar otherwise");
   simd_records_or_byte(cells, (size_t)n, sizeof(Termcell), off, bit);
#undef NOT_PROBED
}

void
termpty_text_save_top(Termpty *ty, Termcell *cells, ssize_t w_max)
{
   BacklogStoreSaved saved;
   ssize_t w;

   if (!ty->backlog_store || !ty->backlog_view)
     return;

   w = termpty_line_length(cells, w_max);
   if (w > 1)
     _mark_autowrapped(cells, w - 1);
   /* the ring is only filled where it is read: the store knows the newest
    * entry. Without a link table or a block, no cell holds a reference. */
   if (!backlog_store_append(ty->backlog_store, cells, w,
                             BACKLOG_STORE_EXTEND_WRAPPED,
                             (ty->hl.size != 0) ||
                             (ty->block.blocks != NULL),
                             &saved))
     return;
   termpty_cells_refs_take(ty, cells, saved.added);
   backlog_view_local_saved(ty->backlog_view);
   /* a page sealed may be compressed, even if nothing reads the ring */
   if (saved.pages_changed)
     termpty_backlog_maintain_wake();
}


ssize_t
termpty_row_length(Termpty *ty, int y)
{
   ssize_t wret;
   const Termcell *cells = termpty_cellrow_get(ty, y, &wret);

   if (!cells)
     return 0;
   if (y >= 0)
     return termpty_line_length(cells, ty->w);
   return wret;
}

void
termpty_backscroll_adjust(Termpty *ty, int *scroll)
{
   int backlog_y, screen_y;

   backlog_view_local_follow(ty->backlog_view);
   backlog_y = ty->backlog_beacon.backlog_y;
   screen_y = ty->backlog_beacon.screen_y;
   if ((ty->backsize == 0) || (*scroll <= 0))
     {
        *scroll = 0;
        return;
     }
   if (*scroll < screen_y)
     {
        return;
     }

   backlog_y++;
   while (42)
     {
        int nb_lines;
        Termsave *ts;

        ts = BACKLOG_ROW_GET(ty, backlog_y);
        if (!ts->cells || backlog_y >= (int)ty->backsize)
          {
             *scroll = ty->backlog_beacon.screen_y;
             return;
          }
        nb_lines = (ts->w == 0) ? 1 : DIV_ROUND_UP(ts->w, ty->w);
        screen_y += nb_lines;
        ty->backlog_beacon.screen_y = screen_y;
        ty->backlog_beacon.backlog_y = backlog_y;
        backlog_y++;
        if (*scroll <= screen_y)
          {
             return;
          }
     }
}

/* @requested_y unit is in visual lines on the screen */
static Termcell*
_termpty_cellrow_from_beacon_get(Termpty *ty, int requested_y, ssize_t *wret,
                                 const Termsave **tsp)
{
   int backlog_y, screen_y;
   Termsave *ts;
   int nb_lines;
   int first_loop = EINA_TRUE;

   /* every reader of a backlog row comes here: the ring must hold what the
    * store holds now, not entries of pages it evicted since */
   backlog_view_local_follow(ty->backlog_view);
   backlog_y = ty->backlog_beacon.backlog_y;
   screen_y = ty->backlog_beacon.screen_y;
   requested_y = -requested_y;

   /* check if going from 0,0 is faster than using the beacon */
   if (screen_y - requested_y > requested_y)
     {
        ty->backlog_beacon.backlog_y = 0;
        ty->backlog_beacon.screen_y = 0;
     }

   /* going upward */
   while (requested_y >= screen_y)
     {
        ts = BACKLOG_ROW_GET(ty, backlog_y);
        if (!ts->cells || backlog_y >= (int)ty->backsize)
          {
             return NULL;
          }
        nb_lines = (ts->w == 0) ? 1 : DIV_ROUND_UP(ts->w, ty->w);

        /* Only update the beacon if working on different line than the one
         * from the beacon */
        if (!first_loop)
          {
             screen_y += nb_lines;
             ty->backlog_beacon.screen_y = screen_y;
             ty->backlog_beacon.backlog_y = backlog_y;
          }

        if ((screen_y - nb_lines < requested_y) && (requested_y <= screen_y))
          {
             /* found the line */
             int delta = screen_y - requested_y;

             if (EINA_UNLIKELY(ty->backlog_view != NULL))
               backlog_view_entry_map(ty->backlog_view, ts);
             *wret = ts->w - delta * ty->w;
             if (*wret > ty->w)
               *wret = ty->w;
             if (tsp) *tsp = ts;
             return &ts->cells[delta * ty->w];
          }
        backlog_y++;
        first_loop = EINA_FALSE;
     }
   /* else, going downward */
   while (requested_y <= screen_y)
     {
        ts = BACKLOG_ROW_GET(ty, backlog_y);
        if (!ts->cells)
          {
             return NULL;
          }
        nb_lines = (ts->w == 0) ? 1 : DIV_ROUND_UP(ts->w, ty->w);

        ty->backlog_beacon.screen_y = screen_y;
        ty->backlog_beacon.backlog_y = backlog_y;

        if ((screen_y - nb_lines < requested_y) && (requested_y <= screen_y))
          {
             /* found the line */
             int delta = screen_y - requested_y;

             if (EINA_UNLIKELY(ty->backlog_view != NULL))
               backlog_view_entry_map(ty->backlog_view, ts);
             *wret = ts->w - delta * ty->w;
             if (*wret > ty->w)
               *wret = ty->w;
             if (tsp) *tsp = ts;
             return &ts->cells[delta * ty->w];
          }
        screen_y -= nb_lines;
        backlog_y--;
     }

   return NULL;
}

/* @requested_y unit is in visual lines on the screen */
static Termcell *
_termpty_cellrow_live_get(Termpty *ty, int y_requested, ssize_t *wret,
                          const Termsave **tsp)
{
   if (y_requested >= 0)
     {
        Termcell *cells = &(TERMPTY_SCREEN(ty, 0, y_requested));
        if (y_requested >= ty->h)
          return NULL;

        *wret = termpty_line_length(cells, ty->w);
        return cells;
     }
   if (!ty->back)
     return NULL;
   return _termpty_cellrow_from_beacon_get(ty, y_requested, wret, tsp);
}

/* Read accessor: returns the snapshot row during a sync window (pre-BSU state),
 * or the live row otherwise.  Renderer always calls this. */
const Termcell *
termpty_cellrow_get(Termpty *ty, int y_requested, ssize_t *wret)
{
   if (ty->sync_output.active &&
       ty->sync_output.shadow_rows &&
       y_requested >= 0 &&
       y_requested < ty->sync_output.shadow_h)
     {
        if (wret)
          *wret = termpty_line_length(ty->sync_output.shadow_rows[y_requested],
                                     ty->sync_output.shadow_w);
        return ty->sync_output.shadow_rows[y_requested];
     }
   return _termpty_cellrow_live_get(ty, y_requested, wret, NULL);
}

/* Write accessor: always returns the live (mutable) row, or NULL for a
 * backlog row of a pty without a store, whose cells termpty does not own,
 * or for the newest entry while the view does not hold its page.
 * A backlog row is in a page of the store, which is told of the write.
 * Snapshot was taken eagerly at BSU, so no per-write COW is needed here. */
Termcell *
termpty_cellrow_get_writeable(Termpty *ty, int y_requested, ssize_t *wret)
{
   const Termsave *ts = NULL;
   Termcell *cells = _termpty_cellrow_live_get(ty, y_requested, wret, &ts);

   if (!ts)
     return cells;
   /* a copy of the newest entry: what is written there would be lost */
   if (!ty->backlog_store || !backlog_view_entry_map(ty->backlog_view, ts) ||
       (ts->cells == ty->backlog_view->tail))
     return NULL;
   backlog_store_page_dirty(ty->backlog_store, ts->page_id);
   return cells;
}

/* @requested_y unit is in visual lines on the screen */
Termcell *
termpty_cell_get(Termpty *ty, int y_requested, int x_requested)
{
   ssize_t wret = 0;
   Termcell *cells;

   if (y_requested >= 0)
     {
        if (y_requested >= ty->h)
          return NULL;
        if (x_requested >= ty->w)
          return NULL;
        return &(TERMPTY_SCREEN(ty, 0, y_requested)) + x_requested;
     }
   if (!ty->back)
     return NULL;

   cells = _termpty_cellrow_from_beacon_get(ty, y_requested, &wret, NULL);
   if (!cells || x_requested >= wret)
     return NULL;
   return cells + x_requested;
}

void
termpty_write_hook_set(Termpty *ty,
                        Eina_Bool (*func) (void *data, Termpty *ty, const char *input, int len),
                        void *data)
{
   ty->write_hook.func = func;
   ty->write_hook.data = data;
}

void
termpty_write(Termpty *ty, const char *input, int len)
{
   int res;

#if defined(BINARY_TYFUZZ)
# if defined(BINARY_TYBENCH)
   /* tybench measures the shipping intake path: no reply side. */
   return;
# else
   /* The fuzzer has no consumer on the other side of the pty, but the
    * reply formatting code (DA, DECRQM, XTGETTCAP, OSC colour queries,
    * OSC 52 read) must run so that the sanitizers see the replies being
    * built and buffered. The buffer has to be dropped once it grows:
    * nothing drains it, and a stream of CSI c would otherwise turn a
    * fuzzing run into an allocation benchmark. */
   if (ty->write_buffer.len > 8192)
     ty_sb_free(&ty->write_buffer);
   res = ty_sb_add(&ty->write_buffer, input, len);
   if (res < 0)
     {
        ERR("failure to add %d characters to write buffer", len);
     }
   return;
# endif
#endif
   if (ty->write_hook.func &&
       ty->write_hook.func(ty->write_hook.data, ty, input, len))
     return;

   res = ty_sb_add(&ty->write_buffer, input, len);

   if (res < 0)
     {
        ERR("failure to add %d characters to write buffer", len);
     }
   else if (ty->hand_fd)
     {
        ecore_main_fd_handler_active_set(ty->hand_fd,
                                         ECORE_FD_ERROR |
                                         ECORE_FD_READ |
                                         ECORE_FD_WRITE);
     }
}

/* Sanitize text coming from a selection paste before writing it to the pty:
 * control characters are dropped so that a pasted escape sequence cannot
 * inject control functions, except tab and newline; newline becomes carriage
 * return. The payload is wrapped in bracketed paste markers when the mode is
 * on. Returns the number of payload bytes written (0 if nothing pasteable). */
int
termpty_paste_write(Termpty *ty, const char *s, int len)
{
   char *buf;
   int i, j, pos = 0;

   if (len <= 0)
     return 0;
   buf = calloc(2, len); /* twice in case the paste is only \n */
   if (!buf)
     return 0;

   /* apparently we have to convert \n into \r in terminal land. */
   for (i = 0; i < len && s[i];)
     {
        Eina_Unicode g = 0;
        int prev_i = i;
        g = eina_unicode_utf8_next_get(s, &i);
        /* Skip escape codes as a security measure */
        if (! ((g == '\t') || (g == '\n') || (g >= ' ')))
          {
             continue;
          }
        if (g == '\n')
          buf[pos++] = '\r';
        else
          for (j = prev_i; j < i; j++)
            buf[pos++] = s[j];
     }
   if (pos)
     {
        if (ty->bracketed_paste)
          termpty_write(ty, "\x1b[200~", sizeof("\x1b[200~") - 1);
        termpty_write(ty, buf, pos);
        if (ty->bracketed_paste)
          termpty_write(ty, "\x1b[201~", sizeof("\x1b[201~") - 1);
     }
   free(buf);
   return pos;
}

struct screen_info
{
   Termcell *screen;
   int w;
   int h;
   int x;
   int y;
   int cy;
   int cx;
   int circular_offset;
};

#define SCREEN_INFO_GET_CELLS(Tsi, X, Y) \
  Tsi->screen[X + (((Y + Tsi->circular_offset) % Tsi->h) * Tsi->w)]

static void
_check_screen_info(Termpty *ty, struct screen_info *si)
{
   if (si->y >= si->h)
     {
        Termcell *cells = &SCREEN_INFO_GET_CELLS(si, 0, 0);

        si->y--;
        termpty_text_save_top(ty, cells, si->w);
        termpty_cells_clear(ty, cells, si->w);

        si->circular_offset++;
        if (si->circular_offset >= si->h)
          si->circular_offset = 0;

        si->cy--;
     }
}

static void
_termpty_line_rewrap(Termpty *ty, Termcell *src_cells, int len,
                     struct screen_info *si,
                     Eina_Bool set_cursor)
{
   int autowrapped;

   if (len == 0)
     {
        if (set_cursor)
          {
             si->cy = si->y;
             si->cx = 0;
          }
        si->y++;
        si->x = 0;
        _check_screen_info(ty, si);
        return;
     }

   autowrapped = src_cells[len-1].att.autowrapped;

   while (len > 0)
     {
        int copy_width = MIN(len, si->w - si->x);
        Termcell *dst_cells = &SCREEN_INFO_GET_CELLS(si, si->x, si->y);

        TERMPTY_CELL_COPY(ty,
                          /*src*/ src_cells,
                          /*dst*/ dst_cells,
                          copy_width);
        if (set_cursor)
          {
             if (ty->cursor_state.cx <= copy_width)
               {
                  si->cx = ty->cursor_state.cx;
                  si->cy = si->y;
               }
             else
               {
                  ty->cursor_state.cx -= copy_width;
               }
          }
        len -= copy_width;
        si->x += copy_width;
        src_cells += copy_width;
        if (si->x >= si->w)
          {
             if ((len > 0) || (len == 0 && autowrapped))
               {
                  dst_cells = &SCREEN_INFO_GET_CELLS(si, 0, si->y);
                  dst_cells[si->w - 1].att.autowrapped = 1;
               }
             si->y++;
             si->x = 0;
          }
        _check_screen_info(ty, si);
     }
   if (!autowrapped && si->x != 0)
     {
        si->y++;
        si->x = 0;
        _check_screen_info(ty, si);
     }
}

void
termpty_cell_size_set(Termpty *ty, int cell_w, int cell_h)
{
   if ((ty->cell_w == cell_w) && (ty->cell_h == cell_h))
     return;
   ty->cell_w = cell_w;
   ty->cell_h = cell_h;
   /* the winsize follows with the next termpty_resize() */
   ty->winsize_pending = EINA_TRUE;
}

void
termpty_resize(Termpty *ty, int new_w, int new_h)
{
   Termcell *new_screen = NULL,
            *old_screen2 = NULL;
   int old_y = 0,
       old_w = ty->w,
       old_h = ty->h,
       effective_old_h;
   int altbuf = 0;
   struct screen_info new_si = {.screen = NULL};
   if ((ty->w == new_w) && (ty->h == new_h))
     {
        /* same grid, but a new cell size still changes the pixel fields */
        if (ty->winsize_pending)
          _pty_size(ty);
        return;
     }

   /* A resize invalidates any in-flight sync window; the app will re-bracket. */
   if (ty->sync_output.active)
     termpty_sync_output_reset(ty);

   if (ty->altbuf)
     {
        termpty_screen_swap(ty);
        altbuf = 1;
     }

   new_screen = calloc(1, sizeof(Termcell) * new_w * new_h);
   if (!new_screen)
     goto bad;

   /* The inactive screen is never rewrapped, but it must not be dropped: when
    * the alternate buffer is on, it holds what the application is showing and
    * curses applications only send diffs after SIGWINCH. */
   old_screen2 = ty->screen2;
   ty->screen2 = calloc(1, sizeof(Termcell) * new_w * new_h);
   if (!ty->screen2)
     {
        ty->screen2 = old_screen2;
        goto bad;
     }
   if (old_screen2)
     {
        int copy_w = MIN(old_w, new_w),
            copy_h = MIN(old_h, new_h),
            y;

        for (y = 0; y < copy_h; y++)
          {
             int src_y = (y + ty->circular_offset2) % old_h;

             TERMPTY_CELL_COPY(ty, &old_screen2[src_y * old_w],
                               &ty->screen2[y * new_w], copy_w);
          }
        /* the copy took references for the cells it kept, the cells cut
         * off give theirs back with the rest */
        termpty_cells_refs_release(ty, old_screen2, old_w * old_h);
     }
   free(old_screen2);

   new_si.screen = new_screen;
   new_si.w = new_w;
   new_si.h = new_h;

   /* compute the effective height on the old screen */
   effective_old_h = 0;
   for (old_y = old_h -1; old_y >= 0; old_y--)
     {
        Termcell *cells = &(TERMPTY_SCREEN(ty, 0, old_y));
        if (!_termpty_line_is_empty(cells, old_w))
          {
             effective_old_h = old_y + 1;
             break;
          }
     }

   termpty_resize_tabs(ty, old_w, new_w);

   if (effective_old_h <= ty->cursor_state.cy)
     effective_old_h = ty->cursor_state.cy + 1;

   old_y = 0;
   /* Rewrap the first line from the history if needed */
   if (ty->backlog_store)
     {
        Termsave *ts;

        backlog_view_local_follow(ty->backlog_view);
        ts = BACKLOG_ROW_GET(ty, 1);
        if (ts->cells && ts->w && ts->cells[ts->w - 1].att.autowrapped)
          {
             Termcell *cells = &(TERMPTY_SCREEN(ty, 0, old_y)),
                      *new_cells;
             int len;

             len = termpty_line_length(cells, old_w);

             new_cells = malloc((ts->w + len) * sizeof(Termcell));
             if (!new_cells)
               goto bad;
             memcpy(new_cells, ts->cells, ts->w * sizeof(Termcell));
             memcpy(new_cells + ts->w, cells, len * sizeof(Termcell));

             len+= ts->w;

             /* the entry gives its references back before the rewrap takes
              * them again: a link or a block only it showed would be
              * freed */
             termpty_cells_refs_take(ty, new_cells, len);
             if (termpty_backlog_pop(ty))
               {
                  _termpty_line_rewrap(ty, new_cells, len, &new_si,
                                       old_y == ty->cursor_state.cy);
                  old_y = 1;
               }
             termpty_cells_refs_release(ty, new_cells, len);
             free(new_cells);
          }
     }
   /* For all the other lines, do not care about the history */
   for (; old_y < effective_old_h; old_y++)
     {
        /* for each line in the old screen, append it to the new screen */
        Termcell *cells = &(TERMPTY_SCREEN(ty, 0, old_y));
        int len;

        len = termpty_line_length(cells, old_w);
        _termpty_line_rewrap(ty, cells, len, &new_si,
                             old_y == ty->cursor_state.cy);
     }

   /* the rewrap took references for the cells it copied */
   termpty_cells_refs_release(ty, ty->screen, old_w * old_h);
   free(ty->screen);
   ty->screen = new_screen;

   ty->cursor_state.cy = MAX(new_si.cy, 0);
   ty->cursor_state.cx = MAX(new_si.cx, 0);
   ty->circular_offset = new_si.circular_offset;
   ty->circular_offset2 = 0;

   ty->w = new_w;
   ty->h = new_h;
   ty->cursor_state.wrapnext = 0;
   ty->vs16_base_x = -1;
   ty->vs16_base_y = -1;

   if (altbuf)
     termpty_screen_swap(ty);

   /* reset margins: they could lie past the new edges */
   ty->termstate.top_margin = 0;
   ty->termstate.bottom_margin = 0;
   ty->termstate.left_margin = 0;
   ty->termstate.right_margin = 0;

   _limit_coord(ty);

   _pty_size(ty);

   ty->backlog_beacon.backlog_y = 0;
   ty->backlog_beacon.screen_y = 0;

   return;

bad:
   free(new_screen);
}

pid_t
termpty_pid_get(const Termpty *ty)
{
   return ty->pid;
}

void
termpty_block_free(Termblock *tb)
{
   char *s;

   if (!tb)
     return;

   eina_stringshare_del(tb->path);
   eina_stringshare_del(tb->link);
   eina_stringshare_del(tb->chid);
   if (tb->obj)
     evas_object_del(tb->obj);
   EINA_LIST_FREE(tb->cmds, s)
      free(s);
   free(tb);
}

Termblock *
termpty_block_new(Termpty *ty, int w, int h, const char *path, const char *link)
{
   Termblock *tb;
   int id;

   id = ty->block.curid;
   if (!ty->block.blocks)
     ty->block.blocks = eina_hash_int32_new((Eina_Free_Cb)termpty_block_free);
   if (!ty->block.blocks) return NULL;
   tb = eina_hash_find(ty->block.blocks, &id);
   if (tb)
     {
        if (tb->active)
          ty->block.active = eina_list_remove(ty->block.active, tb);
        eina_hash_del(ty->block.blocks, &id, tb);
     }
   tb = calloc(1, sizeof(Termblock));
   if (!tb) return NULL;
   tb->pty = ty;
   tb->id = id;
   tb->w = w;
   tb->h = h;
   tb->path = eina_stringshare_add(path);
   if (link) tb->link = eina_stringshare_add(link);
   eina_hash_add(ty->block.blocks, &id, tb);
   ty->block.curid++;
   if (ty->block.curid >= 8192) ty->block.curid = 0;
   return tb;
}

void
termpty_block_insert(Termpty *ty, int ch, Termblock *blk)
{
   // bit 0-8 = y (9b 0->511)
   // bit 9-17 = x (9b 0->511)
   // bit 18-30 = id (13b 0->8191)
   // bit 31 = 1
   //
   // fg/bg = 8+8bit unused. (use for extra id bits? so 16 + 13 == 29bit?)
   //
   // cp = (1 << 31) | ((id 0x1fff) << 18) | ((x & 0x1ff) << 9) | (y & 0x1ff);
   Termexp *ex;

   ex = calloc(1, sizeof(Termexp));
   if (!ex) return;
   ex->ch = ch;
   ex->left = blk->w * blk->h;
   ex->id = blk->id;
   ex->w = blk->w;
   ex->h = blk->h;
   ty->block.expecting = eina_list_append(ty->block.expecting, ex);
}

Termblock *
termpty_block_get(const Termpty *ty, int id)
{
   if (!ty->block.blocks) return NULL;
   return eina_hash_find(ty->block.blocks, &id);
}

void
termpty_block_chid_update(Termpty *ty, Termblock *blk)
{
   if (!blk->chid) return;
   if (!ty->block.chid_map)
     ty->block.chid_map = eina_hash_string_superfast_new(NULL);
   if (!ty->block.chid_map) return;
   eina_hash_add(ty->block.chid_map, blk->chid, blk);
}

Termblock *
termpty_block_chid_get(const Termpty *ty, const char *chid)
{
   Termblock *tb;

   tb = eina_hash_find(ty->block.chid_map, chid);
   return tb;
}

void
termpty_handle_block_codepoint_overwrite_heavy(Termpty *ty, int oldc, int newc)
{
   Termblock *tb;
   int ido = 0, idn = 0;

   if (oldc & 0x80000000) ido = (oldc >> 18) & 0x1fff;
   if (newc & 0x80000000) idn = (newc >> 18) & 0x1fff;
   if (((oldc & 0x80000000) && (newc & 0x80000000)) && (idn == ido)) return;

   if (oldc & 0x80000000)
     {
        tb = termpty_block_get(ty, ido);
        if (!tb) return;
        tb->refs--;
        if (tb->refs == 0)
          {
             if (tb->active)
               ty->block.active = eina_list_remove(ty->block.active, tb);
             eina_hash_del(ty->block.blocks, &ido, tb);
          }
     }

   if (newc & 0x80000000)
     {
        tb = termpty_block_get(ty, idn);
        if (!tb) return;
        tb->refs++;
     }
}

void
termpty_block_refs_release(Termpty *ty, int id, int count)
{
   Termblock *tb = termpty_block_get(ty, id);

   if (!tb) return;
   if (EINA_UNLIKELY(count > tb->refs))
     {
        ERR("block %d holds %d references, %d are given back",
            id, tb->refs, count);
        count = tb->refs;
     }
   tb->refs -= count;
   if (tb->refs == 0)
     {
        if (tb->active)
          ty->block.active = eina_list_remove(ty->block.active, tb);
        eina_hash_del(ty->block.blocks, &id, tb);
     }
}

void
termpty_screen_swap(Termpty *ty)
{
   Termcell *tmp_screen;
   int tmp_circular_offset;

   tmp_screen = ty->screen;
   ty->screen = ty->screen2;
   ty->screen2 = tmp_screen;

   tmp_circular_offset = ty->circular_offset;
   ty->circular_offset = ty->circular_offset2;
   ty->circular_offset2 = tmp_circular_offset;

   ty->altbuf = !ty->altbuf;

   if (ty->cb.cancel_sel.func)
     ty->cb.cancel_sel.func(ty->cb.cancel_sel.data);
}

void
termpty_cells_set_content(Termpty *ty, Termcell *cells,
                          Eina_Unicode codepoint, int count)
{
   int i;
   for (i = 0; i < count; i++)
     {
        HANDLE_BLOCK_CODEPOINT_OVERWRITE(ty, cells[i].codepoint, codepoint);
        cells[i].codepoint = codepoint;
     }
}

_Static_assert(sizeof(Termatt) % sizeof(uint32_t) == 0,
               "Termatt is merged as 32-bit words");

void
termpty_cells_att_fill_preserve_colors(Termpty *ty, Termcell *cells,
                                       Eina_Unicode codepoint, int count)
{
   enum { ATT_WORDS = sizeof(Termatt) / sizeof(uint32_t) };
   Termatt att = ty->termstate.att;
   Termatt colors;
   uint32_t att_words[ATT_WORDS], color_words[ATT_WORDS];
   int i, k;

   if (count <= 0) return;

   if (EINA_UNLIKELY(att.link_id))
     term_link_refcount_inc(ty, att.link_id, count);

   /* Same invariant as TERMPTY_CELL_COPY()'s fast path. */
   if (EINA_UNLIKELY((ty->hl.size != 0) || (ty->block.blocks != NULL)))
     {
        for (i = 0; i < count; i++)
          {
             HANDLE_BLOCK_CODEPOINT_OVERWRITE(ty, cells[i].codepoint, codepoint);
             if (EINA_UNLIKELY(cells[i].att.link_id))
               term_link_refcount_dec(ty, cells[i].att.link_id, 1);
          }
     }

   /* Colours set by SGR replace the cells' own. */
   if (att.fg != 0 || att.fgrgb != 0 || att.bg != 0 || att.bgrgb != 0)
     {
        cells[0].codepoint = codepoint;
        cells[0].att = att;
        termpty_cells_replicate(cells, count);
        return;
     }

   /* Default colours: each cell keeps its own, merged in by a mask of the
    * colour bits rather than field by field. */
   memset(&colors, 0, sizeof(colors));
   colors.fg = 0xffffff;
   colors.fgrgb = 1;
   colors.fg256 = 1;
   colors.fgintense = 1;
   colors.bg = 0xffffff;
   colors.bgrgb = 1;
   colors.bg256 = 1;
   colors.bgintense = 1;
   memcpy(color_words, &colors, sizeof(colors));
   memcpy(att_words, &att, sizeof(att));
   for (k = 0; k < ATT_WORDS; k++)
     att_words[k] &= ~color_words[k];

   for (i = 0; i < count; i++)
     {
        uint32_t words[ATT_WORDS];

        memcpy(words, &cells[i].att, sizeof(words));
        for (k = 0; k < ATT_WORDS; k++)
          words[k] = att_words[k] | (words[k] & color_words[k]);
        cells[i].codepoint = codepoint;
        memcpy(&cells[i].att, words, sizeof(words));
     }
}


void
termpty_cell_codepoint_att_fill(Termpty *ty, Eina_Unicode codepoint,
                                Termatt att, Termcell *dst, int n)
{
   Termcell local = { .codepoint = codepoint, .att = att };
   int i;

   if (EINA_UNLIKELY(local.att.link_id))
     term_link_refcount_inc(ty, local.att.link_id, n);

   /* No hyperlink or block was ever created, so no cell carries a link id
    * or a block codepoint: the bookkeeping below has nothing to do. Same
    * invariant as TERMPTY_CELL_COPY()'s fast path. */
   if (EINA_LIKELY((ty->hl.size == 0) && (ty->block.blocks == NULL)))
     {
        if (n <= 0) return;
        dst[0].codepoint = codepoint;
        dst[0].att = att;
        termpty_cells_replicate(dst, n);
        return;
     }

   for (i = 0; i < n; i++)
     {
        HANDLE_BLOCK_CODEPOINT_OVERWRITE(ty, dst[i].codepoint, codepoint);
        if (EINA_UNLIKELY(dst[i].att.link_id))
          term_link_refcount_dec(ty, dst[i].att.link_id, 1);

        dst[i] = local;
     }
}

/* 0 means error here */
static uint16_t
_find_empty_slot(const Termpty *ty)
{
   int pos;
   int max_pos = HL_LINKS_MAX / 8;

   for (pos = 0; pos < max_pos && ty->hl.bitmap[pos] == 0xff; pos++)
     {
     }

   if (pos < max_pos)
     {
        int bit;
        for (bit = 0; bit < 8; bit++)
          {
             if (!(ty->hl.bitmap[pos] & (1<<bit)))
               {
                  return pos * 8 + bit;
               }
          }
     }
   return 0;
}

static void
hl_bitmap_set_bit(Termpty *ty, uint16_t id)
{
   uint8_t *pos = &ty->hl.bitmap[id / 8];
   uint8_t bit = 1 << (id % 8);

   *pos |= bit;
}

static void
hl_bitmap_clear_bit(Termpty *ty, uint16_t id)
{
   uint8_t *pos = &ty->hl.bitmap[id / 8];
   uint8_t bit = 1 << (id % 8);

   *pos &= ~bit;
}

void
termpty_focus_report(Termpty *ty, Eina_Bool focus)
{
   if (!ty || !ty->focus_reporting)
     return;
   if (focus)
     TERMPTY_WRITE_STR("\033[I");
   else
     TERMPTY_WRITE_STR("\033[O");
}
/* A progress report from OSC 9;4. A negative value keeps the current one
 * for the states that carry no value of their own: tmux keeps the value
 * across error, pause and indeterminate reports, and a remove report keeps
 * it too, so that a later "set value" report restores it. A NORMAL report
 * without a value starts over at 0. Values are clamped to 0-100. The
 * callback fires on every well-formed report, so that the terminal widget
 * can re-arm its staleness timer from the last report rather than the last
 * change; the widget itself only forwards changes, so a program reporting
 * the same percentage over and over does not flood the UI. */
void
termpty_progress_set(Termpty *ty, Termpty_Progress_State state, int value)
{
   unsigned char new_value = ty->progress.value;

   if (value > 100)
     value = 100;
   switch (state)
     {
      case TERMPTY_PROGRESS_NONE:
      case TERMPTY_PROGRESS_INDETERMINATE:
         break;
      case TERMPTY_PROGRESS_NORMAL:
         new_value = MAX(0, value);
         break;
      case TERMPTY_PROGRESS_ERROR:
      case TERMPTY_PROGRESS_PAUSED:
         if (value >= 0)
           new_value = value;
         break;
     }
   ty->progress.state = state;
   ty->progress.value = new_value;
   if (ty->cb.progress.func)
     ty->cb.progress.func(ty->cb.progress.data);
}

void
termpty_progress_reset(Termpty *ty)
{
   ty->progress.value = 0;
   termpty_progress_set(ty, TERMPTY_PROGRESS_NONE, -1);
}

/* Contour's "Dark and Light Mode detection" extension:
 * https://contour-terminal.org/vt-extensions/color-palette-update-notifications/ */
void
termpty_color_scheme_report(Termpty *ty)
{
   if (termio_bg_is_dark(ty->obj))
     TERMPTY_WRITE_STR("\033[?997;1n");
   else
     TERMPTY_WRITE_STR("\033[?997;2n");
}

void
termpty_color_scheme_notify(Termpty *ty)
{
   if (!ty || !ty->color_scheme_reporting)
     return;
   termpty_color_scheme_report(ty);
}

Term_Link *
term_link_new(Termpty *ty)
{
   uint16_t id;
   Term_Link *link;

   /* 1st/ Find empty slot in bitmap */
   id = _find_empty_slot(ty);
   if (!id)
     {
        ERR("hyper links: can't find empty slot");
        return NULL;
     }

   /* 2nd/ Do we need to realloc? */
   if (id >= ty->hl.size)
     {
        Term_Link *links;
        uint32_t old_size = ty->hl.size;
        uint32_t size = old_size ? old_size * 2 : 512;

        /* a size is only set for the table that holds it: with no
         * table, hl.size must stay 0 */
        links = realloc(ty->hl.links, size * sizeof(Term_Link));
        if (!links)
          return NULL;
        ty->hl.size = size;
        ty->hl.links = links;
        memset(ty->hl.links + old_size,
               0,
               (ty->hl.size - old_size) * sizeof(Term_Link));
     }

   link = ty->hl.links + id;
   link->key = NULL;
   link->url = NULL;
   link->refcount = 0;

   /* Mark in bitmap */
   hl_bitmap_set_bit(ty, id);

   return link;
}

void
term_link_free(Termpty *ty, Term_Link *link)
{
   if (!link || !ty)
     return;
   uint16_t id = (link - ty->hl.links);

   eina_stringshare_del(link->key);
   link->key = NULL;
   eina_stringshare_del(link->url);
   link->url = NULL;

   /* Remove from bitmap */
   hl_bitmap_clear_bit(ty, id);
}

/* For the link the termstate drops: no cell counts it, so a link never
 * written to would otherwise hold its slot forever. */
void
term_link_free_if_unused(Termpty *ty, uint16_t link_id)
{
   if (link_id && (ty->hl.links[link_id].refcount == 0))
     term_link_free(ty, ty->hl.links + link_id);
}

void
term_link_table_drop_if_empty(Termpty *ty)
{
   uint32_t i;

   if (!ty->hl.links)
     return;
   /* id 0 is reserved, and always marked */
   if (ty->hl.bitmap[0] != 1)
     return;
   for (i = 1; i < HL_LINKS_MAX / 8; i++)
     {
        if (ty->hl.bitmap[i])
          return;
     }
   free(ty->hl.links);
   ty->hl.links = NULL;
   ty->hl.size = 0;
}

#if defined(BINARY_TYFUZZ) || defined(BINARY_TYTEST)

/* Feed a NUL-terminated ASCII string as if the PTY sent it. */
static void
_ty_feed(Termpty *ty, const char *str)
{
   Eina_Unicode buf[256];
   int i, j = 0;

   for (i = 0; str[i] && j < 255; i++, j++)
     buf[j] = (unsigned char)str[i];
   buf[j] = 0;
   termpty_handle_buf(ty, buf, j);
}

/* Feed an array of raw Eina_Unicode codepoints as if the PTY sent them
 * (bypasses UTF-8 decoding so codepoints such as U+2733 or U+FE0F can be
 * fed directly, and so a codepoint pair can be split across two calls to
 * exercise termpty_text_append()'s VS16 retro-widen). */
static void
_ty_feed_uni(Termpty *ty, const Eina_Unicode *codepoints, int len)
{
   termpty_handle_buf(ty, codepoints, len);
}

/* Minimal Termpty allocator for unit tests — no fd, no EFL object.
 * Requires eina+ecore init so that ecore_timer_add (watchdog) works. */
static void
_ty_test_init(Termpty *ty, int w, int h)
{
   eina_init();
   ecore_init();

   memset(ty, 0, sizeof(*ty));
   ty->w = w;
   ty->h = h;
   ty->cell_w = TY_CH_W;
   ty->cell_h = TY_CH_H;
   ty->fd = -1;
   ty->slavefd = -1;
   ty->pid = -1;
   ty->backlog_scrollback = 50;
   /* Real defaults (emoji_dbl_width off) so codepoints above 0xA0, such as
    * emoji, exercise the same ty->config->emoji_dbl_width path production
    * code takes. */
   ty->config = config_new();
   assert(ty->config);
   termpty_resize_tabs(ty, 0, w);
   termpty_reset_state(ty);
   ty->screen  = calloc(1, sizeof(Termcell) * w * h);
   ty->screen2 = calloc(1, sizeof(Termcell) * w * h);
   ty->hl.bitmap = calloc(1, HL_LINKS_MAX / 8);
   ty->hl.bitmap[0] = 1; /* id 0 reserved */
   assert(ty->screen && ty->screen2 && ty->hl.bitmap);
}

static void
_ty_test_shutdown(Termpty *ty)
{
   termpty_sync_output_reset(ty);
   termpty_notify_free(ty);
   termpty_program_status_clear_all(ty);
   termpty_backlog_free(ty);
   free(ty->screen);
   free(ty->screen2);
   free(ty->tabs);
   free(ty->hl.bitmap);
   free(ty->buf);
   config_del(ty->config);

   ecore_shutdown();
   eina_shutdown();
}

/* Helper: read codepoint of cell (x,y) via the read accessor. */
static Eina_Unicode
_ty_cell_cp(Termpty *ty, int x, int y)
{
   ssize_t w = 0;
   const Termcell *cells = termpty_cellrow_get(ty, y, &w);
   if (!cells || x >= w) return 0;
   return cells[x].codepoint;
}

/* Helper: read att.dblwidth of cell (x,y) via the read accessor. */
static Eina_Bool
_ty_cell_dblwidth(Termpty *ty, int x, int y)
{
   ssize_t w = 0;
   const Termcell *cells = termpty_cellrow_get(ty, y, &w);
   if (!cells || x >= w) return EINA_FALSE;
   return cells[x].att.dblwidth;
}

/* Test 1: Frame coherence.
 * BSU; write "foo"; ESU.  The read accessor must return the pre-BSU (blank)
 * row until ESU is received, and the live "foo" after. */
int
tytest_sync_frame_coherence(void)
{
   Termpty ty;
   const Termcell *row;
   ssize_t w = 0;

   _ty_test_init(&ty, 80, 24);

   /* Pre-BSU: row 0 is blank. */
   row = termpty_cellrow_get(&ty, 0, &w);
   assert(row);
   assert(row[0].codepoint == 0);

   /* Begin Synchronized Update. */
   _ty_feed(&ty, "\x1b[?2026h");
   assert(ty.sync_output.active == EINA_TRUE);
   assert(ty.sync_output.shadow_rows != NULL);

   /* Write "foo" to row 0.  Writes to live row; the eager snapshot taken at BSU is unaffected. */
   _ty_feed(&ty, "\r\x1b[2Kfoo");

   /* Renderer sees old blank row (snapshot). */
   row = termpty_cellrow_get(&ty, 0, &w);
   assert(row);
   assert(row[0].codepoint == 0); /* snapshot: still blank */

   /* Writeable accessor sees live row with 'f'. */
   {
      Termcell *live = termpty_cellrow_get_writeable(&ty, 0, &w);
      assert(live);
      assert(live[0].codepoint == 'f');
   }

   /* End Synchronized Update. */
   _ty_feed(&ty, "\x1b[?2026l");
   assert(ty.sync_output.active == EINA_FALSE);
   assert(ty.sync_output.shadow_rows == NULL);

   /* After ESU the read accessor returns the live row. */
   assert(_ty_cell_cp(&ty, 0, 0) == 'f');
   assert(_ty_cell_cp(&ty, 1, 0) == 'o');
   assert(_ty_cell_cp(&ty, 2, 0) == 'o');

   _ty_test_shutdown(&ty);
   return 0;
}

/* Test 2: Watchdog teardown.
 * BSU + partial write, then force watchdog expiry by calling reset directly.
 * Snapshot freed, no leaks, subsequent read returns live (partial) state. */
int
tytest_sync_watchdog_teardown(void)
{
   Termpty ty;

   _ty_test_init(&ty, 80, 24);

   _ty_feed(&ty, "\x1b[?2026h");
   assert(ty.sync_output.active == EINA_TRUE);
   _ty_feed(&ty, "\r\x1b[2Kpartial");

   /* Simulate watchdog by calling reset (same effect as timer firing). */
   termpty_sync_output_reset(&ty);
   assert(ty.sync_output.active == EINA_FALSE);
   assert(ty.sync_output.shadow_rows == NULL);
   assert(ty.sync_output.watchdog == NULL);

   /* Live state has the partial write. */
   assert(_ty_cell_cp(&ty, 0, 0) == 'p');

   _ty_test_shutdown(&ty);
   return 0;
}

/* Test 3: Nested ESU/BSU.
 * BSU "A" ESU "B" BSU "C" ESU.  After first ESU the renderer sees "A".
 * After second ESU it sees "A...B...C" (all live). */
int
tytest_sync_nested(void)
{
   Termpty ty;

   _ty_test_init(&ty, 80, 24);

   /* First sync window: write 'A' to col 0. */
   _ty_feed(&ty, "\x1b[?2026h");
   _ty_feed(&ty, "\r\x1b[2KA");

   /* Renderer still sees blank (snapshot). */
   assert(_ty_cell_cp(&ty, 0, 0) == 0);

   _ty_feed(&ty, "\x1b[?2026l"); /* ESU */
   assert(ty.sync_output.active == EINA_FALSE);
   /* Now renderer sees live: "A". */
   assert(_ty_cell_cp(&ty, 0, 0) == 'A');

   /* Write "B" outside sync (visible immediately). */
   _ty_feed(&ty, "\x1b[2GB"); /* cursor to col 2, write 'B' */

   /* Second sync window: write 'C' at col 4. */
   _ty_feed(&ty, "\x1b[?2026h");
   _ty_feed(&ty, "\x1b[4GC");

   /* Renderer still sees pre-second-BSU state: 'A'@0, 'B'@1, nothing at 3. */
   assert(_ty_cell_cp(&ty, 0, 0) == 'A');
   assert(_ty_cell_cp(&ty, 3, 0) == 0);

   _ty_feed(&ty, "\x1b[?2026l"); /* second ESU */
   assert(ty.sync_output.active == EINA_FALSE);
   assert(_ty_cell_cp(&ty, 1, 0) == 'B'); /* inter-window write survives second snapshot/restore */
   assert(_ty_cell_cp(&ty, 3, 0) == 'C');

   _ty_test_shutdown(&ty);
   return 0;
}

/* Test 4: Resize during sync.
 * BSU + writes + termpty_resize.  Snapshot freed, sync inactive. */
int
tytest_sync_resize(void)
{
   Termpty ty;

   _ty_test_init(&ty, 80, 24);

   _ty_feed(&ty, "\x1b[?2026h");
   assert(ty.sync_output.active == EINA_TRUE);
   _ty_feed(&ty, "\r\x1b[2Khello");

   /* Resize invalidates the sync window. */
   termpty_resize(&ty, 40, 24);
   assert(ty.sync_output.active == EINA_FALSE);
   assert(ty.sync_output.shadow_rows == NULL);

   _ty_test_shutdown(&ty);
   return 0;
}

/* A resize must keep the alternate screen's cells that still fit: curses
 * applications only redraw what they think changed after SIGWINCH, so
 * dropping them leaves the screen blank (issue #212). */
int
tytest_altscreen_resize_keeps_content(void)
{
   Termpty ty;

   _ty_test_init(&ty, 80, 24);

   _ty_feed(&ty, "\x1b[1;1Hnormal");
   _ty_feed(&ty, "\x1b[?1049h");
   assert(ty.altbuf);
   _ty_feed(&ty, "\x1b[3;1Halpha");
   assert(_ty_cell_cp(&ty, 1, 2) == 'l');

   /* Shrinking keeps what still fits. */
   termpty_resize(&ty, 70, 20);
   assert(ty.altbuf);
   assert(_ty_cell_cp(&ty, 1, 2) == 'l');
   assert(_ty_cell_cp(&ty, 4, 2) == 'a');

   /* Growing keeps it too, on the same row. */
   termpty_resize(&ty, 100, 30);
   assert(_ty_cell_cp(&ty, 1, 2) == 'l');

   /* The normal screen went through the rewrap path meanwhile. */
   _ty_feed(&ty, "\x1b[?1049l");
   assert(!ty.altbuf);
   assert(_ty_cell_cp(&ty, 1, 0) == 'o');

   _ty_test_shutdown(&ty);
   return 0;
}

/* Test 5: Soft reset during sync.
 * BSU + writes + DECSTR (\e[!p). Snapshot freed. */
int
tytest_sync_soft_reset(void)
{
   Termpty ty;

   _ty_test_init(&ty, 80, 24);

   _ty_feed(&ty, "\x1b[?2026h");
   assert(ty.sync_output.active == EINA_TRUE);
   _ty_feed(&ty, "\r\x1b[2Kworld");

   /* DECSTR — soft reset. */
   _ty_feed(&ty, "\x1b[!p");
   assert(ty.sync_output.active == EINA_FALSE);
   assert(ty.sync_output.shadow_rows == NULL);

   _ty_test_shutdown(&ty);
   return 0;
}

/* Change-callback coalescing (mode 2026)
 * termio's _smart_pty_change() drops pty change callbacks while
 * sync_output.active is true, so the whole render pipeline depends on
 * _sync_output_end() firing cb.change.func exactly once when the window
 * closes: on ESU, on the watchdog, or on an alt-buffer switch.
 * _ty_feed() calls termpty_handle_buf() directly, bypassing the fire in
 * termpty_read_cb(), so the counter below sees the sync path and nothing
 * else. */

/* Counts the number of times the change callback fires. */
static void
_ty_change_cb_count(void *data)
{
   int *fires = data;

   (*fires)++;
}

/* Counts and stops the main loop so the watchdog test need not wait. */
static void
_ty_change_cb_count_quit(void *data)
{
   int *fires = data;

   (*fires)++;
   ecore_main_loop_quit();
}

/* safety timer for the watchdog test */
static Eina_Bool
_ty_loop_timeout_cb(void *data)
{
   Ecore_Timer **timer = data;

   *timer = NULL; /* timer owns itself once it has fired */
   ecore_main_loop_quit();
   return ECORE_CALLBACK_CANCEL;
}

/* Test 6: One coalesced frame per BSU/ESU pair.
 * No change callback may fire between BSU and ESU, however many writes the
 * burst contains; ESU queues exactly one. */
int
tytest_sync_change_cb_coalesced(void)
{
   Termpty ty;
   int fires = 0;

   _ty_test_init(&ty, 80, 24);
   ty.cb.change.func = _ty_change_cb_count;
   ty.cb.change.data = &fires;

   /* ESU with no window open has nothing to render. */
   _ty_feed(&ty, "\x1b[?2026l");
   assert(fires == 0);

   _ty_feed(&ty, "\x1b[?2026h");
   assert(ty.sync_output.active == EINA_TRUE);
   assert(fires == 0);

   /* A burst of full-line clears and rewrites: the pattern some TUIs
    * emit.  Every one of these mutates the live screen; none may queue a
    * frame. */
   _ty_feed(&ty, "\r\x1b[2Kfoo\r\x1b[2Kbar\r\x1b[2Kbaz");
   assert(fires == 0);

   /* Nested BSU only pushes the watchdog deadline back. */
   _ty_feed(&ty, "\x1b[?2026h");
   assert(ty.sync_output.active == EINA_TRUE);
   assert(fires == 0);

   /* ESU closes the window and queues the single coalesced frame. */
   _ty_feed(&ty, "\x1b[?2026l");
   assert(ty.sync_output.active == EINA_FALSE);
   assert(fires == 1);
   assert(_ty_cell_cp(&ty, 0, 0) == 'b'); /* last write of the burst */

   /* A second ESU has no window to close: no extra frame. */
   _ty_feed(&ty, "\x1b[?2026l");
   assert(fires == 1);

   _ty_test_shutdown(&ty);
   return 0;
}

/* Test 7: The watchdog queues the frame when ESU never arrives.
 * Without this, a buggy or killed app would leave the window open and
 * _smart_pty_change() would keep dropping frames forever. */
int
tytest_sync_change_cb_watchdog(void)
{
   Termpty ty;
   int fires = 0;
   /* ecore_timer_add() assigns safety before the main loop runs, so the
    * callback never sees it uninitialized; the NULL only silences clang's
    * -Wuninitialized-const-pointer on passing &safety */
   Ecore_Timer *safety = NULL;

   _ty_test_init(&ty, 80, 24);
   ty.cb.change.func = _ty_change_cb_count_quit;
   ty.cb.change.data = &fires;

   _ty_feed(&ty, "\x1b[?2026h");
   _ty_feed(&ty, "\r\x1b[2Kpartial");
   assert(ty.sync_output.active == EINA_TRUE);
   assert(ty.sync_output.watchdog != NULL);
   assert(fires == 0);

   /* No ESU is ever sent.  The 150ms watchdog has to end the window on its
    * own; the safety timer only keeps a broken watchdog from hanging the
    * suite. */
   safety = ecore_timer_add(5.0, _ty_loop_timeout_cb, &safety);
   ecore_main_loop_begin();
   if (safety) ecore_timer_del(safety);

   assert(fires == 1);
   assert(ty.sync_output.active == EINA_FALSE);
   assert(ty.sync_output.watchdog == NULL);
   assert(ty.sync_output.shadow_rows == NULL);
   /* The frame that got queued shows the live, partial burst. */
   assert(_ty_cell_cp(&ty, 0, 0) == 'p');

   _ty_test_shutdown(&ty);
   return 0;
}

/* Test 8: An alt-buffer switch mid-sync queues one frame.
 * The window is invalidated (the app is expected to re-bracket), and the
 * renderer must be told, or the swapped-in screen never gets painted. */
int
tytest_sync_change_cb_altscreen(void)
{
   Termpty ty;
   int fires = 0;

   _ty_test_init(&ty, 80, 24);
   ty.cb.change.func = _ty_change_cb_count;
   ty.cb.change.data = &fires;

   _ty_feed(&ty, "\x1b[?2026h");
   _ty_feed(&ty, "\r\x1b[2Kmain");
   assert(ty.sync_output.active == EINA_TRUE);
   assert(fires == 0);

   /* DECSET 1049 -- switch to the alternate buffer. */
   _ty_feed(&ty, "\x1b[?1049h");
   assert(ty.sync_output.active == EINA_FALSE);
   assert(ty.sync_output.shadow_rows == NULL);
   assert(fires == 1);

   /* Back to the normal buffer with no window open: no frame from the sync
    * path. */
   _ty_feed(&ty, "\x1b[?1049l");
   assert(fires == 1);

   _ty_test_shutdown(&ty);
   return 0;
}

/* Grow ty->hl.size past 32768 so it reaches HL_LINKS_MAX (65536), then
 * tear the pty down with termpty_free().  Uses a heap-allocated Termpty,
 * since termpty_free() ends with free(ty). */
int
tytest_hl_links_free_full(void)
{
   Termpty *ty = calloc(1, sizeof(Termpty));
   Config *config;
   Term_Link *link;

   assert(ty);
   _ty_test_init(ty, 80, 24);

   while (ty->hl.size < HL_LINKS_MAX)
     {
        link = term_link_new(ty);
        assert(link);
     }

   config = ty->config;
   termpty_free(ty);
   config_del(config);
   ecore_shutdown();
   eina_shutdown();
   return 0;
}

/* Fill every hyperlink id (id 0 is reserved) so the bitmap is completely
 * full, then check that one more allocation fails cleanly. */
int
tytest_hl_links_exhausted(void)
{
   Termpty ty;
   Term_Link *link;
   int i;

   _ty_test_init(&ty, 80, 24);

   for (i = 0; i < HL_LINKS_MAX - 1; i++)
     {
        link = term_link_new(&ty);
        assert(link);
     }

   link = term_link_new(&ty);
   assert(!link);

   free(ty.hl.links);
   _ty_test_shutdown(&ty);
   return 0;
}

/* Compare what was written back to the application, then drop it. */
static void
_ty_reply_is(Termpty *ty, const char *expected)
{
   size_t len = strlen(expected);

   assert(ty->write_buffer.len == len);
   assert(!memcmp(ty->write_buffer.buf + ty->write_buffer.gap, expected, len));
   ty_sb_free(&ty->write_buffer);
}

/* The memcmp against zero is deliberate: storing the colour must break it. */
int
tytest_sgr_58_no_leak(void)
{
   static const char *const probes[] = {
      "\x1b[58;5;1m",
      "\x1b[58:5:1m",
      "\x1b[58;2;59;34;76m",
      "\x1b[58:2::59:34:76m",
      "\x1b[58:2:0:59:34:76m",
      "\x1b[58:2:59:34:76m",
      "\x1b[58:1:5m",
      "\x1b[59m",
   };
   Termpty ty;
   Termatt zero;
   unsigned int i;

   _ty_test_init(&ty, 80, 24);
   memset(&zero, 0, sizeof(zero));

   for (i = 0; i < EINA_C_ARRAY_LENGTH(probes); i++)
     {
        _ty_feed(&ty, probes[i]);
        assert(!memcmp(&ty.termstate.att, &zero, sizeof(zero)));
     }

   _ty_feed(&ty, "\x1b[58;2;59;34;76;1m");
   assert(ty.termstate.att.bold);
   assert(!ty.termstate.att.faint);
   assert(ty.termstate.att.fg == COL_DEF);

   _ty_test_shutdown(&ty);
   return 0;
}

/* XTMODKEYS: CSI > Pp ; Pv m, Pp selects the resource, Pv is the value. */
int
tytest_xmodkeys_set(void)
{
   Termpty ty;

   _ty_test_init(&ty, 80, 24);

   _ty_feed(&ty, "\x1b[>4;2m");
   assert(ty.termstate.xmod[XMOD_OTHER] == 2);
   assert(ty.termstate.xmod[XMOD_FUNCTIONS] == 0);

   _ty_feed(&ty, "\x1b[>1;3m");
   assert(ty.termstate.xmod[XMOD_CURSOR] == 3);
   assert(ty.termstate.xmod[XMOD_OTHER] == 2);

   /* Pv omitted: back to the initial value. */
   _ty_feed(&ty, "\x1b[>4m");
   assert(ty.termstate.xmod[XMOD_OTHER] == 0);

   /* modifyModifierKeys and modifySpecialKeys are resources too. */
   _ty_feed(&ty, "\x1b[>6;1m");
   assert(ty.termstate.xmod[XMOD_MODIFIERS] == 1);
   _ty_feed(&ty, "\x1b[>7;1m");
   assert(ty.termstate.xmod[XMOD_SPECIAL] == 1);

   /* No parameter at all: every resource is reset. */
   _ty_feed(&ty, "\x1b[>4;2m");
   _ty_feed(&ty, "\x1b[>m");
   assert(ty.termstate.xmod[XMOD_CURSOR] == 0);
   assert(ty.termstate.xmod[XMOD_OTHER] == 0);

   /* CSI > Pp n resets a single resource. */
   _ty_feed(&ty, "\x1b[>4;2m");
   _ty_feed(&ty, "\x1b[>4n");
   assert(ty.termstate.xmod[XMOD_OTHER] == 0);

   /* An out of range resource changes nothing. */
   _ty_feed(&ty, "\x1b[>4;2m");
   _ty_feed(&ty, "\x1b[>8;1m");
   assert(ty.termstate.xmod[XMOD_OTHER] == 2);

   _ty_test_shutdown(&ty);
   return 0;
}

/* XTQMODKEYS: CSI ? Pp m, answered as an XTMODKEYS set. */
int
tytest_xmodkeys_query(void)
{
   Termpty ty;

   _ty_test_init(&ty, 80, 24);

   _ty_feed(&ty, "\x1b[?4m");
   _ty_reply_is(&ty, "\x1b[>4;0m");

   _ty_feed(&ty, "\x1b[>4;2m");
   _ty_feed(&ty, "\x1b[?4m");
   _ty_reply_is(&ty, "\x1b[>4;2m");

   _ty_feed(&ty, "\x1b[?1m");
   _ty_reply_is(&ty, "\x1b[>1;0m");

   _ty_test_shutdown(&ty);
   return 0;
}

/* DECSTR and RIS put every XTMODKEYS resource back to its initial value */
int
tytest_xmodkeys_reset(void)
{
   Termpty ty;

   _ty_test_init(&ty, 80, 24);

   _ty_feed(&ty, "\x1b[>4;1m\x1b[>1;3m");
   _ty_feed(&ty, "\x1b[!p");
   assert(ty.termstate.xmod[XMOD_OTHER] == 0);
   assert(ty.termstate.xmod[XMOD_CURSOR] == 0);

   _ty_feed(&ty, "\x1b[>4;2m");
   _ty_feed(&ty, "\x1b" "c");
   assert(ty.termstate.xmod[XMOD_OTHER] == 0);

   _ty_test_shutdown(&ty);
   return 0;
}

/* XTGETTCAP: DCS + q <hex names> ST, one reply per name. */
int
tytest_xtgettcap(void)
{
   Termpty ty;

   _ty_test_init(&ty, 80, 24);

   /* Ms, the capability opentui asks for, lowercase hex as it sends it */
   _ty_feed(&ty, "\x1bP+q4d73\x1b\\");
   _ty_reply_is(&ty, "\x1bP1+r4d73=1B5D35323B25703125733B257032257307\x1b\\");
   /* unknown, then known: one reply each, processing goes on */
   _ty_feed(&ty, "\x1bP+q787878;616d\x1b\\");
   _ty_reply_is(&ty, "\x1bP0+r787878\x1b\\\x1bP1+r616d\x1b\\");
   /* empty list */
   _ty_feed(&ty, "\x1bP+q\x1b\\");
   _ty_reply_is(&ty, "\x1bP0+r\x1b\\");
   /* an ESC inside the name is not hex: rejected, nothing echoed */
   _ty_feed(&ty, "\x1bP+q4\x1b" "1\x1b\\");
   _ty_reply_is(&ty, "\x1bP0+r\x1b\\");
   /* a name too long for the buffers: unknown, but echoed back whole */
   {
      char half[2 * 75 + 1], reply[6 + 2 * 150 + 2 + 2];
      int i;

      for (i = 0; i < (int)sizeof(half) - 1; i += 2)
        memcpy(half + i, "78", 2);
      half[sizeof(half) - 1] = '\0';
      _ty_feed(&ty, "\x1bP+q");
      _ty_feed(&ty, half);
      _ty_feed(&ty, half);
      _ty_feed(&ty, "\x1b\\");
      snprintf(reply, sizeof(reply), "\x1bP0+r%s%s\x1b\\", half, half);
      _ty_reply_is(&ty, reply);
   }
   /* TN follows the configured TERM */
   ty.config->term_type = TERM_TYPE_TERMINOLOGY;
   _ty_feed(&ty, "\x1bP+q544e\x1b\\");
   _ty_reply_is(&ty, "\x1bP1+r544e=787465726D2D7465726D696E6F6C6F6779\x1b\\");

   _ty_test_shutdown(&ty);
   return 0;
}

/* How many times ty->cb.progress fired */
static int _osc9_progress_calls = 0;

static void
_osc9_progress_count(void *data EINA_UNUSED)
{
   _osc9_progress_calls++;
}

/* Every row of the ConEmu state/value table, as tmux's Spb sends it */
int
tytest_osc9_progress(void)
{
   Termpty ty;

   _ty_test_init(&ty, 80, 24);

   _ty_feed(&ty, "\x1b]9;4;1;50\x1b\\");
   assert(ty.progress.state == TERMPTY_PROGRESS_NORMAL);
   assert(ty.progress.value == 50);
   /* clamped */
   _ty_feed(&ty, "\x1b]9;4;1;150\x07");
   assert(ty.progress.value == 100);
   /* a set report without a value starts over at 0 */
   _ty_feed(&ty, "\x1b]9;4;1\x07");
   assert(ty.progress.value == 0);
   _ty_feed(&ty, "\x1b]9;4;1;\x07");
   assert(ty.progress.value == 0);
   /* a trailing ';' is accepted */
   _ty_feed(&ty, "\x1b]9;4;1;50;\x1b\\");
   assert(ty.progress.value == 50);
   /* error and pause keep the value */
   _ty_feed(&ty, "\x1b]9;4;2\x07");
   assert(ty.progress.state == TERMPTY_PROGRESS_ERROR);
   assert(ty.progress.value == 50);
   _ty_feed(&ty, "\x1b]9;4;4\x07");
   assert(ty.progress.state == TERMPTY_PROGRESS_PAUSED);
   assert(ty.progress.value == 50);
   /* unless they carry one of their own */
   _ty_feed(&ty, "\x1b]9;4;2;30\x07");
   assert(ty.progress.state == TERMPTY_PROGRESS_ERROR);
   assert(ty.progress.value == 30);
   /* remove and indeterminate leave the value alone, as tmux sends them */
   _ty_feed(&ty, "\x1b]9;4;0;57\x1b\\");
   assert(ty.progress.state == TERMPTY_PROGRESS_NONE);
   assert(ty.progress.value == 30);
   _ty_feed(&ty, "\x1b]9;4;3;57\x1b\\");
   assert(ty.progress.state == TERMPTY_PROGRESS_INDETERMINATE);
   assert(ty.progress.value == 30);
   /* so a later error restores it */
   _ty_feed(&ty, "\x1b]9;4;2\x07");
   assert(ty.progress.state == TERMPTY_PROGRESS_ERROR);
   assert(ty.progress.value == 30);
   /* a huge value does not overflow */
   _ty_feed(&ty, "\x1b]9;4;1;99999999999999\x07");
   assert(ty.progress.state == TERMPTY_PROGRESS_NORMAL);
   assert(ty.progress.value == 100);
   /* malformed reports change nothing */
   _ty_feed(&ty, "\x1b]9;4;1;5x\x07");
   _ty_feed(&ty, "\x1b]9;4;7;10\x07");
   assert(ty.progress.state == TERMPTY_PROGRESS_NORMAL);
   assert(ty.progress.value == 100);
   /* RIS forgets everything */
   _ty_feed(&ty, "\033c");
   assert(ty.progress.state == TERMPTY_PROGRESS_NONE);
   assert(ty.progress.value == 0);

   _ty_test_shutdown(&ty);
   return 0;
}

/* The callback fires only when (state, value) actually changed */
int
tytest_osc9_progress_cb(void)
{
   Termpty ty;

   _ty_test_init(&ty, 80, 24);
   ty.cb.progress.func = _osc9_progress_count;
   _osc9_progress_calls = 0;

   /* one call per well-formed report; the change filter lives in
    * termio, which compares against what it last showed */
   _ty_feed(&ty, "\x1b]9;4;1;50\x1b\\");
   _ty_feed(&ty, "\x1b]9;4;1;50\x1b\\");
   assert(_osc9_progress_calls == 2);
   /* a value change: one more */
   _ty_feed(&ty, "\x1b]9;4;1;60\x1b\\");
   assert(_osc9_progress_calls == 3);
   /* a state change keeping the value: one more */
   _ty_feed(&ty, "\x1b]9;4;4\x1b\\");
   assert(_osc9_progress_calls == 4);
   /* the same report again: one more */
   _ty_feed(&ty, "\x1b]9;4;4\x1b\\");
   assert(_osc9_progress_calls == 5);
   /* malformed: none */
   _ty_feed(&ty, "\x1b]9;4;1;5x\x1b\\");
   assert(_osc9_progress_calls == 5);

   _ty_test_shutdown(&ty);
   return 0;
}

#if defined(BINARY_TYTEST)
/* OSC 777 is dropped entirely, notifications included, when gated off. */
int
tytest_notify_gated(void)
{
   Termpty ty;

   _ty_test_init(&ty, 80, 24);

   tytest_notifications_clear();
   _ty_feed(&ty, "\x1b]777;notify;Visible;yes\x07");
   assert(tytest_notifications_get());

   ty.config->notification_escapes = EINA_FALSE;
   _ty_feed(&ty, "\x1b]777;notify;Hidden;no\x07");
   assert(tytest_notifications_get());
   assert(!strstr(tytest_notifications_get(), "Hidden"));

   ty.config->notification_escapes = EINA_TRUE;
   _ty_feed(&ty, "\x1b]777;notify;Shown;again\x07");
   assert(strstr(tytest_notifications_get(), "again"));

   _ty_test_shutdown(&ty);
   return 0;
}

/* A flood of d=0 chunks with distinct ids only recycles entries: making
 * a new pending notification past NOTIFY_PENDING_MAX evicts the oldest. */
int
tytest_notify_pending_cap(void)
{
   Termpty ty;
   char seq[64];
   int i;

   _ty_test_init(&ty, 80, 24);

   for (i = 0; i < NOTIFY_PENDING_MAX + 1; i++)
     {
        snprintf(seq, sizeof(seq), "\x1b]99;i=p%d:d=0;chunk %d\x1b\\", i, i);
        _ty_feed(&ty, seq);
     }
   assert(eina_list_count(ty.notify_pending) == NOTIFY_PENDING_MAX);
   /* the oldest, p0, was evicted: completing it now shows on its own */
   tytest_notifications_clear();
   _ty_feed(&ty, "\x1b]99;i=p0;done\x1b\\");
   assert(strstr(tytest_notifications_get(), "chunk 0") == NULL);
   assert(strstr(tytest_notifications_get(), "done") != NULL);

   _ty_test_shutdown(&ty);
   return 0;
}

static Eina_Bool _ps_exit_cb_gone = EINA_FALSE;

static void
_ps_exit_cb(void *data)
{
   Termpty_Program_State state = TERMPTY_PROGRAM_STATE_NONE;
   int progress = -1;

   termpty_program_status_summary_get(data, &state, &progress);
   /* the drop must have happened before the exited callback runs */
   _ps_exit_cb_gone = (state == TERMPTY_PROGRAM_STATE_ERROR);
}

int
tytest_program_status_exit(void)
{
   Termpty ty;
   Ecore_Exe_Event_Del ev;
   Termpty_Program_State state = TERMPTY_PROGRAM_STATE_NONE;
   int progress = -1;

   _ty_test_init(&ty, 80, 24);

   _ty_feed(&ty, "\x1b]7501;id=w:state=working\x1b\\");
   _ty_feed(&ty, "\x1b]7501;id=i:state=idle\x1b\\");
   _ty_feed(&ty, "\x1b]7501;id=b:state=blocked\x1b\\");
   _ty_feed(&ty, "\x1b]7501;id=d:state=done\x1b\\");
   _ty_feed(&ty, "\x1b]7501;id=e:state=error\x1b\\");
   termpty_program_status_summary_get(&ty, &state, &progress);
   assert(state == TERMPTY_PROGRAM_STATE_BLOCKED);

   ty.pid = 42;
   ty.cb.exited.func = _ps_exit_cb;
   ty.cb.exited.data = &ty;
   memset(&ev, 0, sizeof(ev));
   ev.pid = 42;
   _cb_exe_exit(&ty, 0, &ev);

   assert(_ps_exit_cb_gone);
   assert(ty.pid == -1);
   termpty_program_status_summary_get(&ty, &state, &progress);
   assert(state == TERMPTY_PROGRAM_STATE_ERROR);

   _ty_test_shutdown(&ty);
   return 0;
}

/* The query is answered with what is implemented, silence when gated */
int
tytest_notify_query_gated(void)
{
   Termpty ty;

   _ty_test_init(&ty, 80, 24);

   /* opentui's probe, ended with ST: answered with ST */
   _ty_feed(&ty, "\x1b]99;i=opentui-notifications:p=?;\x1b\\");
   _ty_reply_is(&ty,
                "\x1b]99;i=opentui-notifications:p=?;"
                "p=title,body,?:o=always,unfocused,invisible:u=0,1,2:w=1\x1b\\");

   /* ended with BEL: answered with BEL */
   _ty_feed(&ty, "\x1b]99;i=q2:p=?;\x07");
   _ty_reply_is(&ty,
                "\x1b]99;i=q2:p=?;p=title,body,?:o=always,unfocused,invisible:u=0,1,2:w=1\x07");

   /* no id: i=0 */
   _ty_feed(&ty, "\x1b]99;p=?;\x1b\\");
   _ty_reply_is(&ty,
                "\x1b]99;i=0:p=?;p=title,body,?:o=always,unfocused,invisible:u=0,1,2:w=1\x1b\\");

   /* an id with characters outside the set: not echoed, i=0 */
   _ty_feed(&ty, "\x1b]99;i=evil$(id):p=?;\x1b\\");
   _ty_reply_is(&ty,
                "\x1b]99;i=0:p=?;p=title,body,?:o=always,unfocused,invisible:u=0,1,2:w=1\x1b\\");

   /* key order does not matter */
   _ty_feed(&ty, "\x1b]99;p=?:i=late;\x1b\\");
   _ty_reply_is(&ty,
                "\x1b]99;i=late:p=?;p=title,body,?:o=always,unfocused,invisible:u=0,1,2:w=1\x1b\\");

   /* a query in the middle of a chunked notification keeps it */
   _ty_feed(&ty, "\x1b]99;i=k:d=0;kept \x1b\\");
   _ty_feed(&ty, "\x1b]99;i=k2:p=?;\x1b\\");
   _ty_reply_is(&ty,
                "\x1b]99;i=k2:p=?;p=title,body,?:o=always,unfocused,invisible:u=0,1,2:w=1\x1b\\");
   _ty_feed(&ty, "\x1b]99;i=k;title\x1b\\");
   _ty_feed(&ty, "\x1b]99;i=k2:p=?;\x1b\\");
   _ty_reply_is(&ty,
                "\x1b]99;i=k2:p=?;p=title,body,?:o=always,unfocused,invisible:u=0,1,2:w=1\x1b\\");
   assert(strstr(tytest_notifications_get(), "kept title"));

   /* with the option off, no reply and no notification */
   ty.config->notification_escapes = EINA_FALSE;
   _ty_feed(&ty, "\x1b]99;i=x:p=?;\x1b\\");
   assert(ty.write_buffer.len == 0);
   _ty_feed(&ty, "\x1b]99;;nope\x1b\\");
   assert(ty.write_buffer.len == 0);
   assert(tytest_notifications_get() == NULL ||
          strstr(tytest_notifications_get(), "nope") == NULL);

   _ty_test_shutdown(&ty);
   return 0;
}

/* iTerm2 notifications through OSC 9; ConEmu sequences, malformed
 * progress reports and a gated option never reach the recorder. */
int
tytest_osc9_notify(void)
{
   Termpty ty;

   _ty_test_init(&ty, 80, 24);

   tytest_notifications_clear();
   /* the whole payload is the summary, semicolons included */
   _ty_feed(&ty, "\x1b]9;Build finished\x07");
   _ty_feed(&ty, "\x1b]9;done; 3 warnings\x1b\\");
   assert(strstr(tytest_notifications_get(), "title=Build finished"));
   assert(strstr(tytest_notifications_get(), "title=done; 3 warnings"));

   /* ConEmu sequences are never notifications */
   tytest_notifications_clear();
   _ty_feed(&ty, "\x1b]9;5\x07");
   _ty_feed(&ty, "\x1b]9;1;100\x07");
   _ty_feed(&ty, "\x1b]9;9;/tmp\x1b\\");
   _ty_feed(&ty, "\x1b]9;42\x1b\\");
   assert(tytest_notifications_get() == NULL ||
          tytest_notifications_get()[0] == '\0');

   /* malformed progress is not a notification either */
   _ty_feed(&ty, "\x1b]9;4\x07");
   _ty_feed(&ty, "\x1b]9;4;\x07");
   _ty_feed(&ty, "\x1b]9;4;5\x07");
   _ty_feed(&ty, "\x1b]9;4;tests failed\x07");
   assert(tytest_notifications_get() == NULL ||
          tytest_notifications_get()[0] == '\0');

   /* text that only looks numeric is text */
   tytest_notifications_clear();
   _ty_feed(&ty, "\x1b]9;4x\x07");
   _ty_feed(&ty, "\x1b]9;12 done\x07");
   assert(strstr(tytest_notifications_get(), "title=4x"));
   assert(strstr(tytest_notifications_get(), "title=12 done"));

   /* empty payload: nothing */
   tytest_notifications_clear();
   _ty_feed(&ty, "\x1b]9;\x07");
   assert(tytest_notifications_get() == NULL ||
          tytest_notifications_get()[0] == '\0');

   /* gated off: nothing */
   ty.config->notification_escapes = EINA_FALSE;
   _ty_feed(&ty, "\x1b]9;hidden\x07");
   assert(tytest_notifications_get() == NULL ||
          tytest_notifications_get()[0] == '\0');

   _ty_test_shutdown(&ty);
   return 0;
}
#endif

/* DECRQSS: an unsupported request is answered "invalid", DECSCL keeps its
 * reply, and a DCS that is not DECRQSS stays silent. */
int
tytest_decrqss_invalid(void)
{
   Termpty ty;

   _ty_test_init(&ty, 80, 24);

   _ty_feed(&ty, "\x1bP$qz\x1b\\");
   _ty_reply_is(&ty, "\x1bP0$r\x1b\\");
   _ty_feed(&ty, "\x1bP$q\x1b\\");            /* empty request */
   _ty_reply_is(&ty, "\x1bP0$r\x1b\\");
   _ty_feed(&ty, "\x1bP$q\x9c");              /* empty, 8-bit ST */
   _ty_reply_is(&ty, "\x1bP0$r\x1b\\");
   _ty_feed(&ty, "\x1bP$q\"px\x1b\\");        /* not DECSCL */
   _ty_reply_is(&ty, "\x1bP0$r\x1b\\");
   _ty_feed(&ty, "\x1bP$q$|\x1b\\");          /* DECSCPP: no */
   _ty_reply_is(&ty, "\x1bP0$r\x1b\\");
   _ty_feed(&ty, "\x1bP$q\"p\x1b\\");         /* DECSCL unchanged */
   _ty_reply_is(&ty, "\x1bP1$r64;1\"p\x1b\\");
   _ty_feed(&ty, "\x1bP$p\x1b\\");            /* not DECRQSS: silent */
   assert(ty.write_buffer.len == 0);

   _ty_test_shutdown(&ty);
   return 0;
}

/* DECRQSS SGR: the reply is the SGR that restores the state. */
int
tytest_decrqss_sgr(void)
{
   Termpty ty;

   _ty_test_init(&ty, 80, 24);

   _ty_feed(&ty, "\x1bP$qm\x1b\\");
   _ty_reply_is(&ty, "\x1bP1$r0m\x1b\\");

   _ty_feed(&ty, "\x1b[1;2;3;4;5;7;8;9m\x1bP$qm\x1b\\");
   _ty_reply_is(&ty, "\x1bP1$r0;1;2;3;4;5;7;8;9m\x1b\\");
   _ty_feed(&ty, "\x1b[m");

   _ty_feed(&ty, "\x1b[6m\x1bP$qm\x1b\\");
   _ty_reply_is(&ty, "\x1bP1$r0;6m\x1b\\");
   _ty_feed(&ty, "\x1b[m");

   _ty_feed(&ty, "\x1b[20;51;52;53m\x1bP$qm\x1b\\");
   _ty_reply_is(&ty, "\x1bP1$r0;20;51;52;53m\x1b\\");
   _ty_feed(&ty, "\x1b[m");

   _ty_feed(&ty, "\x1b[31;42m\x1bP$qm\x1b\\");
   _ty_reply_is(&ty, "\x1bP1$r0;31;42m\x1b\\");
   _ty_feed(&ty, "\x1b[m");

   _ty_feed(&ty, "\x1b[97;107m\x1bP$qm\x1b\\");
   _ty_reply_is(&ty, "\x1bP1$r0;97;107m\x1b\\");
   _ty_feed(&ty, "\x1b[m");

   _ty_feed(&ty, "\x1b[99;109m\x1bP$qm\x1b\\");
   _ty_reply_is(&ty, "\x1bP1$r0;99;109m\x1b\\");
   _ty_feed(&ty, "\x1b[m");

   _ty_feed(&ty, "\x1b[38;5;1;48;5;200m\x1bP$qm\x1b\\");
   _ty_reply_is(&ty, "\x1bP1$r0;38:5:1;48:5:200m\x1b\\");
   _ty_feed(&ty, "\x1b[m");

   _ty_feed(&ty, "\x1b[38;1;48;1m\x1bP$qm\x1b\\");
   _ty_reply_is(&ty, "\x1bP1$r0;38:1;48:1m\x1b\\");
   _ty_feed(&ty, "\x1b[m");

   _ty_feed(&ty, "\x1b[38;2;59;34;76m\x1bP$qm\x1b\\");
   _ty_reply_is(&ty, "\x1bP1$r0;38:2::59:34:76m\x1b\\");
   _ty_feed(&ty, "\x1b[m");

   _ty_feed(&ty, "\x1b[48;2;59;34;76m\x1bP$qm\x1b\\");
   _ty_reply_is(&ty, "\x1bP1$r0;48:2::59:34:76m\x1b\\");
   _ty_feed(&ty, "\x1b[m");

   /* RGB black is not the default colour */
   _ty_feed(&ty, "\x1b[38;2;0;0;0;48;2;0;0;0m\x1bP$qm\x1b\\");
   _ty_reply_is(&ty, "\x1bP1$r0;38:2::0:0:0;48:2::0:0:0m\x1b\\");
   _ty_feed(&ty, "\x1b[m");

   _ty_feed(&ty, "\x1b[1;31m\x1b[22;39m\x1bP$qm\x1b\\");
   _ty_reply_is(&ty, "\x1bP1$r0m\x1b\\");

   _ty_feed(&ty, "\x1b[7m\x1b" "c\x1bP$qm\x1b\\"); /* RIS */
   _ty_reply_is(&ty, "\x1bP1$r0m\x1b\\");

   _ty_test_shutdown(&ty);
   return 0;
}

/* DECRQSS for the settings Terminology keeps: DECSTBM and DECSLRM
 * report the margins 1-based, both always present. */
int
tytest_decrqss_settings(void)
{
   Termpty ty;

   _ty_test_init(&ty, 80, 24);

   _ty_feed(&ty, "\x1bP$qr\x1b\\");
   _ty_reply_is(&ty, "\x1bP1$r1;24r\x1b\\");

   _ty_feed(&ty, "\x1b[5;10r\x1bP$qr\x1b\\");
   _ty_reply_is(&ty, "\x1bP1$r5;10r\x1b\\");

   _ty_feed(&ty, "\x1b[5;24r\x1bP$qr\x1b\\");
   _ty_reply_is(&ty, "\x1bP1$r5;24r\x1b\\");

   _ty_feed(&ty, "\x1b[r\x1bP$qr\x1b\\");
   _ty_reply_is(&ty, "\x1bP1$r1;24r\x1b\\");

   _ty_feed(&ty, "\x1bP$qs\x1b\\");
   _ty_reply_is(&ty, "\x1bP1$r1;80s\x1b\\");

   _ty_feed(&ty, "\x1b[?69h\x1b[5;10s\x1bP$qs\x1b\\");
   _ty_reply_is(&ty, "\x1bP1$r5;10s\x1b\\");

   /* resetting DECLRMM resets the margins */
   _ty_feed(&ty, "\x1b[?69l\x1bP$qs\x1b\\");
   _ty_reply_is(&ty, "\x1bP1$r1;80s\x1b\\");

   /* DECSCUSR: the shape set last, blinking unless the user disabled it */
   _ty_feed(&ty, "\x1b[4 q\x1bP$q q\x1b\\");
   _ty_reply_is(&ty, "\x1bP1$r3 q\x1b\\");

   ty.config->disable_cursor_blink = EINA_TRUE;
   _ty_feed(&ty, "\x1b[6 q\x1bP$q q\x1b\\");
   _ty_reply_is(&ty, "\x1bP1$r6 q\x1b\\");
   ty.config->disable_cursor_blink = EINA_FALSE;

   _ty_feed(&ty, "\x1b[0 q\x1bP$q q\x1b\\");
   _ty_reply_is(&ty, "\x1bP1$r1 q\x1b\\");

   /* DECSCA: nothing is ever protected */
   _ty_feed(&ty, "\x1bP$q\"q\x1b\\");
   _ty_reply_is(&ty, "\x1bP1$r0\"q\x1b\\");

   /* DECSACE: stream is reported as 0, rectangle as 2 */
   _ty_feed(&ty, "\x1bP$q*x\x1b\\");
   _ty_reply_is(&ty, "\x1bP1$r0*x\x1b\\");

   _ty_feed(&ty, "\x1b[2*x\x1bP$q*x\x1b\\");
   _ty_reply_is(&ty, "\x1bP1$r2*x\x1b\\");

   _ty_test_shutdown(&ty);
   return 0;
}

int
tytest_osc_color_reset(void)
{
   Termpty ty;

   _ty_test_init(&ty, 80, 24);

   _ty_feed(&ty, "\x1b]12;#0000ff\x07\x1b]112\x07\x1b]12;?\x07");
   _ty_reply_is(&ty, "\x1b]12;rgb:8787/8888/8989\x07");
   _ty_feed(&ty, "\x1b]10;#ff0000\x07\x1b]110\x07\x1b]10;?\x07");
   _ty_reply_is(&ty, "\x1b]10;rgb:aaaa/aaaa/aaaa\x07");

   /* a "default" value resets like OSC 110/111/112 do */
   _ty_feed(&ty, "\x1b]12;#0000ff\x07\x1b]12;default\x07\x1b]12;?\x07");
   _ty_reply_is(&ty, "\x1b]12;rgb:8787/8888/8989\x07");
   _ty_feed(&ty, "\x1b]10;#ff0000\x07\x1b]10;default\x07\x1b]10;?\x07");
   _ty_reply_is(&ty, "\x1b]10;rgb:aaaa/aaaa/aaaa\x07");

   _ty_test_shutdown(&ty);
   return 0;
}

/* DECRQM: CSI ? Ps $ p and CSI Ps $ p, answered with a DECRPM,
 * CSI ? Ps ; Pm $ y resp. CSI Ps ; Pm $ y */
int
tytest_decrqm(void)
{
   Termpty ty;

   _ty_test_init(&ty, 80, 24);

   _ty_feed(&ty, "\x1b[?1$p");
   _ty_reply_is(&ty, "\x1b[?1;2$y");
   _ty_feed(&ty, "\x1b[?1h\x1b[?1$p");
   _ty_reply_is(&ty, "\x1b[?1;1$y");

   _ty_feed(&ty, "\x1b[?7$p");
   _ty_reply_is(&ty, "\x1b[?7;1$y");
   _ty_feed(&ty, "\x1b[?25$p");
   _ty_reply_is(&ty, "\x1b[?25;1$y");

   _ty_feed(&ty, "\x1b[?1002h\x1b[?1000$p\x1b[?1002$p");
   _ty_reply_is(&ty, "\x1b[?1000;2$y\x1b[?1002;1$y");

   _ty_feed(&ty, "\x1b[?1005h\x1b[?1005$p\x1b[?1006$p\x1b[?1015$p");
   _ty_reply_is(&ty, "\x1b[?1005;1$y\x1b[?1006;2$y\x1b[?1015;2$y");

   /* DECSET 1004 sends a focus-out report first: drop it */
   _ty_feed(&ty, "\x1b[?1004h");
   ty_sb_free(&ty.write_buffer);
   _ty_feed(&ty, "\x1b[?1004$p");
   _ty_reply_is(&ty, "\x1b[?1004;1$y");

   _ty_feed(&ty, "\x1b[?1035$p");
   _ty_reply_is(&ty, "\x1b[?1035;1$y");
   _ty_feed(&ty, "\x1b[?1035l\x1b[?1035$p");
   _ty_reply_is(&ty, "\x1b[?1035;2$y");
   /* DECSTR and RIS restore the default */
   _ty_feed(&ty, "\x1b[?1035l\x1b[!p\x1b[?1035$p");
   _ty_reply_is(&ty, "\x1b[?1035;1$y");
   _ty_feed(&ty, "\x1b[?1035l\x1b" "c\x1b[?1035$p");
   _ty_reply_is(&ty, "\x1b[?1035;1$y");

   _ty_feed(&ty, "\x1b[?2$p\x1b[?4$p\x1b[?2027$p");
   _ty_reply_is(&ty, "\x1b[?2;3$y\x1b[?4;4$y\x1b[?2027;4$y");

   _ty_feed(&ty, "\x1b[?1016$p\x1b[?9999$p");
   _ty_reply_is(&ty, "\x1b[?1016;0$y\x1b[?9999;0$y");

   _ty_feed(&ty, "\x1b[?$p\x1b[>4$p");
   assert(ty.write_buffer.len == 0);

   _ty_feed(&ty, "\x1b[4$p\x1b[4h\x1b[4$p\x1b[20$p");
   _ty_reply_is(&ty, "\x1b[4;2$y\x1b[4;1$y\x1b[20;0$y");

   _ty_test_shutdown(&ty);
   return 0;
}

/* DECSET 2 is DECANM, not a keyboard lock; KAM is CSI 2 h */
int
tytest_kam(void)
{
   Termpty ty;
   Keys_Handler khdl = { 0 };
   Evas_Event_Key_Down ev = { 0 };

   ev.timestamp = 1;
   _ty_test_init(&ty, 80, 24);

   _ty_feed(&ty, "\x1b[?2h");
   assert(termpty_can_handle_key(&ty, &khdl, &ev, KEYIN_ACTION_PRESS));
   _ty_feed(&ty, "\x1b[?2l");
   assert(termpty_can_handle_key(&ty, &khdl, &ev, KEYIN_ACTION_PRESS));

   _ty_feed(&ty, "\x1b[2h");
   assert(!termpty_can_handle_key(&ty, &khdl, &ev, KEYIN_ACTION_PRESS));
   _ty_feed(&ty, "\x1b[2$p");
   _ty_reply_is(&ty, "\x1b[2;1$y");
   _ty_feed(&ty, "\x1b[2l");
   assert(termpty_can_handle_key(&ty, &khdl, &ev, KEYIN_ACTION_PRESS));

   _ty_feed(&ty, "\x1b[2h\x1b[!p");
   assert(termpty_can_handle_key(&ty, &khdl, &ev, KEYIN_ACTION_PRESS));
   _ty_feed(&ty, "\x1b[2h\x1b" "c");
   assert(termpty_can_handle_key(&ty, &khdl, &ev, KEYIN_ACTION_PRESS));

   _ty_test_shutdown(&ty);
   return 0;
}

/* With DECARM reset, a repeat is dropped. Platforms with detectable
 * autorepeat send it as a press of a key still held; the others as a
 * release and a press sharing a timestamp. */
int
tytest_decarm(void)
{
   Termpty ty;
   Keys_Handler khdl = { 0 };
   Evas_Event_Key_Down ev = { 0 };

   ev.timestamp = 2;
   _ty_test_init(&ty, 80, 24);

   assert(termpty_can_handle_key(&ty, &khdl, &ev, KEYIN_ACTION_REPEAT));

   _ty_feed(&ty, "\x1b[?8l");
   assert(termpty_can_handle_key(&ty, &khdl, &ev, KEYIN_ACTION_PRESS));
   assert(!termpty_can_handle_key(&ty, &khdl, &ev, KEYIN_ACTION_REPEAT));
   khdl.last_keyup = 2;
   assert(!termpty_can_handle_key(&ty, &khdl, &ev, KEYIN_ACTION_PRESS));
   khdl.last_keyup = 1;

   _ty_feed(&ty, "\x1b[?8h");
   assert(termpty_can_handle_key(&ty, &khdl, &ev, KEYIN_ACTION_REPEAT));

   /* RIS sets DECARM back */
   _ty_feed(&ty, "\x1b[?8l\x1b" "c");
   assert(termpty_can_handle_key(&ty, &khdl, &ev, KEYIN_ACTION_REPEAT));

   _ty_test_shutdown(&ty);
   return 0;
}

int
tytest_pty_winsize(void)
{
   Termpty ty;
   struct winsize sz;

   _ty_test_init(&ty, 80, 24);

   /* a new cell size waits for the next resize, even on the same grid */
   termpty_cell_size_set(&ty, 9, 18);
   assert(ty.winsize_pending);
   termpty_resize(&ty, ty.w, ty.h);
   assert(!ty.winsize_pending);
   /* 80x24 grid, 9x18 cells */
   _pty_winsize_fill(&ty, &sz);
   assert(sz.ws_col == 80);
   assert(sz.ws_row == 24);
   assert(sz.ws_xpixel == 720);
   assert(sz.ws_ypixel == 432);

   /* the test cell size, 7x15 */
   termpty_cell_size_set(&ty, TY_CH_W, TY_CH_H);
   _pty_winsize_fill(&ty, &sz);
   assert(sz.ws_xpixel == 560);
   assert(sz.ws_ypixel == 360);

   /* the fill follows the grid */
   termpty_resize(&ty, 100, 30);
   _pty_winsize_fill(&ty, &sz);
   assert(sz.ws_xpixel == 700);
   assert(sz.ws_ypixel == 450);

   /* cell size not known yet: 0, as before */
   termpty_cell_size_set(&ty, 0, 0);
   _pty_winsize_fill(&ty, &sz);
   assert(sz.ws_xpixel == 0);
   assert(sz.ws_ypixel == 0);

   /* a product that does not fit an unsigned short: 0, not truncated */
   termpty_cell_size_set(&ty, 200, 200);
   ty.w = 400;
   ty.h = 400;
   _pty_winsize_fill(&ty, &sz);
   assert(sz.ws_xpixel == 0);
   assert(sz.ws_ypixel == 0);

   _ty_test_shutdown(&ty);
   return 0;
}

int
tytest_xtwinops_report(void)
{
   Termpty ty;

   _ty_test_init(&ty, 80, 24);

   _ty_feed(&ty, "\x1b[18t");
   _ty_reply_is(&ty, "\x1b[8;24;80t");
   _ty_feed(&ty, "\x1b[16t");
   _ty_reply_is(&ty, "\x1b[6;15;7t");
   _ty_feed(&ty, "\x1b[14t\x1b[14;0t");
   _ty_reply_is(&ty, "\x1b[4;360;560t\x1b[4;360;560t");
   _ty_feed(&ty, "\x1b[14;2t");
   _ty_reply_is(&ty, "\x1b[4;362;562t");

   /* unknown second parameter: no reply */
   _ty_feed(&ty, "\x1b[14;1t");
   assert(ty.write_buffer.len == 0);
   /* 11, 13, 15, 19, 20, 21 stay unanswered */
   _ty_feed(&ty, "\x1b[11t\x1b[13t\x1b[15t\x1b[19t\x1b[20t\x1b[21t");
   assert(ty.write_buffer.len == 0);

   /* a private marker gets no reply and no title-stack action */
   _ty_feed(&ty, "\x1b]2;foo\007\x1b[>14t\x1b[>22;2t");
   assert(ty.write_buffer.len == 0);
   assert(!ty.title_icon_stack);
   /* a marker after the first parameter is private too */
   _ty_feed(&ty, "\x1b[14>2t\x1b[22>2t");
   assert(ty.write_buffer.len == 0);
   assert(!ty.title_icon_stack);
   /* without the marker the stack still works */
   _ty_feed(&ty, "\x1b[22;2t");
   assert(ty.title_icon_stack);
   _ty_feed(&ty, "\x1b[23;2t");
   assert(!ty.title_icon_stack);

   /* cell size not known yet: 14 and 16 answer 0 */
   termpty_cell_size_set(&ty, 0, 0);
   _ty_feed(&ty, "\x1b[14t\x1b[16t");
   _ty_reply_is(&ty, "\x1b[4;0;0t\x1b[6;0;0t");
   termpty_cell_size_set(&ty, TY_CH_W, TY_CH_H);

   /* the reports follow a resize */
   termpty_resize(&ty, 100, 30);
   _ty_feed(&ty, "\x1b[18t\x1b[14t");
   _ty_reply_is(&ty, "\x1b[8;30;100t\x1b[4;450;700t");

   /* a pixel product that overflows int is clamped, not wrapped */
   ty.w = 100000;
   ty.h = 100000;
   termpty_cell_size_set(&ty, 100000, 100000);
   _ty_feed(&ty, "\x1b[14t");
   _ty_reply_is(&ty, "\x1b[4;2147483647;2147483647t");

   _ty_test_shutdown(&ty);
   return 0;
}

int
tytest_color_scheme_notify(void)
{
   Termpty ty;

   _ty_test_init(&ty, 80, 24);

   /* mode off: no report */
   termpty_color_scheme_notify(&ty);
   assert(ty.write_buffer.len == 0);

   /* enabling sends nothing by itself */
   _ty_feed(&ty, "\x1b[?2031h");
   assert(ty.write_buffer.len == 0);

   /* the fake default background 131/132/133 is light */
   termpty_color_scheme_notify(&ty);
   _ty_reply_is(&ty, "\x1b[?997;2n");

   /* the report follows a live OSC 11 */
   _ty_feed(&ty, "\x1b]11;#000000\x07");
   termpty_color_scheme_notify(&ty);
   _ty_reply_is(&ty, "\x1b[?997;1n");

   /* mode reset: no report */
   _ty_feed(&ty, "\x1b[?2031l");
   termpty_color_scheme_notify(&ty);
   assert(ty.write_buffer.len == 0);

   /* RIS clears the mode in the same step that restores the background */
   _ty_feed(&ty, "\x1b[?2031h\x1b" "c");
   termpty_color_scheme_notify(&ty);
   assert(ty.write_buffer.len == 0);

   _ty_test_shutdown(&ty);
   termio_reset_main_colors(NULL); /* other unit tests read the fake _bg */
   return 0;
}

/* The kitty keyboard query answers the stored, masked flags */
int
tytest_kitty_kbd_query(void)
{
   Termpty ty;

   _ty_test_init(&ty, 80, 24);

   _ty_feed(&ty, "\x1b[?u");       /* query */
   _ty_reply_is(&ty, "\x1b[?0u");

   /* a parameter is ignored */
   _ty_feed(&ty, "\x1b[?0u");
   _ty_reply_is(&ty, "\x1b[?0u");

   /* only implemented flags are stored and answered: 63 is all the
    * defined flags plus the undefined bit 32, masked to 31 */
   _ty_feed(&ty, "\x1b[>63u");     /* push */
   _ty_feed(&ty, "\x1b[?u");
   _ty_reply_is(&ty, "\x1b[?31u");
   _ty_feed(&ty, "\x1b[<u");       /* pop */
   _ty_feed(&ty, "\x1b[=63;1u");   /* set */
   _ty_feed(&ty, "\x1b[?u");
   _ty_reply_is(&ty, "\x1b[?31u");
   _ty_feed(&ty, "\x1b[=0;1u");    /* set */

   assert(ty.write_buffer.len == 0);

   /* CSI u with no parameter is still a cursor restore. */
   _ty_feed(&ty, "\x1b[10;20H\x1b[s\x1b[1;1H\x1b[u");
   assert(ty.cursor_state.cx == 19);
   assert(ty.cursor_state.cy == 9);

   _ty_test_shutdown(&ty);
   return 0;
}

/* The kitty keyboard flag stack. Values are not masked here: the escape
 * handler masks, the stack functions store anything. */
int
tytest_kitty_kbd_stack(void)
{
   Termpty ty;
   int i;

   _ty_test_init(&ty, 80, 24);

   /* fresh state */
   assert(termpty_kitty_kbd_flags_get(&ty) == 0);
   assert(ty.kitty_kbd[0].depth == 0);
   assert(ty.kitty_kbd[1].depth == 0);

   /* a push creates the base entry, a pop returns to it */
   termpty_kitty_kbd_push(&ty, 5);
   assert(termpty_kitty_kbd_flags_get(&ty) == 5);
   assert(ty.kitty_kbd[0].depth == 2);
   termpty_kitty_kbd_pop(&ty, 1);
   assert(termpty_kitty_kbd_flags_get(&ty) == 0);
   assert(ty.kitty_kbd[0].depth == 1);

   /* 9 pushes into 8 slots evict the base and the first value */
   termpty_kitty_kbd_pop(&ty, 10);
   for (i = 1; i <= 9; i++)
     termpty_kitty_kbd_push(&ty, i);
   assert(ty.kitty_kbd[0].depth == TERMPTY_KITTY_KBD_STACK_SIZE);
   assert(termpty_kitty_kbd_flags_get(&ty) == 9);
   for (i = 8; i >= 2; i--)
     {
        termpty_kitty_kbd_pop(&ty, 1);
        assert(termpty_kitty_kbd_flags_get(&ty) == i);
     }
   termpty_kitty_kbd_pop(&ty, 1);
   assert(ty.kitty_kbd[0].depth == 0);
   assert(termpty_kitty_kbd_flags_get(&ty) == 0);

   /* a set on an empty stack creates the base entry */
   termpty_kitty_kbd_set(&ty, 3, 1);
   termpty_kitty_kbd_set(&ty, 4, 2);
   assert(termpty_kitty_kbd_flags_get(&ty) == 7);
   termpty_kitty_kbd_set(&ty, 1, 3);
   assert(termpty_kitty_kbd_flags_get(&ty) == 6);
   /* modes outside 1..3 are ignored */
   termpty_kitty_kbd_set(&ty, 1, 0);
   termpty_kitty_kbd_set(&ty, 1, 4);
   assert(termpty_kitty_kbd_flags_get(&ty) == 6);

   /* over-pop clamps to an empty stack */
   termpty_kitty_kbd_push(&ty, 1);
   termpty_kitty_kbd_push(&ty, 1);
   assert(ty.kitty_kbd[0].depth == 3);
   termpty_kitty_kbd_pop(&ty, 200);
   assert(ty.kitty_kbd[0].depth == 0);

   /* one stack per screen */
   ty.altbuf = 1;
   assert(termpty_kitty_kbd_flags_get(&ty) == 0);
   termpty_kitty_kbd_push(&ty, 2);
   ty.altbuf = 0;
   assert(termpty_kitty_kbd_flags_get(&ty) == 0);
   ty.altbuf = 1;
   assert(termpty_kitty_kbd_flags_get(&ty) == 2);

   /* RIS and DECSTR clear both screens */
   termpty_soft_reset_state(&ty);
   assert(ty.kitty_kbd[0].depth == 0);
   assert(ty.kitty_kbd[1].depth == 0);

   /* the index follows altbuf through a screen switch; the soft reset
    * above did not leave the alt screen, so switch back first */
   _ty_feed(&ty, "\033[?1049l");
   _ty_feed(&ty, "\033[>1u");
   _ty_feed(&ty, "\033[?1049h");
   assert(ty.altbuf == 1);
   assert(termpty_kitty_kbd_flags_get(&ty) == 0);
   _ty_feed(&ty, "\033[?1049l");
   assert(termpty_kitty_kbd_flags_get(&ty) == 1);

   /* a resize does not touch the stacks, on either screen */
   _ty_feed(&ty, "\033[?1049h");
   _ty_feed(&ty, "\033[>1u");
   assert(termpty_kitty_kbd_flags_get(&ty) == 1);
   termpty_resize(&ty, 100, 30);
   assert(termpty_kitty_kbd_flags_get(&ty) == 1);
   _ty_feed(&ty, "\033[?1049l");
   assert(termpty_kitty_kbd_flags_get(&ty) == 1);

   _ty_test_shutdown(&ty);
   return 0;
}

/* VS16-aware emoji width (retro-widen)
 *
 * emoji_dbl_width makes _termpty_is_wide() report double-width for a
 * superset of codepoints that includes text-presentation symbols such as
 * U+2733 (East_Asian_Width = Narrow), which wcwidth-based apps (tmux,
 * readline, ...) count as single-width. Per Unicode TR51 / kitty / foot /
 * wezterm, such a codepoint is only double-width when immediately
 * followed by U+FE0F (VARIATION SELECTOR-16); genuinely wide codepoints
 * (the base table, e.g. U+1100..115F, U+1F600) are unaffected either way.
 *
 * The base character is always written narrow first and retro-widened in
 * place if/when U+FE0F arrives (see termpty_text_append()): a codepoint +
 * VS16 pair can straddle two termpty_text_append() calls, or even two
 * termpty_handle_buf() reads, so lookahead is not sufficient. */

#define CP_STAR    0x2733  /* EIGHT SPOKED ASTERISK: emoji-table-only */
#define CP_VS16    0xfe0f  /* VARIATION SELECTOR-16 */
#define CP_GRINNING 0x1f600 /* GRINNING FACE: base (genuinely wide) table */

/* Shared setup: a fresh 80x24 Termpty with emoji_dbl_width forced on. */
static void
_ty_vs16_test_init(Termpty *ty)
{
   _ty_test_init(ty, 80, 24);
   ty->config->emoji_dbl_width = EINA_TRUE;
}

/* Test: the actual regression.  80x24, identifiable content on row 1,
 * cursor forced to row 24, then a full 80-column "status line" containing
 * one bare U+2733 -- as tmux would draw an 80-col status bar.  With the
 * bug, wcwidth-based tmux believes this is 80 columns wide, but
 * emoji_dbl_width made terminology see it as 81 columns, so the 80th
 * character forces the deferred autowrap and the screen scrolls one line,
 * pushing row 1 into the backlog. */
int
tytest_vs16_regression_no_scroll(void)
{
   Termpty ty;
   Eina_Unicode line[80];
   int i;

   _ty_vs16_test_init(&ty);

   /* Identifiable content on row 1. */
   _ty_feed(&ty, "TOP-ROW-MARKER");

   /* Force cursor to row 24 (0-indexed row 23), column 1. */
   _ty_feed(&ty, "\x1b[24d\r");
   assert(ty.cursor_state.cy == 23);
   assert(ty.cursor_state.cx == 0);

   /* Exactly 80 characters, one of them (mid-line) a bare U+2733. */
   for (i = 0; i < 80; i++)
     line[i] = (i == 40) ? CP_STAR : 'x';
   _ty_feed_uni(&ty, line, 80);

   /* No scroll: nothing pushed to the backlog. */
   assert(ty.backpos == 0);

   /* Row 1 content is still on screen. */
   assert(_ty_cell_cp(&ty, 0, 0) == 'T');
   assert(_ty_cell_cp(&ty, 1, 0) == 'O');
   assert(_ty_cell_cp(&ty, 2, 0) == 'P');

   /* The status text occupies row 24 (index 23) columns 1..80 exactly:
    * cursor did not overflow past the last column via a spurious wide
    * cell, and there is exactly one 'x' immediately either side of the
    * (narrow) asterisk. */
   assert(_ty_cell_cp(&ty, 39, 23) == 'x');
   assert(_ty_cell_cp(&ty, 40, 23) == CP_STAR);
   assert(_ty_cell_cp(&ty, 41, 23) == 'x');
   assert(_ty_cell_cp(&ty, 79, 23) == 'x');

   /* Cursor at 1;1 after CUP. */
   _ty_feed(&ty, "\x1b[1;1H");
   assert(ty.cursor_state.cx == 0);
   assert(ty.cursor_state.cy == 0);

   _ty_test_shutdown(&ty);
   return 0;
}

/* Test: bare U+2733 (no VS16) -> width 1, cursor advances by 1. */
int
tytest_vs16_bare_narrow(void)
{
   Termpty ty;
   Eina_Unicode cp = CP_STAR;

   _ty_vs16_test_init(&ty);

   _ty_feed_uni(&ty, &cp, 1);

   assert(_ty_cell_cp(&ty, 0, 0) == CP_STAR);
   assert(ty.cursor_state.cx == 1);
   assert(_ty_cell_dblwidth(&ty, 0, 0) == 0);

   _ty_test_shutdown(&ty);
   return 0;
}

/* Test: U+2733 + U+FE0F in one termpty_text_append() (one
 * termpty_handle_buf() call) -> width 2, cursor advances by 2, partner
 * cell has codepoint 0 and dblwidth set on the base cell. */
int
tytest_vs16_widens_one_call(void)
{
   Termpty ty;
   Eina_Unicode cps[2] = { CP_STAR, CP_VS16 };

   _ty_vs16_test_init(&ty);

   _ty_feed_uni(&ty, cps, 2);

   assert(ty.cursor_state.cx == 2);
   assert(_ty_cell_cp(&ty, 0, 0) == CP_STAR);
   assert(_ty_cell_dblwidth(&ty, 0, 0) == 1);
   assert(_ty_cell_cp(&ty, 1, 0) == 0);

   _ty_test_shutdown(&ty);
   return 0;
}

/* Test: same as above, but the base character and U+FE0F are fed via two
 * separate termpty_text_append()/termpty_handle_buf() calls -- the case
 * lookahead inside termpty_text_append() would miss, since a read can end
 * exactly between the emoji and its VS16. */
int
tytest_vs16_widens_split_calls(void)
{
   Termpty ty;
   Eina_Unicode star = CP_STAR;
   Eina_Unicode vs16 = CP_VS16;

   _ty_vs16_test_init(&ty);

   _ty_feed_uni(&ty, &star, 1);
   assert(ty.cursor_state.cx == 1); /* still narrow until VS16 arrives */

   _ty_feed_uni(&ty, &vs16, 1);

   assert(ty.cursor_state.cx == 2);
   assert(_ty_cell_cp(&ty, 0, 0) == CP_STAR);
   assert(_ty_cell_dblwidth(&ty, 0, 0) == 1);
   assert(_ty_cell_cp(&ty, 1, 0) == 0);

   _ty_test_shutdown(&ty);
   return 0;
}

/* Test: U+FE0F arrives with no room to widen (base U+2733 was written
 * into the very last column, so wrapnext is now pending) -> stays narrow,
 * no wrap, no scroll: a mere presentation selector must never itself
 * trigger the deferred autowrap. */
int
tytest_vs16_no_room_no_wrap(void)
{
   Termpty ty;
   Eina_Unicode fill[80];
   Eina_Unicode vs16 = CP_VS16;
   int i;

   _ty_vs16_test_init(&ty);

   /* Fill the line so the last codepoint (the asterisk) lands in the last
    * column, setting wrapnext. */
   for (i = 0; i < 80; i++)
     fill[i] = (i == 79) ? CP_STAR : 'x';
   _ty_feed_uni(&ty, fill, 80);

   assert(ty.cursor_state.wrapnext == 1);
   assert(ty.cursor_state.cx == 79);
   assert(ty.backpos == 0);

   _ty_feed_uni(&ty, &vs16, 1);

   /* Still narrow, still pending wrap at the same position, no scroll. */
   assert(_ty_cell_cp(&ty, 79, 0) == CP_STAR);
   assert(_ty_cell_dblwidth(&ty, 79, 0) == 0);
   assert(ty.cursor_state.wrapnext == 1);
   assert(ty.cursor_state.cx == 79);
   assert(ty.backpos == 0);

   _ty_test_shutdown(&ty);
   return 0;
}

/* Test: U+1F600 (base table, genuinely wide) -> width 2 with and without
 * VS16, unchanged behaviour. */
int
tytest_vs16_base_table_unaffected(void)
{
   Termpty ty;
   Eina_Unicode cp = CP_GRINNING;
   Eina_Unicode pair[2] = { CP_GRINNING, CP_VS16 };

   _ty_vs16_test_init(&ty);

   _ty_feed_uni(&ty, &cp, 1);
   assert(_ty_cell_cp(&ty, 0, 0) == CP_GRINNING);
   assert(_ty_cell_dblwidth(&ty, 0, 0) == 1);
   assert(ty.cursor_state.cx == 2);

   _ty_test_shutdown(&ty);

   _ty_vs16_test_init(&ty);

   _ty_feed_uni(&ty, pair, 2);
   assert(_ty_cell_cp(&ty, 0, 0) == CP_GRINNING);
   assert(_ty_cell_dblwidth(&ty, 0, 0) == 1);
   /* VS16 folded away (skipped), no extra column consumed. */
   assert(ty.cursor_state.cx == 2);

   _ty_test_shutdown(&ty);
   return 0;
}

/* Test: U+FE0F arriving after a cursor move (the recorded write position
 * is now invalid) -> no widening, no corruption. */
int
tytest_vs16_guard_invalidated_by_cursor_move(void)
{
   Termpty ty;
   Eina_Unicode star = CP_STAR;
   Eina_Unicode vs16 = CP_VS16;

   _ty_vs16_test_init(&ty);

   _ty_feed_uni(&ty, &star, 1);
   assert(ty.cursor_state.cx == 1);

   /* Move the cursor to an unrelated position: the recorded write
    * position (0,0) no longer matches (cx-1, cy), so the guard must
    * refuse to widen wherever the cursor now is. (Landing back at
    * exactly the recorded position is a different, accepted case: see
    * tytest_vs16_widens_split_calls-style tests -- content still
    * matches, so widening there is correct.) */
   _ty_feed(&ty, "\x1b[3;6H");
   assert(ty.cursor_state.cx == 5);
   assert(ty.cursor_state.cy == 2);

   _ty_feed_uni(&ty, &vs16, 1);

   assert(_ty_cell_cp(&ty, 0, 0) == CP_STAR);
   assert(_ty_cell_dblwidth(&ty, 0, 0) == 0); /* not widened: guard was invalid */
   assert(_ty_cell_dblwidth(&ty, 4, 2) == 0); /* nor was the unrelated cell */
   assert(ty.cursor_state.cx == 5);  /* VS16 consumed no column */
   assert(ty.cursor_state.cy == 2);

   _ty_test_shutdown(&ty);
   return 0;
}

/* Test: cjk_ambiguous_wide on -- same VS16 gating, but via the ambiguous
 * tables (_termpty_is_ambigous_wide()) instead of the plain ones. */
int
tytest_vs16_cjk_ambiguous_wide(void)
{
   Termpty ty;
   Eina_Unicode cps[2] = { CP_STAR, CP_VS16 };

   _ty_vs16_test_init(&ty);
   ty.termstate.cjk_ambiguous_wide = 1;

   _ty_feed_uni(&ty, cps, 2);

   assert(_ty_cell_cp(&ty, 0, 0) == CP_STAR);
   assert(_ty_cell_dblwidth(&ty, 0, 0) == 1);
   assert(_ty_cell_cp(&ty, 1, 0) == 0);
   assert(ty.cursor_state.cx == 2);

   _ty_test_shutdown(&ty);
   return 0;
}

/* --- Regression tests for review findings 1 & 2: DECSTBM, DECSLRM, DECOM
 * and HT reposition the cursor without going through any of the sites
 * that clear cursor_state.wrapnext, so a flag-based "is the previous
 * write still valid" guard living on Term_Cursor would stay stale across
 * them. Each test below writes a "decoy" emoji-table-only codepoint at
 * some position, performs an unrelated real write elsewhere (so the
 * decoy is *not* the actual last write), then uses the operation under
 * test to reposition the cursor so that it lands exactly one column past
 * the decoy -- purely by coincidence, not because the decoy was the last
 * thing written. A correct implementation must not widen the decoy: the
 * recorded write position (vs16_base_x/y) only matches the real last
 * write, which is elsewhere. */

/* Test: HT (tab) forward lands the cursor right after an old, unrelated
 * emoji-table-only cell -> no widening of that unrelated cell. */
int
tytest_vs16_guard_invalidated_by_ht(void)
{
   Termpty ty;
   Eina_Unicode vs16 = CP_VS16;
   Eina_Unicode star = CP_STAR;

   _ty_vs16_test_init(&ty);

   /* Decoy: a star at column 7 (the coming HT will tab to column 8). */
   _ty_feed(&ty, "\x1b[1;8H");
   _ty_feed_uni(&ty, &star, 1);
   assert(ty.cursor_state.cx == 8);
   assert(_ty_cell_cp(&ty, 7, 0) == CP_STAR);

   /* The real last write: back to column 0, another star (so the guard
    * legitimately has something valid recorded, just not at column 7). */
   _ty_feed(&ty, "\x1b[1;1H");
   _ty_feed_uni(&ty, &star, 1);
   assert(ty.cursor_state.cx == 1);

   /* HT tabs forward from column 1 to the next default tab stop, column 8
    * -- exactly one past the column-7 decoy. */
   _ty_feed(&ty, "\t");
   assert(ty.cursor_state.cx == 8);
   assert(ty.cursor_state.cy == 0);

   _ty_feed_uni(&ty, &vs16, 1);

   /* The decoy at column 7 must not have been widened. */
   assert(_ty_cell_dblwidth(&ty, 7, 0) == 0);

   _ty_test_shutdown(&ty);
   return 0;
}

/* Test: DECOM (origin mode, "ESC[?6h") repositions the cursor to
 * (left_margin, top_margin) using margins set while origin mode was off
 * -- landing right after an old, unrelated emoji-table-only cell -> no
 * widening. */
int
tytest_vs16_guard_invalidated_by_decom(void)
{
   Termpty ty;
   Eina_Unicode vs16 = CP_VS16;
   Eina_Unicode star = CP_STAR;

   _ty_vs16_test_init(&ty);

   _ty_feed(&ty, "\x1b[?69h");  /* enable DECLRMM */
   /* Set left_margin=8, top_margin=3 while origin mode is off: these
    * moves land at (0,0), harmless, but the margins stick. */
   _ty_feed(&ty, "\x1b[9;80s"); /* DECSLRM: left_margin = 9-1 = 8 */
   _ty_feed(&ty, "\x1b[4;24r"); /* DECSTBM: top_margin = 4-1 = 3 */

   /* Decoy: a star at row 3, column 7. */
   _ty_feed(&ty, "\x1b[4;8H");
   _ty_feed_uni(&ty, &star, 1);
   assert(ty.cursor_state.cy == 3);
   assert(ty.cursor_state.cx == 8);
   assert(_ty_cell_cp(&ty, 7, 3) == CP_STAR);

   /* Real last write, well away from the decoy. */
   _ty_feed(&ty, "\x1b[11;31H");
   _ty_feed_uni(&ty, &star, 1);

   /* Enabling DECOM moves the cursor to (left_margin, top_margin) =
    * (8, 3) -- exactly one column past the decoy, same row. */
   _ty_feed(&ty, "\x1b[?6h");
   assert(ty.cursor_state.cy == 3);
   assert(ty.cursor_state.cx == 8);

   _ty_feed_uni(&ty, &vs16, 1);

   assert(_ty_cell_dblwidth(&ty, 7, 3) == 0);

   _ty_test_shutdown(&ty);
   return 0;
}

/* Test: DECSTBM ("ESC[r") itself repositions the cursor to
 * (left_margin, top_margin) when origin mode is already on -- landing
 * right after an old, unrelated emoji-table-only cell -> no widening. */
int
tytest_vs16_guard_invalidated_by_decstbm(void)
{
   Termpty ty;
   Eina_Unicode vs16 = CP_VS16;
   Eina_Unicode star = CP_STAR;

   _ty_vs16_test_init(&ty);

   _ty_feed(&ty, "\x1b[?69h"); /* enable DECLRMM */
   _ty_feed(&ty, "\x1b[?6h");  /* enable DECOM: restrict_cursor on, margins still 0 */

   /* Decoy: a star at row 3, column 7 (CUP is still unshifted: margins
    * are 0 at this point, so relative == absolute coordinates). */
   _ty_feed(&ty, "\x1b[4;8H");
   _ty_feed_uni(&ty, &star, 1);
   assert(ty.cursor_state.cy == 3);
   assert(ty.cursor_state.cx == 8);
   assert(_ty_cell_cp(&ty, 7, 3) == CP_STAR);

   /* Set left_margin = 8 now (after the decoy was placed, so the decoy's
    * CUP was not shifted by it). This also bounces the cursor to
    * (8, top_margin) harmlessly. */
   _ty_feed(&ty, "\x1b[9;80s"); /* DECSLRM: left_margin = 9-1 = 8 */

   /* Real last write, well away from the decoy: relative cursor motion
    * (CUD/CUF) is unaffected by margins, unlike absolute CUP. */
   _ty_feed(&ty, "\x1b[10B\x1b[20C");
   _ty_feed_uni(&ty, &star, 1);

   /* DECSTBM sets top_margin = 3 and (with origin mode already on)
    * repositions the cursor to (left_margin, top_margin) = (8, 3) --
    * exactly one column past the decoy, same row. */
   _ty_feed(&ty, "\x1b[4;24r");
   assert(ty.cursor_state.cy == 3);
   assert(ty.cursor_state.cx == 8);

   _ty_feed_uni(&ty, &vs16, 1);

   assert(_ty_cell_dblwidth(&ty, 7, 3) == 0);

   _ty_test_shutdown(&ty);
   return 0;
}

/* Test: DECRC ("ESC 8") restores a saved cursor position -- coinciding,
 * by construction, with an old emoji-table-only write that is no longer
 * the real last write -> no widening. This is finding 3: the fields must
 * live on Termpty, not Term_Cursor, or DECRC's wholesale cursor_state
 * assignment would resurrect a stale guard along with the position. */
int
tytest_vs16_guard_invalidated_by_decrc(void)
{
   Termpty ty;
   Eina_Unicode vs16 = CP_VS16;
   Eina_Unicode star = CP_STAR;

   _ty_vs16_test_init(&ty);

   /* Write the decoy immediately before saving, so that (were the guard
    * still on Term_Cursor) it would be captured as "valid" in
    * cursor_save[]. */
   _ty_feed(&ty, "\x1b[1;8H");
   _ty_feed_uni(&ty, &star, 1);
   assert(ty.cursor_state.cx == 8);
   _ty_feed(&ty, "\x1b" "7"); /* DECSC: save cursor at (8, 0) */

   /* Intervening output: a real write elsewhere. */
   _ty_feed(&ty, "\x1b[11;31H");
   _ty_feed_uni(&ty, &star, 1);

   /* DECRC restores the saved cursor: back to (8, 0), one past the
    * decoy. */
   _ty_feed(&ty, "\x1b" "8");
   assert(ty.cursor_state.cx == 8);
   assert(ty.cursor_state.cy == 0);

   _ty_feed_uni(&ty, &vs16, 1);

   assert(_ty_cell_dblwidth(&ty, 7, 0) == 0);

   _ty_test_shutdown(&ty);
   return 0;
}

#undef CP_STAR
#undef CP_VS16
#undef CP_GRINNING

/* OSC 52 queries honour selection_escapes_read; "clip\n" is Y2xpcAo= */
int
tytest_osc52_read_gate(void)
{
   Termpty ty;

   _ty_test_init(&ty, 80, 24);
   _ty_feed(&ty, "\x1b]52;c;Y2xpcAo=\x1b\\");

   ty.config->selection_escapes_read = SELECTION_READ_NEVER;
   _ty_feed(&ty, "\x1b]52;c;?\x1b\\");
   _ty_reply_is(&ty, "\x1b]52;c;\x1b\\");
   _ty_feed(&ty, "\x1b]52;qpc;?\x1b\\");
   _ty_reply_is(&ty, "\x1b]52;p;\x1b\\");

   ty.config->selection_escapes_read = SELECTION_READ_ALWAYS;
   _ty_feed(&ty, "\x1b]52;c;?\x1b\\");
   _ty_reply_is(&ty, "\x1b]52;c;Y2xpcAo=\x1b\\");

   /* leave the selection shared by all tests empty */
   _ty_feed(&ty, "\x1b]52;c;\x1b\\");

   /* writes honour selection_escapes_write; reads do not care about it */
   ty.config->selection_escapes_write = EINA_FALSE;
   _ty_feed(&ty, "\x1b]52;c;Y2xpcAo=\x1b\\");
   _ty_feed(&ty, "\x1b]52;c;?\x1b\\");
   _ty_reply_is(&ty, "\x1b]52;c;\x1b\\");
   ty.config->selection_escapes_write = EINA_TRUE;

   _ty_test_shutdown(&ty);
   return 0;
}

/* An OSC 52 set over TERMPTY_OSC52_LONG_MAX is discarded whole */
int
tytest_osc52_long_max(void)
{
   Termpty ty;
   Eina_Unicode chunk[4096];
   size_t sent;
   int i;

   _ty_test_init(&ty, 80, 24);
   ty.config->selection_escapes_read = SELECTION_READ_ALWAYS;
   _ty_feed(&ty, "\x1b]52;c;Y2xpcAo=\x1b\\");

   for (i = 0; i < 4096; i++)
     chunk[i] = 'A';
   _ty_feed(&ty, "\x1b]52;c;");
   for (sent = 0; sent <= TERMPTY_OSC52_LONG_MAX; sent += 4096)
     termpty_handle_buf(&ty, chunk, 4096);
   assert(ty.osc_skip && !ty.osc52_long.data);
   _ty_feed(&ty, "\x1b\\");
   assert(!ty.osc_skip);
   assert(ty.cursor_state.cx == 0 && ty.cursor_state.cy == 0);
   _ty_feed(&ty, "\x1b]52;c;?\x1b\\");
   _ty_reply_is(&ty, "\x1b]52;c;Y2xpcAo=\x1b\\");

   /* leave the selection shared by all tests empty */
   _ty_feed(&ty, "\x1b]52;c;\x1b\\");
   _ty_test_shutdown(&ty);
   return 0;
}

/* In "ask" mode the reply waits for termpty_selection_read_answer() */
int
tytest_osc52_read_ask(void)
{
   Termpty ty;

   _ty_test_init(&ty, 80, 24);
   assert(ty.config->selection_escapes_read == SELECTION_READ_ASK);
   _ty_feed(&ty, "\x1b]52;c;Y2xpcAo=\x1b\\");

   _ty_feed(&ty, "\x1b]52;qpc;?\x1b\\");
   assert(ty.write_buffer.len == 0);
   /* a second query while the first waits is refused at once */
   _ty_feed(&ty, "\x1b]52;c;?\x1b\\");
   _ty_reply_is(&ty, "\x1b]52;c;\x1b\\");
   termpty_selection_read_answer(&ty, TERMPTY_SELECTION_READ_ALLOW);
   _ty_reply_is(&ty, "\x1b]52;c;Y2xpcAo=\x1b\\");
   /* answered once only */
   termpty_selection_read_answer(&ty, TERMPTY_SELECTION_READ_ALLOW);
   assert(ty.write_buffer.len == 0);

   /* "allow" holds for one query */
   _ty_feed(&ty, "\x1b]52;pc;?\x1b\\");
   assert(ty.write_buffer.len == 0);
   termpty_selection_read_answer(&ty, TERMPTY_SELECTION_READ_DENY);
   _ty_reply_is(&ty, "\x1b]52;p;\x1b\\");

   _ty_feed(&ty, "\x1b]52;c;?\x1b\\");
   termpty_selection_read_answer(&ty,
                                 TERMPTY_SELECTION_READ_ALLOW_UNTIL_CLOSED);
   _ty_reply_is(&ty, "\x1b]52;c;Y2xpcAo=\x1b\\");
   _ty_feed(&ty, "\x1b]52;c;?\x1b\\");
   _ty_reply_is(&ty, "\x1b]52;c;Y2xpcAo=\x1b\\");

   /* "never" still wins over an earlier "allow until closed" */
   ty.config->selection_escapes_read = SELECTION_READ_NEVER;
   _ty_feed(&ty, "\x1b]52;c;?\x1b\\");
   _ty_reply_is(&ty, "\x1b]52;c;\x1b\\");

   /* leave the selection shared by all tests empty */
   _ty_feed(&ty, "\x1b]52;c;\x1b\\");
   _ty_test_shutdown(&ty);
   return 0;
}

/* An ESC } over TERMPTY_TY_ESCAPE_MAX is discarded, not buffered to its NUL */
int
tytest_ty_escape_max(void)
{
   Termpty ty;
   Eina_Unicode chunk[4096];
   const Eina_Unicode end[] = { 0x0, 'B' };
   size_t sent;
   int i;

   _ty_test_init(&ty, 80, 24);
   for (i = 0; i < 4096; i++)
     chunk[i] = 'A';

   /* as long as a tysend data packet: still waiting for its NUL */
   _ty_feed(&ty, "\x1b}x");
   for (sent = 0; sent < 2 * 37268; sent += 4096)
     termpty_handle_buf(&ty, chunk, 4096);
   assert(!ty.ty_escape_skip && ty.buflen == 3 + sent);

   for (; sent <= TERMPTY_TY_ESCAPE_MAX; sent += 4096)
     termpty_handle_buf(&ty, chunk, 4096);
   assert(ty.ty_escape_skip && ty.buflen == 0);
   termpty_handle_buf(&ty, end, 2);
   assert(!ty.ty_escape_skip);
   assert(ty.cursor_state.cx == 1 && ty.cursor_state.cy == 0);

   _ty_test_shutdown(&ty);
   return 0;
}

int
tytest_termatt_layout(void)
{
   Termcell cell;

   assert(sizeof(Termatt) == 12);
   assert(sizeof(Termcell) == 16);

   /* termpty_reset_att() clears the RGB flags along with the rest of the
    * colours: resetting from an RGB state must land on the all-zero
    * attributes, which termpty_cells_clear() relies on to memset() whole
    * rows. */
   memset(&cell, 0, sizeof(cell));
   cell.att.fg = 0x123456;
   cell.att.fgrgb = 1;
   cell.att.bg = 0x654321;
   cell.att.bgrgb = 1;
   termpty_reset_att(&cell.att);
   {
      static const Termcell zero_cell = { 0 };

      assert(memcmp(&cell, &zero_cell, sizeof(cell)) == 0);
   }

   return 0;
}

int
tytest_cell_is_empty_rgb(void)
{
   Termcell cell;

   memset(&cell, 0, sizeof(cell));
   assert(_termpty_cell_is_empty(&cell));

   /* RGB black is numerically COL_DEF but is a colour, not the absence of
    * one: a cell holding it is not to be trimmed as blank. */
   cell.att.bgrgb = 1;
   assert(!_termpty_cell_is_empty(&cell));

   /* An RGB foreground whose value happens to equal COL_INVIS (9) must not
    * read as an invisible foreground. */
   memset(&cell, 0, sizeof(cell));
   cell.codepoint = 'X';
   cell.att.fgrgb = 1;
   cell.att.fg = COL_INVIS;
   assert(!_termpty_cell_is_empty(&cell));

   return 0;
}

/* Render an RGB cell and check what reached the textgrid: the truecolour
 * row must carry the exact RGB, not the 8-bit palette index the cell also
 * holds. Catches the render writing its normalised index (black) into the
 * truecolour entry. Only built when EFL has the truecolour API: without it
 * the render path never touches a truecolour row. */
#if defined(BINARY_TYTEST) && defined(HAVE_TEXTGRID_RGB)
int
tytest_truecolor_render(void)
{
   Termpty *ty = tytest_termpty_get();
   Evas_Textgrid_Cell *tc;
   Evas_Textgrid_Truecolor *tr;
   Termio *sd;
   int preedit_x = 0, preedit_y = 0;

   /* The render path reads sd->config, which only the harness init sets;
    * unit tests otherwise return before it runs. */
   eina_init();
   ecore_init();
   tytest_common_init();
   tytest_termio_resize(ty->w, ty->h);

   _ty_feed(ty, "\033[2J\033[H"
                "\033[38;2;250;179;20mY\033[48;2;56;142;245mB\033[m"
                "\033[31mp\033[m");
   sd = termio_get_from_obj(ty->obj);
   termio_internal_render(sd, 0, 0, &preedit_x, &preedit_y);

   tc = tytest_textgrid_cellrow_get(NULL, 0);
   tr = tytest_textgrid_truecolor_cellrow_get(NULL, 0);

   /* The RGB foreground: exact value in the truecolour row, a defined
    * palette index in the cell. */
   assert(tc[0].fg_truecolor == 1);
   assert(tr[0].fg.r == 250 && tr[0].fg.g == 179 && tr[0].fg.b == 20);
   assert(tr[0].fg.a == 0xff);
   assert(tc[0].fg == COL_DEF && tc[0].fg_extended == 0);

   /* The RGB background: likewise, opaque. The foreground stays RGB too:
    * 48;2 does not disturb the fg set before it. */
   assert(tc[1].bg_truecolor == 1);
   assert(tc[1].fg_truecolor == 1);
   assert(tr[1].bg.r == 56 && tr[1].bg.g == 142 && tr[1].bg.b == 245);
   assert(tr[1].bg.a == 0xff);
   assert(tr[1].fg.r == 250 && tr[1].fg.g == 179 && tr[1].fg.b == 20);

   /* The palette cell next to it: no truecolour. */
   assert(tc[2].fg_truecolor == 0);
   assert(tc[2].fg == COL_RED);

   /* Repaint with the palette colour: the truecolour flag must clear. */
   _ty_feed(ty, "\033[H\033[31mX\033[m");
   termio_internal_render(sd, 0, 0, &preedit_x, &preedit_y);
   assert(tc[0].fg_truecolor == 0);
   assert(tc[0].fg == COL_RED);

   tytest_common_shutdown();
   return 0;
}
#endif

/* A media block left untouched must not dirty its cells on every render:
 * the textgrid and the image above it would be redrawn on each keystroke. */
#if defined(BINARY_TYTEST)
int
tytest_block_render_idle(void)
{
   Termpty *ty = tytest_termpty_get();
   Termblock *blk;
   Termio *sd;
   int preedit_x = 0, preedit_y = 0;

   eina_init();
   ecore_init();
   tytest_common_init();
   tytest_termio_resize(ty->w, ty->h);
   sd = termio_get_from_obj(ty->obj);

   blk = termpty_block_new(ty, 2, 1, "/img.png", NULL);
   assert(blk);
   termpty_block_insert(ty, '#', blk);
   ty->block.on = EINA_TRUE;
   _ty_feed(ty, "\033[2J\033[H##");
   ty->block.on = EINA_FALSE;

   termio_internal_render(sd, 0, 0, &preedit_x, &preedit_y);
   assert(tytest_textgrid_updated_cells_take() >= 2);

   termio_internal_render(sd, 0, 0, &preedit_x, &preedit_y);
   assert(tytest_textgrid_updated_cells_take() == 0);

   tytest_common_shutdown();
   return 0;
}

/* Each in-row shift moves a one-cell block along its row: its cell must
 * take the new reference before dropping the old one, or the block is
 * freed while still on screen. */
int
tytest_block_row_shifts(void)
{
   static const char *shifts[] = {
      "\033[1;1H\033[4h \033[4l", /* IRM */
      "\033[1;1H\033[@",          /* ICH */
      "\033[1;1H\033[P",          /* DCH */
      "\033[1;1H\033['}",         /* DECIC */
      "\033[1;1H\033['~",         /* DECDC */
      "\033[1;1H\0336",           /* DECBI */
      "\033[1;80H\0339",          /* DECFI */
   };
   Termpty *ty = tytest_termpty_get();
   unsigned int i;

   eina_init();
   ecore_init();
   for (i = 0; i < EINA_C_ARRAY_LENGTH(shifts); i++)
     {
        Termblock *blk;
        int id;

        tytest_common_init();
        blk = termpty_block_new(ty, 1, 1, "/img.png", NULL);
        assert(blk);
        id = blk->id;
        termpty_block_insert(ty, '#', blk);
        ty->block.on = EINA_TRUE;
        _ty_feed(ty, "\033[2J\033[1;3H#");
        ty->block.on = EINA_FALSE;
        assert(termpty_block_get(ty, id) == blk);
        assert(blk->refs == 1);

        _ty_feed(ty, shifts[i]);
        assert(termpty_block_get(ty, id) == blk);
        assert(blk->refs == 1);
        tytest_common_shutdown();
     }
   return 0;
}

/* A one-cell block on row 5, scrolled by several lines in a region: it
 * keeps its one reference while on screen, and is freed once off it. */
int
tytest_block_region_scrolls(void)
{
   static const struct {
      const char *seq;
      Eina_Bool kept;
   } scrolls[] = {
      { "\033[2;10r\033[3S", EINA_TRUE },             /* SU */
      { "\033[2;10r\033[3T", EINA_TRUE },             /* SD */
      { "\033[2;10r\033[3;1H\033[2M", EINA_TRUE },    /* DL */
      { "\033[2;10r\033[3;1H\033[4L", EINA_TRUE },    /* IL */
      { "\033[?69h\033[2;40s\033[2;10r\033[3S", EINA_TRUE },
      { "\033[2;10r\033[7S", EINA_FALSE },
      { "\033[2;10r\033[6T", EINA_FALSE },
      { "\033[2;10r\033[5;1H\033[9M", EINA_FALSE },
   };
   Termpty *ty = tytest_termpty_get();
   unsigned int i;

   eina_init();
   ecore_init();
   for (i = 0; i < EINA_C_ARRAY_LENGTH(scrolls); i++)
     {
        Termblock *blk;
        int id;

        tytest_common_init();
        blk = termpty_block_new(ty, 1, 1, "/img.png", NULL);
        assert(blk);
        id = blk->id;
        termpty_block_insert(ty, '#', blk);
        ty->block.on = EINA_TRUE;
        _ty_feed(ty, "\033[2J\033[5;3H#");
        ty->block.on = EINA_FALSE;
        assert(termpty_block_get(ty, id) == blk);
        assert(blk->refs == 1);

        _ty_feed(ty, scrolls[i].seq);
        if (scrolls[i].kept)
          {
             assert(termpty_block_get(ty, id) == blk);
             assert(blk->refs == 1);
          }
        else
          assert(termpty_block_get(ty, id) == NULL);
        tytest_common_shutdown();
     }
   return 0;
}
#endif

#if defined(BINARY_TYTEST)
#if defined(__linux__)
static void
_ty_log_count(const Eina_Log_Domain *d EINA_UNUSED,
              Eina_Log_Level level EINA_UNUSED,
              const char *file EINA_UNUSED, const char *fnc EINA_UNUSED,
              int line EINA_UNUSED, const char *fmt EINA_UNUSED,
              void *data, va_list args EINA_UNUSED)
{
   int *count = data;

   (*count)++;
}
#endif

/* A read error on the pty takes its handler off the main loop without
 * making ecore rebuild the loop, which it logs as a warning. */
int
tytest_termpty_read_error(void)
{
#if defined(__linux__)
   Termpty ty;
   int slave, ecore_level, warnings = 0;

   ecore_init();
   memset(&ty, 0, sizeof(ty));
   ty.pid = -1;
   ty.fd = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC);
   assert(ty.fd >= 0);
   assert(grantpt(ty.fd) == 0);
   assert(unlockpt(ty.fd) == 0);
   slave = open(ptsname(ty.fd), O_RDWR | O_NOCTTY | O_CLOEXEC);
   assert(slave >= 0);
   /* with no slave left open, Linux fails reads on the master with EIO */
   close(slave);
   ty.hand_fd = ecore_main_fd_handler_add(ty.fd, ECORE_FD_READ, _cb_fd, &ty,
                                          NULL, NULL);
   assert(ty.hand_fd);

   ecore_level = eina_log_domain_level_get("ecore");
   eina_log_domain_level_set("ecore", EINA_LOG_LEVEL_WARN);
   eina_log_print_cb_set(_ty_log_count, &warnings);
   assert(_handle_read(&ty, EINA_FALSE) == ECORE_CALLBACK_CANCEL);
   eina_log_print_cb_set(eina_log_print_cb_stderr, NULL);
   eina_log_domain_level_set("ecore", ecore_level);

   assert(!ty.hand_fd);
   assert(ty.fd == -1);
   assert(warnings == 0);
   ecore_shutdown();
#endif
   return 0;
}
#endif

#if defined(BINARY_TYTEST)
/* Each OSC 8 frees the string it decodes, valid or not: run under ASan,
 * a leak fails the test. */
int
tytest_osc8_no_leak(void)
{
   const Termcell *cells;
   ssize_t w = 0;
   uint16_t link_id;
   Termpty ty;

   _ty_test_init(&ty, 10, 3);
   _ty_feed(&ty, "\033]8;id=a;http://a\033\\x\033]8;;\033\\");
   cells = termpty_cellrow_get(&ty, 0, &w);
   link_id = cells[0].att.link_id;
   assert(link_id && ty.hl.links[link_id].url &&
          !strcmp(ty.hl.links[link_id].url, "http://a"));
   /* parameters with no ';' before the URI */
   _ty_feed(&ty, "\033]8;id=b\033\\");
   _ty_feed(&ty, "\033]8;;\033\\");

   _ty_test_shutdown(&ty);
   free(ty.hl.links);
   return 0;
}
#endif

#if defined(BINARY_TYTEST)
/* A reset drops the link table once no cell holds a link, so that a
 * terminal that showed one takes the paths without link counting again; a
 * link shown later gets a new table. */
int
tytest_links_reset(void)
{
   const Termcell *cells;
   const Term_Link *link;
   Termpty ty;
   ssize_t w = 0;
   uint32_t i;

   _ty_test_init(&ty, 10, 3);
   _ty_feed(&ty, "\033]8;;http://a\033\\link\033]8;;\033\\\r\n"
            "1\r\n2\r\n3\r\n");
   /* the link is in the scrollback too */
   assert(termpty_backlog_length(&ty) >= 1);
   assert(ty.hl.size != 0);

   _ty_feed(&ty, "\033c");
   assert(ty.hl.size == 0);
   assert(!ty.hl.links);
   assert(!term_link_get(&ty, 1));

   _ty_feed(&ty, "\033]8;;http://b\033\\x\033]8;;\033\\");
   cells = termpty_cellrow_get(&ty, 0, &w);
   link = term_link_get(&ty, cells[0].att.link_id);
   assert(link && link->url && !strcmp(link->url, "http://b"));

   _ty_feed(&ty, "\033c");
   assert(!ty.hl.links);

   /* a link opened and not closed yet holds no cell, and goes with RIS */
   _ty_feed(&ty, "\033]8;;http://d\033\\");
   _ty_feed(&ty, "\033c");
   assert(!ty.hl.links);

   /* a link the other screen still shows keeps the table */
   _ty_feed(&ty, "\033]8;;http://c\033\\y\033]8;;\033\\");
   _ty_feed(&ty, "\033[?1049h");
   _ty_feed(&ty, "\033c");
   assert(ty.hl.links && ty.hl.size);
   link = NULL;
   for (i = 1; i < ty.hl.size && !link; i++)
     {
        if (ty.hl.links[i].url && !strcmp(ty.hl.links[i].url, "http://c"))
          link = &ty.hl.links[i];
     }
   assert(link && link->refcount == 1);
   _ty_test_shutdown(&ty);
   free(ty.hl.links);
   return 0;
}
#endif

#if defined(BINARY_TYTEST)
/* A resize that pulls a wrapped line back from the backlog keeps a
 * hyperlink only that backlog entry referenced: the entry gives its
 * references back before the rewrap takes them again. */
int
tytest_resize_wrapped_link(void)
{
   Termpty ty;
   const Termcell *cells;
   const Term_Link *link;
   ssize_t w = 0;
   uint16_t link_id;

   _ty_test_init(&ty, 10, 3);
   _ty_feed(&ty, "\033]8;;http://example.com\033\\LLLLLLLLLL"
            "\033]8;;\033\\abcdefghijklmnopqrstuvw");
   assert(termpty_backlog_length(&ty) == 1);
   cells = termpty_cellrow_get(&ty, -1, &w);
   assert(cells && (w == 10) && cells[9].att.autowrapped);
   link_id = cells[0].att.link_id;
   assert(link_id);
   assert(ty.hl.links[link_id].refcount == 10);

   termpty_resize(&ty, 12, 4);
   assert(termpty_backlog_length(&ty) == 0);
   assert(_ty_cell_cp(&ty, 0, 0) == 'L');
   cells = termpty_cellrow_get(&ty, 0, &w);
   assert(cells[0].att.link_id == link_id);
   link = &ty.hl.links[link_id];
   assert(link->refcount == 10);
   assert(link->url && !strcmp(link->url, "http://example.com"));

   _ty_test_shutdown(&ty);
   free(ty.hl.links);
   return 0;
}
#endif

#if defined(BINARY_TYTEST)
/* A resize moves the screen's cells to a new screen: the links they hold
 * keep the count of cells that show them, so that a reset can still free
 * them and drop the link table. */
int
tytest_resize_screen_link_refs(void)
{
   const Termcell *cells;
   Termpty ty;
   ssize_t w = 0;
   uint16_t link_id;

   _ty_test_init(&ty, 10, 3);
   _ty_feed(&ty, "\033]8;;http://example.com\033\\LLLL\033]8;;\033\\");
   cells = termpty_cellrow_get(&ty, 0, &w);
   link_id = cells[0].att.link_id;
   assert(link_id && ty.hl.links[link_id].refcount == 4);

   termpty_resize(&ty, 12, 4);
   assert(ty.hl.links[link_id].refcount == 4);
   termpty_resize(&ty, 8, 3);
   assert(ty.hl.links[link_id].refcount == 4);
   cells = termpty_cellrow_get(&ty, 0, &w);
   assert(cells[0].att.link_id == link_id);

   _ty_feed(&ty, "\033c");
   assert(ty.hl.size == 0 && !ty.hl.links);

   _ty_test_shutdown(&ty);
   return 0;
}
#endif

#if defined(BINARY_TYTEST)
/* A resize moves the screen's cells to a new screen: a block keeps one
 * reference per cell that shows it, and goes once the screen is cleared. */
int
tytest_resize_screen_block_refs(void)
{
   Termblock *blk;
   Termpty ty;
   int id;

   _ty_test_init(&ty, 10, 3);
   blk = termpty_block_new(&ty, 1, 1, "/img.png", NULL);
   assert(blk);
   id = blk->id;
   termpty_block_insert(&ty, '#', blk);
   ty.block.on = EINA_TRUE;
   _ty_feed(&ty, "\033[1;3H#");
   ty.block.on = EINA_FALSE;
   assert(blk->refs == 1);

   termpty_resize(&ty, 12, 4);
   assert(termpty_block_get(&ty, id) == blk && blk->refs == 1);
   termpty_resize(&ty, 8, 3);
   assert(termpty_block_get(&ty, id) == blk && blk->refs == 1);

   _ty_feed(&ty, "\033[2J");
   assert(!termpty_block_get(&ty, id));

   _ty_test_shutdown(&ty);
   eina_hash_free(ty.block.blocks);
   return 0;
}
#endif

#if defined(BINARY_TYTEST)
/* A resize that shrinks the inactive screen drops the cells it cuts off:
 * a link or a block only they showed is freed, a link still shown keeps
 * its count. */
int
tytest_resize_screen2_link_refs(void)
{
   const Termcell *cells;
   Termblock *blk;
   Termpty ty;
   ssize_t w = 0;
   uint16_t kept_id, cut_id;
   int blk_id;

   _ty_test_init(&ty, 10, 3);
   blk = termpty_block_new(&ty, 1, 1, "/img.png", NULL);
   assert(blk);
   blk_id = blk->id;
   termpty_block_insert(&ty, '#', blk);
   _ty_feed(&ty, "\033[?1049h"
            "\033]8;;http://kept\033\\KK\033]8;;\033\\"
            "\033[1;9H\033]8;;http://cut\033\\CC\033]8;;\033\\");
   ty.block.on = EINA_TRUE;
   _ty_feed(&ty, "\033[2;9H#");
   ty.block.on = EINA_FALSE;
   assert(blk->refs == 1);
   cells = termpty_cellrow_get(&ty, 0, &w);
   kept_id = cells[0].att.link_id;
   cut_id = cells[8].att.link_id;
   assert(kept_id && cut_id && (kept_id != cut_id));
   assert(ty.hl.links[cut_id].refcount == 2);

   termpty_resize(&ty, 6, 3);
   assert(ty.hl.links[kept_id].refcount == 2);
   assert(ty.hl.links[kept_id].url);
   assert(ty.hl.links[cut_id].refcount == 0);
   assert(!ty.hl.links[cut_id].url);
   assert(!termpty_block_get(&ty, blk_id));

   _ty_test_shutdown(&ty);
   eina_hash_free(ty.block.blocks);
   free(ty.hl.links);
   return 0;
}
#endif

#if defined(BINARY_TYTEST)
/* A 1x1 block shown at the top left of a new 10x3 terminal. */
static Termblock *
_ty_block_shown(Termpty *ty, int *id)
{
   Termblock *blk;

   _ty_test_init(ty, 10, 3);
   blk = termpty_block_new(ty, 1, 1, "/img.png", NULL);
   assert(blk);
   *id = blk->id;
   termpty_block_insert(ty, '#', blk);
   ty->block.on = EINA_TRUE;
   _ty_feed(ty, "#");
   ty->block.on = EINA_FALSE;
   assert(blk->refs == 1);
   return blk;
}

/* A block that scrolls into the backlog keeps one reference per cell that
 * shows it there: it goes with the backlog row, whether the backlog is
 * cleared or the row's page is dropped by the store, and a wrapped row pulled
 * back on resize does not count it twice. */
int
tytest_backlog_block_refs(void)
{
   const BacklogStoreGeometry *geo;
   Termblock *blk;
   Termpty ty;
   int id, i;

   blk = _ty_block_shown(&ty, &id);
   _ty_feed(&ty, "\r\n\r\n\r\n");
   assert(termpty_backlog_length(&ty) == 1);
   assert(blk->refs == 1);
   termpty_clear_backlog(&ty);
   assert(!termpty_block_get(&ty, id));
   _ty_test_shutdown(&ty);
   eina_hash_free(ty.block.blocks);

   _ty_block_shown(&ty, &id);
   /* the store drops whole pages: the block stays until the first goes */
   geo = backlog_store_geometry(ty.backlog_store);
   for (i = 0; backlog_store_first_id(ty.backlog_store) == 0; i++)
     {
        assert(i < (int)(geo->max_entries + geo->entries_per_page) + 2);
        assert(termpty_block_get(&ty, id));
        _ty_feed(&ty, "\r\n");
     }
   assert(!termpty_block_get(&ty, id));
   _ty_test_shutdown(&ty);
   eina_hash_free(ty.block.blocks);

   blk = _ty_block_shown(&ty, &id);
   _ty_feed(&ty, "LLLLLLLLLabcdefghijklmnopqrstuvw");
   assert(termpty_backlog_length(&ty) == 1);
   assert(blk->refs == 1);
   termpty_resize(&ty, 12, 4);
   assert(termpty_backlog_length(&ty) == 0);
   assert(termpty_block_get(&ty, id) == blk);
   assert(blk->refs == 1);
   _ty_test_shutdown(&ty);
   eina_hash_free(ty.block.blocks);
   return 0;
}

/* Freeing a terminal with a block in its backlog: the backlog gives its
 * block references back after the block table is gone, which must not
 * reach the freed table. Run in a child, as a crash is what fails. */
int
tytest_termpty_free_backlog_block(void)
{
   pid_t pid;
   int status = 0;

   pid = fork();
   assert(pid >= 0);
   if (pid == 0)
     {
        Config *config;
        Termpty *ty;
        int id;

        ty = malloc(sizeof(*ty));
        assert(ty);
        _ty_block_shown(ty, &id);
        _ty_feed(ty, "\r\n\r\n\r\n");
        assert(termpty_backlog_length(ty) == 1);
        config = ty->config;
        termpty_free(ty);
        config_del(config);
        ecore_shutdown();
        eina_shutdown();
        _exit(0);
     }
   assert(waitpid(pid, &status, 0) == pid);
   assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
   return 0;
}
#endif

#if defined(BINARY_TYTEST)
/* BACKLOG_ROW_GET() reads the ring of the pty it is given, whatever the
 * name of that pty and the shape of the row expression. */
int
tytest_backlog_row_get_args(void)
{
   Termsave rows[4];
   Termpty main_pty, other;
   Termpty *ty = &main_pty;
   Termpty *ptys[1] = { &other };
   int y = 1;

   memset(&main_pty, 0, sizeof(main_pty));
   memset(&other, 0, sizeof(other));
   main_pty.back = rows;
   main_pty.backsize = 4;
   main_pty.backpos = 1;
   other.back = rows;
   other.backsize = 4;
   other.backpos = 3;

   assert(BACKLOG_ROW_GET(ty, y + 1) == &rows[2]);
   assert(BACKLOG_ROW_GET(ptys[0], 1) == &rows[1]);
   assert(BACKLOG_ROW_GET(ptys[0], y + 1) == &rows[0]);
   return 0;
}
#endif

static Eina_Bool
_ty_write_hook_capture(void *data, Termpty *ty EINA_UNUSED, const char *input, int len)
{
   struct ty_sb *captured = data;

   ty_sb_add(captured, input, len);
   return EINA_TRUE;
}

/* Test: an entry wider than the screen, as the line a tymux client
 * rebuilds from wire chunks is, is counted by the rows it wraps over by
 * termpty_text_save_top() itself, the way termpty_backlog_length() counts
 * it when it walks the entries. */
int
tytest_backlog_wide_entry_rows(void)
{
   Termpty ty;
   Termcell cells[25];
   int j;

   _ty_test_init(&ty, 10, 5);
   termpty_backlog_size_set(&ty, 20);
   memset(cells, 0, sizeof(cells));
   for (j = 0; j < 25; j++)
     cells[j].codepoint = 'a';

   termpty_text_save_top(&ty, cells, 25);
   assert(termpty_backlog_length(&ty) == 3);

   /* a narrow line after it is one more row */
   termpty_text_save_top(&ty, cells, 4);
   assert(termpty_backlog_length(&ty) == 4);

   /* the walk over the entries gives the same count as the beacon kept */
   ty.backlog_beacon.screen_y = 0;
   ty.backlog_beacon.backlog_y = 0;
   assert(termpty_backlog_length(&ty) == 4);

   _ty_test_shutdown(&ty);
   return 0;
}

/* Test: the row count of a saved entry at the width edges: exactly the
 * screen width, an entry whose last cell is marked autowrapped so the
 * next save expands it, one cell over the width, and an empty line.
 * The mark goes on the store's head cell, where backlog_store_append()'s
 * extend check reads it: the ring only holds what the view read of the
 * store, so marking a ring cell marks nothing the store knows. */
int
tytest_backlog_wide_entry_edges(void)
{
   Termpty ty;
   Termcell cells[11];
   Termcell *newest;
   uint32_t nw, page_id;
   int j;

   _ty_test_init(&ty, 10, 5);
   termpty_backlog_size_set(&ty, 20);
   memset(cells, 0, sizeof(cells));
   for (j = 0; j < 11; j++)
     cells[j].codepoint = 'a';

   /* exactly the screen width: one row, no wrap */
   termpty_text_save_top(&ty, cells, 10);
   assert(termpty_backlog_length(&ty) == 1);
   assert(BACKLOG_ROW_GET(&ty, 1)->w == 10);

   /* a marked last cell makes the next save expand the entry: 10 + 4
    * cells take 2 rows where 10 took 1; the source cells are cleared
    * first so no mark leaks from an earlier save */
   for (j = 0; j < 11; j++)
     cells[j].att.autowrapped = 0;
   newest = backlog_store_newest_get(ty.backlog_store, &nw, &page_id);
   assert(newest && nw == 10);
   newest[nw - 1].att.autowrapped = 1;
   termpty_text_save_top(&ty, cells, 4);
   assert(termpty_backlog_length(&ty) == 2);
   /* the growth may have moved the head's mapping: ask again */
   newest = backlog_store_newest_get(ty.backlog_store, &nw, &page_id);
   assert(newest && nw == 14);
   assert(BACKLOG_ROW_GET(&ty, 1)->w == 14);

   /* one cell over the width: a new entry of 2 rows, the expanded
    * entry's last cell not being marked */
   for (j = 0; j < 11; j++)
     cells[j].att.autowrapped = 0;
   termpty_text_save_top(&ty, cells, 11);
   assert(termpty_backlog_length(&ty) == 4);
   assert(BACKLOG_ROW_GET(&ty, 1)->w == 11);

   /* an empty line is still one row */
   for (j = 0; j < 11; j++)
     cells[j].att.autowrapped = 0;
   termpty_text_save_top(&ty, cells, 0);
   assert(termpty_backlog_length(&ty) == 5);
   assert(BACKLOG_ROW_GET(&ty, 1)->w == 0);

   _ty_test_shutdown(&ty);
   return 0;
}

/* Test: backlog entries pointing at cells termpty does not own count rows the
 * way the store's do, can be repointed, dropped from the old end, are never
 * handed out writeable, and are never freed by termpty. The cells are static:
 * freeing them would be caught by ASan. Rows the screen saves go nowhere: the
 * pty has no store. */
int
tytest_backlog_external(void)
{
   static Termcell cells[40];
   Termpty ty;
   ssize_t w = 0;
   int i;

   _ty_test_init(&ty, 10, 5);
   ty.backlog_external_only = 1;
   termpty_backlog_free(&ty);
   termpty_backlog_size_set(&ty, 8);
   assert(!ty.backlog_store);
   assert(ty.backsize == 8);
   for (i = 0; i < 40; i++)
     cells[i].codepoint = 'a' + (i % 26);

   termpty_backlog_external_push(&ty, cells, 4);
   termpty_backlog_external_push(&ty, cells, 25);
   termpty_backlog_external_push(&ty, cells, 0);
   assert(termpty_backlog_length(&ty) == 1 + 3 + 1);

   /* the beacon is set now: growing a counted entry moves it */
   termpty_backlog_external_set(&ty, 2, cells, 35);
   assert(termpty_backlog_length(&ty) == 6);

   termpty_backlog_external_drop_oldest(&ty, 1);
   assert(termpty_backlog_length(&ty) == 5);

   assert(termpty_cellrow_get_writeable(&ty, -1, &w) == NULL);
   assert(termpty_cellrow_get(&ty, -1, &w) == cells);

   /* moving the cursor over them, the empty newest one included, only
    * reads them */
   termpty_move_cursor(&ty, 0, -1);
   termpty_move_cursor(&ty, 3, -4);
   ty_sb_free(&ty.write_buffer);

   termpty_text_save_top(&ty, cells, 4);
   assert(termpty_backlog_length(&ty) == 5);

   _ty_test_shutdown(&ty);
   return 0;
}

#define TY_LINE_MAX 256

typedef char Ty_Line[TY_LINE_MAX];

/* Each logical line, from the oldest of the backlog to the last row of the
 * screen, its trailing blanks trimmed. Returns how many there are. */
static int
_ty_lines_get(Termpty *ty, Ty_Line *lines, int max)
{
   int y, n = 0, entries = 0;
   size_t len = 0;

   termpty_backlog_follow(ty);
   while ((entries + 1 < (int)ty->backsize) &&
          BACKLOG_ROW_GET(ty, entries + 1)->cells)
     entries++;
   for (y = -entries; y < ty->h; y++)
     {
        const Termcell *cells;
        ssize_t w, x;

        if (y < 0)
          {
             const Termsave *ts = BACKLOG_ROW_GET(ty, -y);

             backlog_view_entry_map(ty->backlog_view, ts);
             cells = ts->cells;
             w = ts->w;
          }
        else
          {
             cells = &TERMPTY_SCREEN(ty, 0, y);
             w = ty->w;
          }
        for (x = 0; x < w; x++)
          {
             assert(len + 1 < TY_LINE_MAX);
             lines[n][len++] = cells[x].codepoint ? (char)cells[x].codepoint
                                                  : ' ';
          }
        if ((w > 0) && cells[w - 1].att.autowrapped)
          continue;
        while ((len > 0) && (lines[n][len - 1] == ' '))
          len--;
        lines[n][len] = '\0';
        len = 0;
        assert(++n < max);
     }
   return n;
}

/* The text of backlog row -y, its trailing blanks trimmed */
static const char *
_ty_backlog_text(Termpty *ty, int y)
{
   static char text[TY_LINE_MAX];
   const Termcell *cells;
   ssize_t w = 0, x;

   cells = termpty_cellrow_get(ty, -y, &w);
   assert(cells && (w < TY_LINE_MAX));
   for (x = 0; x < w; x++)
     text[x] = cells[x].codepoint ? (char)cells[x].codepoint : ' ';
   while ((x > 0) && (text[x - 1] == ' '))
     x--;
   text[x] = '\0';
   return text;
}

/* Every backlog entry points into a page the store still has. */
static void
_ty_backlog_pages_check(Termpty *ty)
{
   uint32_t first = backlog_store_first_id(ty->backlog_store);
   uint32_t count = backlog_store_count(ty->backlog_store);
   int y;
   termpty_backlog_follow(ty);

   for (y = 1; (y < (int)ty->backsize) && BACKLOG_ROW_GET(ty, y)->cells; y++)
     {
        const Termsave *ts = BACKLOG_ROW_GET(ty, y);

        assert(ts->page_id >= first && ts->page_id < first + count);
     }
}

/* termpty_backlog_length(), from where the beacon was left, counts the rows
 * of the entries in the ring. */
static void
_ty_backlog_rows_check(Termpty *ty)
{
   ssize_t rows = 0;
   int y;
   termpty_backlog_follow(ty);

   for (y = 1; (y < (int)ty->backsize) && BACKLOG_ROW_GET(ty, y)->cells; y++)
     rows += termpty_backlog_entry_rows(ty, BACKLOG_ROW_GET(ty, y)->w);
   assert(termpty_backlog_length(ty) == rows);
}

static void
_ty_numbers_feed(Termpty *ty, int first, int last, int link1, int link2)
{
   char buf[128];
   int i;

   for (i = first; i <= last; i++)
     {
        if ((i == link1) || (i == link2))
          snprintf(buf, sizeof(buf),
                   "\033]8;;http://line/%d\033\\%d\033]8;;\033\\\r\n", i, i);
        else
          snprintf(buf, sizeof(buf), "%d\r\n", i);
        _ty_feed(ty, buf);
     }
}

/* Test: the scrollback of a terminal is kept in its store, with the
 * scrollback asked for rounded up to whole pages. */
int
tytest_termpty_store_basic(void)
{
   Termpty ty;
   char expected[16], long_line[128];
   int i;

   _ty_test_init(&ty, 80, 24);
   termpty_backlog_size_set(&ty, 0);
   termpty_backlog_size_set(&ty, 2000);
   assert(ty.backlog_store);
   assert(backlog_store_geometry(ty.backlog_store)->max_entries == 2048);
   memset(long_line, 'x', 100);
   strcpy(long_line + 100, "\r\n");

   /* the screen keeps the last 23 and the cursor row */
   _ty_numbers_feed(&ty, 1, 3000, 0, 0);
   assert(termpty_backlog_length(&ty) == 2048);
   assert(!strcmp(_ty_backlog_text(&ty, 1), "2977"));
   snprintf(expected, sizeof(expected), "%d", 2977 - 2048 + 1);
   assert(!strcmp(_ty_backlog_text(&ty, 2048), expected));
   _ty_backlog_pages_check(&ty);
   _ty_backlog_rows_check(&ty);
   termpty_save_register(&ty);
   assert(termpty_backlog_memory_get() ==
          (int64_t)backlog_store_memory_get(ty.backlog_store));
   assert(termpty_backlog_memory_get() > 2048 * 4 * (int64_t)sizeof(Termcell));
   termpty_save_unregister(&ty);

   /* wrapped lines of two rows, each extending its entry, the beacon going
    * round the ring: with an even number of rows above the cursor, a line
    * starts an entry, which resets the beacon once the ring is full, then
    * extends it in the same feed */
   termpty_resize(&ty, 80, 25);
   for (i = 0; i < 3 * (int)ty.backsize; i++)
     {
        _ty_feed(&ty, long_line);
        _ty_backlog_rows_check(&ty);
     }

   _ty_test_shutdown(&ty);
   return 0;
}

static void
_ty_resize_lines_check(Termpty *ty, int pre)
{
   Ty_Line lines[96];
   char expected[TY_LINE_MAX];
   int n, i;

   n = _ty_lines_get(ty, lines, 96);
   while ((n > 0) && (lines[n - 1][0] == '\0'))
     n--;
   assert(n == pre + 1 + 5);
   for (i = 0; i < pre; i++)
     {
        snprintf(expected, sizeof(expected), "pre%d", i);
        assert(!strcmp(lines[i], expected));
     }
   for (i = 0; i < 200; i++)
     assert(lines[pre][i] == 'A' + (i % 26));
   assert(lines[pre][200] == '\0');
   for (i = 0; i < 5; i++)
     {
        snprintf(expected, sizeof(expected), "line%d", i);
        assert(!strcmp(lines[pre + 1 + i], expected));
     }
}

static void
_ty_resize_lines_feed(Termpty *ty, int pre)
{
   char buf[TY_LINE_MAX];
   int i;

   for (i = 0; i < pre; i++)
     {
        snprintf(buf, sizeof(buf), "pre%d\r\n", i);
        _ty_feed(ty, buf);
     }
   for (i = 0; i < 200; i++)
     buf[i] = 'A' + (i % 26);
   buf[200] = '\0';
   _ty_feed(ty, buf);
   _ty_feed(ty, "\r\n");
   for (i = 0; i < 5; i++)
     {
        snprintf(buf, sizeof(buf), "line%d\r\n", i);
        _ty_feed(ty, buf);
     }
}

static void
_ty_resize_round(Termpty *ty, int pre)
{
   static const int widths[] = { 40, 120, 80 };
   unsigned int i;

   for (i = 0; i < EINA_C_ARRAY_LENGTH(widths); i++)
     {
        termpty_resize(ty, widths[i], ty->h);
        _ty_resize_lines_check(ty, pre);
        _ty_backlog_pages_check(ty);
     }
}

/* Test: resizing narrower and wider while the newest backlog entry is
 * wrapped onto the screen neither loses nor duplicates a line, also when
 * that entry is the first of its page. */
int
tytest_termpty_store_resize_no_dup(void)
{
   Termpty ty;
   int pre, round;

   _ty_test_init(&ty, 80, 8);
   _ty_resize_lines_feed(&ty, 3);
   /* the first row of the long line is in the backlog, the rest on the
    * screen */
   termpty_backlog_follow(&ty);
   assert(BACKLOG_ROW_GET((&ty), 1)->w == 80);
   _ty_resize_lines_check(&ty, 3);
   for (round = 0; round < 3; round++)
     _ty_resize_round(&ty, 3);
   _ty_test_shutdown(&ty);

   /* the long line starting a page */
   for (pre = 0; pre < 128; pre++)
     {
        Termpty *t = &ty;
        const Termsave *newest, *older;

        _ty_test_init(&ty, 80, 8);
        /* the pages stay 64 entries long, all the lines stay visible */
        termpty_backlog_size_set(&ty, 1000);
        _ty_resize_lines_feed(&ty, pre);
        termpty_backlog_follow(t);
        newest = BACKLOG_ROW_GET(t, 1);
        older = BACKLOG_ROW_GET(t, 2);
        if (newest->cells && older->cells && (newest->w == 80) &&
            (newest->page_id != older->page_id))
          break;
        _ty_test_shutdown(&ty);
     }
   assert(pre < 128);
   _ty_resize_lines_check(&ty, pre);
   _ty_resize_round(&ty, pre);
   _ty_test_shutdown(&ty);

   /* The row saved last evicted the oldest page, whose last entry the
    * free slot of the full ring still points at. Taking that row back, with
    * nothing saved again, must not show it. */
   _ty_test_init(&ty, 80, 8);
   _ty_resize_lines_feed(&ty, 127);
   assert(backlog_store_first_id(ty.backlog_store) == 1);
   termpty_backlog_follow(&ty);
   assert(BACKLOG_ROW_GET((&ty), 1)->w == 80);
   termpty_resize(&ty, 120, 9);
   termpty_backlog_follow(&ty);
   assert(BACKLOG_ROW_GET((&ty), 1)->w == strlen("pre126"));
   _ty_backlog_pages_check(&ty);
   _ty_test_shutdown(&ty);
   return 0;
}

/* Test: changing the scrollback of a running store keeps the newest lines,
 * drops the oldest by whole pages, and releases their links. */
int
tytest_termpty_store_scrollback_change(void)
{
   Termpty ty;
   const Termcell *cells;
   ssize_t w = 0, len;
   uint16_t old_link, new_link;
   uint32_t epp;

   _ty_test_init(&ty, 80, 24);
   termpty_backlog_size_set(&ty, 0);
   termpty_backlog_size_set(&ty, 4000);
   epp = backlog_store_geometry(ty.backlog_store)->entries_per_page;
   assert(epp == 256);
   _ty_numbers_feed(&ty, 1, 3023, 10, 2990);
   assert(termpty_backlog_length(&ty) == 3000);
   cells = termpty_cellrow_get(&ty, -(3000 - 10 + 1), &w);
   old_link = cells[0].att.link_id;
   cells = termpty_cellrow_get(&ty, -(3000 - 2990 + 1), &w);
   new_link = cells[0].att.link_id;
   assert(old_link && new_link && (old_link != new_link));
   assert(ty.hl.links[old_link].refcount == 2);
   assert(ty.hl.links[new_link].refcount == 4);

   termpty_backlog_size_set(&ty, 5000);
   assert(backlog_store_geometry(ty.backlog_store)->entries_per_page == epp);
   assert(termpty_backlog_length(&ty) == 3000);
   assert(!strcmp(_ty_backlog_text(&ty, 3000), "1"));
   _ty_backlog_pages_check(&ty);

   termpty_backlog_size_set(&ty, 100);
   len = termpty_backlog_length(&ty);
   assert(len == (ssize_t)epp);
   assert(!strcmp(_ty_backlog_text(&ty, 1), "3000"));
   assert(!strcmp(_ty_backlog_text(&ty, len), "2745"));
   _ty_backlog_pages_check(&ty);
   assert(ty.hl.links[old_link].refcount == 0);
   assert(!ty.hl.links[old_link].url);
   assert(ty.hl.links[new_link].refcount == 4);

   termpty_backlog_size_set(&ty, 0);
   assert(!ty.backlog_store);
   assert(termpty_backlog_length(&ty) == 0);
   assert(!ty.hl.links[new_link].url);
   _ty_numbers_feed(&ty, 1, 30, 0, 0);
   assert(termpty_backlog_length(&ty) == 0);

   termpty_backlog_size_set(&ty, 2000);
   assert(ty.backlog_store);
   assert(termpty_backlog_length(&ty) == 0);
   _ty_numbers_feed(&ty, 31, 40, 0, 0);
   assert(termpty_backlog_length(&ty) == 10);
   assert(!strcmp(_ty_backlog_text(&ty, 1), "17"));

   termpty_backlog_free(&ty);
   free(ty.hl.links);
   _ty_test_shutdown(&ty);
   return 0;
}

/* Test: a link that scrolls into the backlog keeps its references there,
 * and is freed once the store evicts its line. Backlog rows are writeable,
 * in the store's own cells. */
int
tytest_termpty_store_links(void)
{
   Termpty ty;
   const Termcell *cells;
   Termcell *wcells;
   ssize_t w = 0;
   uint16_t link_id;
   int i;

   _ty_test_init(&ty, 80, 4);
   termpty_backlog_size_set(&ty, 0);
   termpty_backlog_size_set(&ty, 100);
   _ty_feed(&ty, "\033]8;;http://example.com\033\\link\033]8;;\033\\\r\n");
   _ty_numbers_feed(&ty, 1, 3, 0, 0);
   assert(termpty_backlog_length(&ty) == 1);
   cells = termpty_cellrow_get(&ty, -1, &w);
   assert(cells && (w == 4));
   link_id = cells[0].att.link_id;
   assert(link_id);
   assert(ty.hl.links[link_id].refcount == 4);

   wcells = termpty_cellrow_get_writeable(&ty, -1, &w);
   assert(wcells == cells);
   assert(BACKLOG_ROW_GET((&ty), 1)->cells == wcells);

   /* hidden past the visible scrollback, but its page is kept */
   _ty_numbers_feed(&ty, 4, 3 + 128, 0, 0);
   assert(termpty_backlog_length(&ty) == 128);
   assert(ty.hl.links[link_id].refcount == 4);
   assert(ty.hl.links[link_id].url);

   for (i = 0; ty.hl.links[link_id].refcount && (i < 64); i++)
     _ty_numbers_feed(&ty, 1, 1, 0, 0);
   assert(ty.hl.links[link_id].refcount == 0);
   assert(!ty.hl.links[link_id].url);
   _ty_backlog_pages_check(&ty);

   termpty_backlog_free(&ty);
   free(ty.hl.links);
   _ty_test_shutdown(&ty);
   return 0;
}

/* Test: a logical line wrapped over more rows than the backlog ring has
 * entries still merges into one entry, as it only ever extends the
 * newest one. */
int
tytest_backlog_long_wrap(void)
{
   enum { RING = 256, WRAPPED_ROWS = 300 };
   Termpty ty_storage, *ty = &ty_storage;
   Termcell cells[10];
   const Termsave *ts;
   int i, j;

   _ty_test_init(ty, 10, 5);
   termpty_backlog_size_set(ty, RING);

   memset(cells, 0, sizeof(cells));
   for (j = 0; j < 10; j++)
     cells[j].codepoint = 'a';
   for (i = 0; i < RING + 20; i++)
     termpty_text_save_top(ty, cells, 10);

   for (i = 0; i < WRAPPED_ROWS; i++)
     {
        for (j = 0; j < 10; j++)
          cells[j].codepoint = 'a' + (i % 26);
        cells[9].att.autowrapped = (i < WRAPPED_ROWS - 1);
        termpty_text_save_top(ty, cells, 10);
     }

   termpty_backlog_follow(ty);
   ts = BACKLOG_ROW_GET(ty, 1);
   assert(ts->w == 10 * WRAPPED_ROWS);
   assert(ts->cells[0].codepoint == 'a');
   assert(ts->cells[10 * (WRAPPED_ROWS - 1)].codepoint ==
          (unsigned int)('a' + ((WRAPPED_ROWS - 1) % 26)));
   assert(!ts->cells[ts->w - 1].att.autowrapped);

   /* nothing merges into the line once it ended */
   for (j = 0; j < 10; j++)
     cells[j].codepoint = 'z';
   termpty_text_save_top(ty, cells, 10);
   termpty_backlog_follow(ty);
   assert(BACKLOG_ROW_GET(ty, 1)->w == 10);
   assert(BACKLOG_ROW_GET(ty, 2)->w == 10 * WRAPPED_ROWS);

   _ty_test_shutdown(ty);
   return 0;
}

#if defined(BINARY_TYTEST)
/* Test: a row the store refuses is lost without a trace in the ring or
 * the beacon, and the rows after it are saved as before, starting a new
 * entry. */
int
tytest_backlog_append_fail(void)
{
   Termpty ty_storage, *ty = &ty_storage;
   Term_Link *link;
   Termcell cells[10];
   uint32_t entries_per_page;
   int j, length;
   uint32_t i;

   _ty_test_init(ty, 10, 5);
   termpty_backlog_size_set(ty, 200);
   entries_per_page = backlog_store_geometry(ty->backlog_store)->
      entries_per_page;

   memset(cells, 0, sizeof(cells));
   for (j = 0; j < 10; j++)
     cells[j].codepoint = 'a';
   for (i = 0; i < entries_per_page; i++)
     termpty_text_save_top(ty, cells, 10);
   assert(backlog_store_count(ty->backlog_store) == 1);
   termpty_backlog_follow(ty);
   length = termpty_backlog_length(ty);

   /* the next row needs a page, which fails: it is lost, and the ring
    * and the beacon do not know it */
   cells[9].att.autowrapped = 1;
   backlog_store_test_fail_next_page();
   termpty_text_save_top(ty, cells, 10);
   cells[9].att.autowrapped = 0;
   assert(backlog_store_count(ty->backlog_store) == 1);
   termpty_backlog_follow(ty);
   assert(termpty_backlog_length(ty) == length);
   assert(BACKLOG_ROW_GET(ty, 1)->w == 10);
   assert(BACKLOG_ROW_GET(ty, 1)->cells[0].codepoint == 'a');

   /* the rows after it are saved as before */
   for (j = 0; j < 10; j++)
     cells[j].codepoint = 'z';
   termpty_text_save_top(ty, cells, 10);
   termpty_backlog_follow(ty);
   assert(termpty_backlog_length(ty) == length + 1);
   assert(BACKLOG_ROW_GET(ty, 1)->w == 10);
   assert(BACKLOG_ROW_GET(ty, 1)->cells[0].codepoint == 'z');
   assert(BACKLOG_ROW_GET(ty, 2)->w == 10);
   assert(BACKLOG_ROW_GET(ty, 2)->cells[0].codepoint == 'a');

   /* a row whose link cannot be counted is lost too, and the row after it
    * does not continue the wrapped entry before it */
   link = term_link_new(ty);
   assert(link && ty->hl.size);
   for (j = 0; j < 10; j++)
     cells[j].codepoint = 'E';
   cells[9].att.autowrapped = 1;
   termpty_text_save_top(ty, cells, 10);
   for (j = 0; j < 10; j++)
     {
        cells[j].codepoint = 'L';
        cells[j].att.link_id = link - ty->hl.links;
     }
   backlog_store_test_fail_next_refs();
   termpty_text_save_top(ty, cells, 10);
   for (j = 0; j < 10; j++)
     {
        cells[j].codepoint = 'y';
        cells[j].att.link_id = 0;
     }
   cells[9].att.autowrapped = 0;
   termpty_text_save_top(ty, cells, 10);
   termpty_backlog_follow(ty);
   assert(termpty_backlog_length(ty) == length + 3);
   assert(BACKLOG_ROW_GET(ty, 1)->w == 10);
   assert(BACKLOG_ROW_GET(ty, 1)->cells[0].codepoint == 'y');
   assert(BACKLOG_ROW_GET(ty, 2)->w == 10);
   assert(BACKLOG_ROW_GET(ty, 2)->cells[0].codepoint == 'E');

   term_link_free(ty, link);
   term_link_table_drop_if_empty(ty);
   _ty_test_shutdown(ty);
   return 0;
}

#endif

/* Test: termpty_write() calls the hook when one is set, instead of
 * queuing the data for the real pty fd, and falls through to the real
 * pty write buffer once the hook is cleared. */
int
tytest_write_hook(void)
{
   Termpty ty;
   struct ty_sb captured;

   _ty_test_init(&ty, 10, 5);
   memset(&captured, 0, sizeof(captured));

   termpty_write_hook_set(&ty, _ty_write_hook_capture, &captured);
   termpty_write(&ty, "hooked", 6);
   assert(ty.write_buffer.len == 0);
   assert(captured.len == 6);
   assert(!memcmp(captured.buf, "hooked", 6));

   termpty_write_hook_set(&ty, NULL, NULL);
   termpty_write(&ty, "direct", 6);
   assert(ty.write_buffer.len == 6);
   assert(!memcmp(ty.write_buffer.buf, "direct", 6));

   ty_sb_free(&captured);
   ty_sb_free(&ty.write_buffer);
   _ty_test_shutdown(&ty);
   return 0;
}

/* Test: termpty_paste_write() drops control characters, maps newline to
 * carriage return, keeps tab and UTF-8 byte for byte, and wraps the payload in
 * bracketed paste markers only when there is something to paste. */
int
tytest_paste_write(void)
{
   Termpty ty;
   struct ty_sb captured;
   int n;

   _ty_test_init(&ty, 10, 5);
   memset(&captured, 0, sizeof(captured));
   termpty_write_hook_set(&ty, _ty_write_hook_capture, &captured);

   ty.bracketed_paste = EINA_FALSE;
   n = termpty_paste_write(&ty, "a\nb\tc\rd\x1b[2J", 11);
   assert(n == 9);
   assert(captured.len == 9);
   assert(!memcmp(captured.buf, "a\rb\tcd[2J", 9));

   /* UTF-8 survives byte for byte */
   ty_sb_free(&captured);
   memset(&captured, 0, sizeof(captured));
   n = termpty_paste_write(&ty, "\xc3\xa9\n", 3);
   assert(n == 3);
   assert(captured.len == 3);
   assert(!memcmp(captured.buf, "\xc3\xa9\r", 3));

   /* bracketed paste wraps the payload */
   ty_sb_free(&captured);
   memset(&captured, 0, sizeof(captured));
   ty.bracketed_paste = EINA_TRUE;
   n = termpty_paste_write(&ty, "x\n", 2);
   assert(n == 2);
   assert(captured.len == 14);
   assert(!memcmp(captured.buf, "\x1b[200~x\r\x1b[201~", 14));

   /* nothing pasteable: no bytes at all, not even the wrappers */
   ty_sb_free(&captured);
   memset(&captured, 0, sizeof(captured));
   n = termpty_paste_write(&ty, "\x1b\r", 2);
   assert(n == 0);
   assert(captured.len == 0);
   n = termpty_paste_write(&ty, "", 0);
   assert(n == 0);
   assert(captured.len == 0);

   ty_sb_free(&captured);
   termpty_write_hook_set(&ty, NULL, NULL);
   _ty_test_shutdown(&ty);
   return 0;
}

#if defined(BINARY_TYTEST)

static Eina_Bool
_ty_loop_quit_cb(void *data EINA_UNUSED)
{
   ecore_main_loop_quit();
   return ECORE_CALLBACK_CANCEL;
}

/* Runs the main loop, idlers and thread ends included, for a while */
static void
_ty_loop_run(double seconds)
{
   ecore_timer_add(seconds, _ty_loop_quit_cb, NULL);
   ecore_main_loop_begin();
}

/* Lets the view release what is out of its window, then compresses what
 * it let go of, as if it had been idle long enough, and drops the pages
 * rebuilt for reads. */
static void
_ty_backlog_settle(Termpty *ty)
{
   int i;

   _ty_loop_run(0.01);
   for (i = 0; i < 1000; i++)
     {
        if (!backlog_store_maintain(ty->backlog_store,
                                    ecore_time_get() + 3600.0))
          return;
        _ty_loop_run(0.01);
     }
   assert(!"the store does not settle");
}

#define TY_PAD "-------------------------------------------------------------"

/* Lines first to last, each its number then TY_PAD, so that their pages are
 * worth compressing; the number of link_line in a hyperlink. */
static void
_ty_padded_feed(Termpty *ty, int first, int last, int link_line)
{
   char buf[128];
   int i;

   for (i = first; i <= last; i++)
     {
        if (i == link_line)
          snprintf(buf, sizeof(buf), "\033]8;;http://line/%d\033\\%d"
                   "\033]8;;\033\\" TY_PAD "\r\n", i, i);
        else
          snprintf(buf, sizeof(buf), "%d" TY_PAD "\r\n", i);
        _ty_feed(ty, buf);
     }
}

/* The number that backlog row y starts with */
static int
_ty_backlog_number(Termpty *ty, int y)
{
   return atoi(_ty_backlog_text(ty, y));
}

/* Every entry of the ring, its free slot too, points at memory that can be
 * read: its cells, or the blank. */
static void
_ty_backlog_ring_readable(Termpty *ty)
{
   volatile Eina_Unicode sum = 0;
   size_t y;
   termpty_backlog_follow(ty);

   for (y = 0; y < ty->backsize; y++)
     {
        const Termsave *ts = BACKLOG_ROW_GET(ty, y);

        if (!ts->cells || !ts->w)
          continue;
        sum += ts->cells[0].codepoint + ts->cells[ts->w - 1].codepoint;
     }
   (void)sum;
}

/* The pages of the store that are compressed and not rebuilt */
static int
_ty_store_compressed_count(Termpty *ty)
{
   uint32_t first = backlog_store_first_id(ty->backlog_store);
   uint32_t count = backlog_store_count(ty->backlog_store), i;
   int n = 0;

   for (i = 0; i < count; i++)
     n += !backlog_store_page_ready(ty->backlog_store, first + i);
   return n;
}

/* Test: the scrollback of a terminal reads back as its text once its pages
 * are compressed and unmapped, through termpty_cellrow_get() and through a
 * selection, and a page rebuilt for a read is compressed again once the
 * reader moved on. */
int
tytest_backlog_view_local_compressed_read(void)
{
   struct ty_sb sb = { 0 };
   Termio sd;
   Termpty ty;
   uint32_t first;
   int len;

   _ty_test_init(&ty, 80, 24);
   termpty_backlog_size_set(&ty, 0);
   termpty_backlog_size_set(&ty, 10000);
   /* the screen keeps the last 23 and the cursor row */
   _ty_numbers_feed(&ty, 1, 10023, 0, 0);
   len = termpty_backlog_length(&ty);
   assert(len == 10000);
   termpty_backlog_viewport_set(&ty, 0);
   _ty_backlog_settle(&ty);
   first = backlog_store_first_id(ty.backlog_store);
   assert(backlog_store_count(ty.backlog_store) == 10);
   assert(!backlog_store_page_ready(ty.backlog_store, first));
   assert(!backlog_store_page_ready(ty.backlog_store, first + 4));
   assert(_ty_store_compressed_count(&ty) == 10 - 1);
   _ty_backlog_ring_readable(&ty);

   assert(!strcmp(_ty_backlog_text(&ty, len), "1"));
   assert(!strcmp(_ty_backlog_text(&ty, len - 4999), "5000"));
   assert(!strcmp(_ty_backlog_text(&ty, len - 9998), "9999"));

   memset(&sd, 0, sizeof(sd));
   sd.pty = &ty;
   sd.grid.w = ty.w;
   sd.grid.h = ty.h;
   termio_selection_get(&sd, 0, -len, ty.w - 1, -len + 2, &sb, EINA_TRUE);
   assert(sb.buf && !strncmp(sb.buf, "1\n2\n3", 5));
   ty_sb_free(&sb);
   _ty_backlog_pages_check(&ty);
   _ty_backlog_ring_readable(&ty);

   /* the view still at the bottom, page 0 goes back to its blob */
   assert(backlog_store_page_ready(ty.backlog_store, first));
   _ty_backlog_settle(&ty);
   assert(!backlog_store_page_ready(ty.backlog_store, first));
   assert(_ty_store_compressed_count(&ty) == 10 - 1);
   _ty_backlog_ring_readable(&ty);

   _ty_test_shutdown(&ty);
   return 0;
}

/* Test: a hyperlink of an old line survives its page being compressed and
 * rebuilt: the cells still carry its id. Writing to them, as highlighting
 * the link does, makes the page raw again rather than keep a stale blob,
 * and it is compressed again later. */
int
tytest_backlog_view_link_after_rebuild(void)
{
   const Termcell *cells;
   Termcell *wcells;
   const Term_Link *link;
   Termpty ty;
   uint32_t first;
   ssize_t w = 0;
   int len, y;

   _ty_test_init(&ty, 80, 24);
   termpty_backlog_size_set(&ty, 0);
   termpty_backlog_size_set(&ty, 2000);
   _ty_padded_feed(&ty, 1, 2023, 10);
   len = termpty_backlog_length(&ty);
   assert(len == 2000);
   termpty_backlog_viewport_set(&ty, 0);
   _ty_backlog_settle(&ty);
   first = backlog_store_first_id(ty.backlog_store);
   assert(!backlog_store_page_ready(ty.backlog_store, first));

   y = -(len - 10 + 1);
   cells = termpty_cellrow_get(&ty, y, &w);
   assert(cells && (cells[0].codepoint == '1') && cells[0].att.link_id);
   link = &ty.hl.links[cells[0].att.link_id];
   assert(link->url && !strcmp(link->url, "http://line/10"));
   assert(link->refcount == 2);

   wcells = termpty_cellrow_get_writeable(&ty, y, &w);
   assert(wcells == cells);
   wcells[0].att.bold = 1;
   /* raw again: maintenance starts compressing it, where it would only
    * have dropped the rebuilt copy of a compressed page */
   termpty_backlog_viewport_set(&ty, 0);
   _ty_loop_run(0.01);
   backlog_store_maintain(ty.backlog_store, ecore_time_get() + 3600.0);
   assert(backlog_store_page_ready(ty.backlog_store, first));
   _ty_backlog_settle(&ty);
   assert(!backlog_store_page_ready(ty.backlog_store, first));

   cells = termpty_cellrow_get(&ty, y, &w);
   assert(cells[0].att.bold && (&ty.hl.links[cells[0].att.link_id] == link));
   assert(link->refcount == 2);
   _ty_backlog_ring_readable(&ty);

   /* the store gives its references back as it goes */
   _ty_test_shutdown(&ty);
   free(ty.hl.links);
   return 0;
}

/* Test: taking the newest entry back from an empty head reopens the page
 * before it, compressed, whether the view holds it or not: the ring then
 * points into its new mapping, and never into one that is gone. */
int
tytest_backlog_view_local_pop_compressed(void)
{
   Termpty ty;
   uint32_t first, prev;
   int pass, len, i;

   for (pass = 0; pass < 2; pass++)
     {
        _ty_test_init(&ty, 80, 24);
        termpty_backlog_size_set(&ty, 0);
        /* 64 entries a page, 5 pages */
        termpty_backlog_size_set(&ty, 300);
        _ty_padded_feed(&ty, 1, 4 * 64 + 1 + 23, 0);
        first = backlog_store_first_id(ty.backlog_store);
        assert(backlog_store_count(ty.backlog_store) == 5);
        prev = first + 3;
        len = termpty_backlog_length(&ty);
        assert(len == 4 * 64 + 1);
        /* at the top, the window lets go of the pages before the head */
        termpty_backlog_viewport_set(&ty, len);
        _ty_backlog_settle(&ty);
        assert(!backlog_store_page_ready(ty.backlog_store, prev));
        /* the view holds it rebuilt, or does not */
        if (pass)
          assert(_ty_backlog_number(&ty, 2) == 256);
        _ty_backlog_ring_readable(&ty);

        assert(termpty_backlog_pop(&ty));
        assert(termpty_backlog_pop(&ty));
        assert(termpty_backlog_length(&ty) == len - 2);
        assert(_ty_backlog_number(&ty, 1) == 255);
        _ty_backlog_ring_readable(&ty);
        _ty_backlog_pages_check(&ty);

        /* and the parked head takes the rows the screen lets go of next:
         * 258 to 267 */
        _ty_padded_feed(&ty, 1000, 1009, 0);
        len = termpty_backlog_length(&ty);
        assert(len == 255 + 10);
        for (i = 1; i <= len; i++)
          assert(_ty_backlog_number(&ty, i) ==
                 ((i <= 10) ? 268 - i : 255 - (i - 11)));
        termpty_backlog_viewport_set(&ty, 0);
        _ty_backlog_settle(&ty);
        _ty_backlog_ring_readable(&ty);
        _ty_backlog_rows_check(&ty);
        _ty_test_shutdown(&ty);
     }
   return 0;
}

#if defined(__linux__)
#include <sys/mman.h>

/* Where the mapping holding addr ends, or NULL if none holds it. */
static void *
_ty_mapping_end(const void *addr)
{
   FILE *maps = fopen("/proc/self/maps", "r");
   unsigned long start, end;
   char line[512];
   void *found = NULL;

   assert(maps);
   while (!found && fgets(line, sizeof(line), maps))
     {
        if (sscanf(line, "%lx-%lx", &start, &end) == 2 &&
            (uintptr_t)addr >= start && (uintptr_t)addr < end)
          found = (void *)(uintptr_t)end;
     }
   fclose(maps);
   return found;
}

/* Maps a page right after the mapping that holds addr, unless something is
 * there already. Returns what to unmap, or NULL. */
static void *
_ty_after_block(const void *addr)
{
   void *end = _ty_mapping_end(addr), *block;

   assert(end);
   block = mmap(end, 4096, PROT_NONE,
                MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
   return (block == MAP_FAILED) ? NULL : block;
}

#define TY_LONG_LINE (80 * 4000)

/* A line of TY_LONG_LINE letters, then a newline */
static void
_ty_long_line_feed(Termpty *ty)
{
   Eina_Unicode *buf = malloc((TY_LONG_LINE + 2) * sizeof(Eina_Unicode));
   int i;

   assert(buf);
   for (i = 0; i < TY_LONG_LINE; i++)
     buf[i] = 'a' + i % 26;
   buf[i++] = '\r';
   buf[i++] = '\n';
   termpty_handle_buf(ty, buf, i);
   free(buf);
}

/* No entry of page_id in the ring points into the old_size bytes at old
 * any more: they point into the size bytes at mapped, unless they read as
 * blank, the page let go of. */
static void
_ty_backlog_page_entries_moved(Termpty *ty, uint32_t page_id,
                               const void *old, size_t old_size,
                               const void *mapped, size_t size)
{
   const char *start = mapped, *old_start = old;
   int y, in = 0;

   termpty_backlog_follow(ty);
   for (y = 1; (y < (int)ty->backsize) && BACKLOG_ROW_GET(ty, y)->cells; y++)
     {
        const Termsave *ts = BACKLOG_ROW_GET(ty, y);
        const char *cells = (const char *)ts->cells;

        if (ts->page_id != page_id)
          continue;
        assert(cells < old_start || cells >= old_start + old_size);
        if ((cells < start) || (cells >= start + size))
          continue;
        assert(cells + ts->w * sizeof(Termcell) <= start + size);
        in++;
     }
   assert(in > 0);
}

/* The number the entry at y starts with */
static int
_ty_backlog_entry_number(Termpty *ty, int y)
{
   const Termsave *ts;
   int n = 0, i;

   termpty_backlog_follow(ty);
   ts = BACKLOG_ROW_GET(ty, y);
   assert(ts->cells);
   for (i = 0; (i < (int)ts->w) && (ts->cells[i].codepoint >= '0') &&
        (ts->cells[i].codepoint <= '9'); i++)
     n = n * 10 + ts->cells[i].codepoint - '0';
   return n;
}

/* The entry at y is the long line of _ty_long_line_feed() */
static void
_ty_backlog_long_line_check(Termpty *ty, int y)
{
   const Termsave *ts;
   int i;

   termpty_backlog_follow(ty);
   ts = BACKLOG_ROW_GET(ty, y);
   assert(ts->cells && ts->w == TY_LONG_LINE);
   for (i = 0; i < TY_LONG_LINE; i++)
     assert(ts->cells[i].codepoint == (Eina_Unicode)('a' + i % 26));
}
#endif

/* Test: a head whose cells outgrow what it maps grows, and moves when
 * something is mapped right after it: the entries of the ring that pointed
 * into it point into its new mapping, with the same cells, and where it
 * was is unmapped. So does a page that pop made the head again, mapped as
 * far as its cells went. Also for the memfd pages of tymuxd. */
int
tytest_backlog_view_local_grow_moved(void)
{
#if defined(__linux__)
   const BacklogStoreGeometry *geo;
   const TermSrvBacklogPage *old, *moved;
   Termpty ty;
   uint32_t head, prev;
   size_t old_size;
   void *block;
   int backing, len, i;

   for (backing = BACKLOG_STORE_ANON; backing <= BACKLOG_STORE_MEMFD;
        backing++)
     {
        /* the head */
        _ty_test_init(&ty, 80, 24);
        termpty_backlog_size_set(&ty, 0);
        termpty_backlog_store_backing_set(&ty, backing);
        termpty_backlog_size_set(&ty, 2000);
        /* the view holds the head however long the test takes */
        backlog_view_focus_set(ty.backlog_view, EINA_TRUE);
        geo = backlog_store_geometry(ty.backlog_store);
        _ty_padded_feed(&ty, 1, 50 + 23, 0);
        head = backlog_store_first_id(ty.backlog_store) +
           backlog_store_count(ty.backlog_store) - 1;
        old = backlog_store_page_get(ty.backlog_store, head);
        old_size = (char *)_ty_mapping_end(old) - (const char *)old;
        block = _ty_after_block(old);
        _ty_long_line_feed(&ty);
        _ty_padded_feed(&ty, 100, 100 + 23, 0);
        assert(head == backlog_store_first_id(ty.backlog_store) +
               backlog_store_count(ty.backlog_store) - 1);
        moved = backlog_store_page_get(ty.backlog_store, head);
        assert(moved != old);
        assert(!_ty_mapping_end(old));
        _ty_backlog_page_entries_moved(&ty, head, old, old_size, moved,
                                       geo->page_size);
        _ty_backlog_ring_readable(&ty);
        _ty_backlog_long_line_check(&ty, 2);
        assert(_ty_backlog_entry_number(&ty, 3) == 50 + 23);
        _ty_backlog_pages_check(&ty);
        if (block)
          munmap(block, 4096);
        _ty_test_shutdown(&ty);

        /* a compressed page made the head again by pop */
        _ty_test_init(&ty, 80, 24);
        termpty_backlog_size_set(&ty, 0);
        termpty_backlog_store_backing_set(&ty, backing);
        /* 64 entries a page, 5 pages */
        termpty_backlog_size_set(&ty, 300);
        backlog_view_focus_set(ty.backlog_view, EINA_TRUE);
        geo = backlog_store_geometry(ty.backlog_store);
        _ty_padded_feed(&ty, 1, 4 * 64 + 1 + 23, 0);
        prev = backlog_store_first_id(ty.backlog_store) + 3;
        len = termpty_backlog_length(&ty);
        termpty_backlog_viewport_set(&ty, len);
        _ty_backlog_settle(&ty);
        assert(!backlog_store_page_ready(ty.backlog_store, prev));
        /* the view holds it rebuilt, its entries pointing into it */
        assert(_ty_backlog_number(&ty, 2) == 256);
        old = backlog_store_page_get(ty.backlog_store, prev);
        assert(old);
        /* room in it for what the screen lets go of, the long line too */
        for (i = 0; i < 32; i++)
          assert(termpty_backlog_pop(&ty));
        assert(backlog_store_page_get(ty.backlog_store, prev) == old);
        old_size = (char *)_ty_mapping_end(old) - (const char *)old;
        block = _ty_after_block(old);
        _ty_long_line_feed(&ty);
        _ty_padded_feed(&ty, 1000, 1000 + 23, 0);
        moved = backlog_store_page_get(ty.backlog_store, prev);
        assert(moved != old);
        assert(!_ty_mapping_end(old));
        _ty_backlog_page_entries_moved(&ty, prev, old, old_size, moved,
                                       geo->page_size);
        _ty_backlog_ring_readable(&ty);
        /* the screen went to it, the entries popped are gone */
        assert(_ty_backlog_entry_number(&ty, 3) == 280);
        assert(_ty_backlog_entry_number(&ty, 25) == 258);
        assert(_ty_backlog_entry_number(&ty, 26) == 225);
        _ty_backlog_long_line_check(&ty, 2);
        termpty_backlog_viewport_set(&ty, 0);
        _ty_backlog_settle(&ty);
        _ty_backlog_ring_readable(&ty);
        _ty_backlog_rows_check(&ty);
        if (block)
          munmap(block, 4096);
        _ty_test_shutdown(&ty);
     }
#endif
   return 0;
}

/* Test: a full ring keeps the newest entries, one leaving it for each new
 * one, rather than a page at a time; taking the newest back shows the last
 * one that left again, as long as its page is still there, as a ring
 * without a store did. */
int
tytest_backlog_view_local_slide(void)
{
   Termpty ty;
   int i;

   _ty_test_init(&ty, 80, 24);
   termpty_backlog_size_set(&ty, 0);
   /* a page of 64 entries, the ring holds 64 */
   termpty_backlog_size_set(&ty, 64);
   _ty_padded_feed(&ty, 1, 150 + 23, 0);
   assert(termpty_backlog_length(&ty) == 64);
   for (i = 1; i <= 64; i++)
     assert(_ty_backlog_number(&ty, i) == 150 - i + 1);
   _ty_backlog_pages_check(&ty);
   _ty_backlog_ring_readable(&ty);

   /* 87 left the ring last, its page is still in the store */
   assert(termpty_backlog_pop(&ty));
   assert(termpty_backlog_length(&ty) == 64);
   assert(_ty_backlog_number(&ty, 1) == 149);
   assert(_ty_backlog_number(&ty, 64) == 86);
   assert(termpty_backlog_pop(&ty));
   assert(termpty_backlog_length(&ty) == 63);
   assert(_ty_backlog_number(&ty, 63) == 86);
   _ty_backlog_rows_check(&ty);
   _ty_backlog_ring_readable(&ty);

   /* and fills up again in order */
   _ty_padded_feed(&ty, 500, 509, 0);
   assert(termpty_backlog_length(&ty) == 64);
   assert(_ty_backlog_number(&ty, 10) == 151);
   assert(_ty_backlog_number(&ty, 11) == 148);
   assert(_ty_backlog_number(&ty, 64) == 95);
   _ty_backlog_pages_check(&ty);
   _ty_test_shutdown(&ty);
   return 0;
}

/* Test: clearing the scrollback, with CSI 3 J or RIS, makes a store that
 * goes on from the ids of the old one, so that a tymux client sees the old
 * pages as evicted rather than taking new pages for them. */
int
tytest_backlog_clear_ids(void)
{
   Termpty ty;
   uint32_t next_id;

   _ty_test_init(&ty, 80, 24);
   termpty_backlog_size_set(&ty, 0);
   termpty_backlog_size_set(&ty, 64);
   _ty_padded_feed(&ty, 1, 200, 0);
   assert(backlog_store_first_id(ty.backlog_store) > 0);
   next_id = backlog_store_next_id(ty.backlog_store);

   _ty_feed(&ty, "\033[3J");
   /* the view synced with the new store as it is, not with its ids */
   assert(ty.backlog_view->store_first_id == next_id);
   assert(termpty_backlog_length(&ty) == 0);
   assert(backlog_store_first_id(ty.backlog_store) == next_id);
   assert(backlog_store_count(ty.backlog_store) == 0);
   _ty_padded_feed(&ty, 300, 330, 0);
   assert(backlog_store_first_id(ty.backlog_store) == next_id);
   assert(_ty_backlog_number(&ty, 1) == 330 - 23);
   _ty_backlog_pages_check(&ty);
   _ty_backlog_rows_check(&ty);

   next_id = backlog_store_next_id(ty.backlog_store);
   _ty_feed(&ty, "\033c");
   assert(ty.backlog_view->store_first_id == next_id);
   assert(termpty_backlog_length(&ty) == 0);
   assert(backlog_store_first_id(ty.backlog_store) == next_id);
   _ty_padded_feed(&ty, 400, 430, 0);
   assert(backlog_store_first_id(ty.backlog_store) == next_id);
   assert(_ty_backlog_number(&ty, 1) == 430 - 23);
   _ty_backlog_pages_check(&ty);
   _ty_test_shutdown(&ty);
   return 0;
}

static int
_ty_view_mapped_count(Termpty *ty)
{
   BacklogView *view = ty->backlog_view;
   unsigned int i;
   int n = 0;

   for (i = 0; i < view->pages_count; i++)
     n += view->pages[i].mapped != NULL;
   return n;
}

/* Test: the view of a pty that nothing renders keeps only the head mapped,
 * and lets go of the heads it left; a resize still rewraps the newest
 * entry, which is in the head. */
int
tytest_backlog_view_head_only(void)
{
   const Termcell *cells;
   Termpty ty;
   ssize_t w = 0;
   int i;

   _ty_test_init(&ty, 80, 24);
   termpty_backlog_size_set(&ty, 0);
   termpty_backlog_size_set(&ty, 2000);
   /* the window around a scrolled back viewport */
   _ty_padded_feed(&ty, 1, 128 * 6, 0);
   termpty_backlog_follow(&ty);
   _ty_loop_run(0.01);
   assert(ty.backlog_view->pages_count > 3);
   termpty_backlog_viewport_set(&ty, 1);
   for (i = 0; i < 500 && ty.backlog_view->page_pending; i++)
     _ty_loop_run(0.01);
   assert(_ty_view_mapped_count(&ty) > 1);

   ty.backlog_head_only = 1;
   for (i = 0; i < 3; i++)
     {
        _ty_padded_feed(&ty, 1000 + i * 128, 1000 + i * 128 + 127, 0);
        termpty_backlog_follow(&ty);
        _ty_loop_run(0.01);
        /* never focused, it holds the head while output flows */
        assert(backlog_view_active_get(ty.backlog_view));
        assert(_ty_view_mapped_count(&ty) == 1);
        assert(ty.backlog_view->pages[ty.backlog_view->pages_count - 1]
               .mapped);
     }

   /* a line that wrapped, its first row in the backlog */
   _ty_feed(&ty, "\033[2J\033[H");
   for (i = 0; i < 100; i++)
     _ty_feed(&ty, "w");
   _ty_feed(&ty, "\r\n");
   for (i = 0; i < 22; i++)
     _ty_feed(&ty, "z\r\n");
   termpty_backlog_follow(&ty);
   assert(BACKLOG_ROW_GET(&ty, 1)->w == 80);
   assert(BACKLOG_ROW_GET(&ty, 1)->cells[79].att.autowrapped);
   termpty_resize(&ty, 120, 24);
   /* the whole line, once, scrolled back off the screen it fills */
   cells = termpty_cellrow_get(&ty, -1, &w);
   assert(cells && (w == 100) && (cells[99].codepoint == 'w'));
   cells = termpty_cellrow_get(&ty, -2, &w);
   assert(cells && (cells[0].codepoint != 'w'));
   _ty_loop_run(0.01);
   assert(_ty_view_mapped_count(&ty) == 1);
   _ty_backlog_rows_check(&ty);
   _ty_test_shutdown(&ty);
   return 0;
}

/* Test: a view at the bottom keeps only the head mapped, the window behind
 * it comes back as soon as it is scrolled back, and goes again at the
 * bottom. */
int
tytest_backlog_view_bottom_head_only(void)
{
   BacklogView *view;
   Termpty ty;
   int i, len;

   _ty_test_init(&ty, 80, 24);
   termpty_backlog_size_set(&ty, 0);
   termpty_backlog_size_set(&ty, 2000);
   view = ty.backlog_view;
   /* the terminal the user works in holds its head however long the test
    * takes */
   backlog_view_focus_set(view, EINA_TRUE);
   _ty_padded_feed(&ty, 1, 128 * 6, 0);
   termpty_backlog_follow(&ty);
   _ty_loop_run(0.01);
   assert(view->pages_count > 3);
   /* at the bottom, only the head */
   assert(_ty_view_mapped_count(&ty) == 1);
   assert(view->pages[view->pages_count - 1].mapped);

   /* one row back: the window behind the head comes back */
   termpty_backlog_viewport_set(&ty, 1);
   for (i = 0; i < 500 && view->page_pending; i++)
     _ty_loop_run(0.01);
   assert(_ty_view_mapped_count(&ty) == 1 + BACKLOG_KEEP_BEHIND);

   /* back at the bottom after moving less than the hysteresis */
   termpty_backlog_viewport_set(&ty, 0);
   _ty_loop_run(0.01);
   assert(_ty_view_mapped_count(&ty) == 1);

   /* a read beyond the head is served, then let go of */
   len = termpty_backlog_length(&ty);
   assert(_ty_backlog_number(&ty, len) == 1);
   assert(_ty_view_mapped_count(&ty) == 2);
   _ty_loop_run(0.01);
   assert(_ty_view_mapped_count(&ty) == 1);
   _ty_backlog_rows_check(&ty);
   _ty_test_shutdown(&ty);
   return 0;
}

/* Runs the main loop until the view of ty went quiet, then lets its
 * release pass run. */
static void
_ty_view_quiet_wait(Termpty *ty)
{
   int i;

   for (i = 0; (i < 1000) && backlog_view_active_get(ty->backlog_view); i++)
     _ty_loop_run(0.01);
   assert(!backlog_view_active_get(ty->backlog_view));
   _ty_loop_run(0.01);
}

static uint32_t
_ty_store_head_id(Termpty *ty)
{
   return backlog_store_first_id(ty->backlog_store) +
      backlog_store_count(ty->backlog_store) - 1;
}

/* Lets maintain see the last appends, then runs it as if nothing had been
 * appended for an hour, until it has nothing left to do: a head that
 * nobody holds is then compressed. */
static void
_ty_head_compress(Termpty *ty)
{
   double now = ecore_time_get();
   int i;

   backlog_store_maintain(ty->backlog_store, now);
   for (i = 0; i < 1000; i++)
     {
        if (!backlog_store_maintain(ty->backlog_store, now + 3600.0))
          break;
        _ty_loop_run(0.01);
     }
   assert(!backlog_store_page_ready(ty->backlog_store,
                                    _ty_store_head_id(ty)));
}

/* Test: at the bottom, an active view keeps the page before the head while
 * the head holds fewer entries than the screen has rows, then only the
 * head. */
int
tytest_backlog_view_active_short_head(void)
{
   BacklogView *view;
   Termpty ty;

   _ty_test_init(&ty, 80, 24);
   termpty_backlog_size_set(&ty, 0);
   /* 128 entries a page */
   termpty_backlog_size_set(&ty, 2000);
   view = ty.backlog_view;
   backlog_view_focus_set(view, EINA_TRUE);
   _ty_padded_feed(&ty, 1, 128 + 5 + 23, 0);
   termpty_backlog_follow(&ty);
   _ty_loop_run(0.01);
   assert(view->pages_count == 2);
   assert(view->pages[0].mapped && view->pages[1].mapped);

   _ty_padded_feed(&ty, 1000, 1000 + 23, 0);
   termpty_backlog_follow(&ty);
   _ty_loop_run(0.01);
   assert(view->pages_count == 2);
   assert(!view->pages[0].mapped && view->pages[1].mapped);
   _ty_backlog_rows_check(&ty);
   _ty_test_shutdown(&ty);
   return 0;
}

/* Test: a view without the focus and without output for a while lets go
 * of the head too, so that the store compresses it; its newest entry still
 * reads, without the head being asked for again. */
int
tytest_backlog_view_quiet_releases(void)
{
   Termpty ty;
   size_t memory;
   ssize_t w = 0;
   uint32_t head;
   int i;

   backlog_view_test_quiet_seconds_set(0.05);
   _ty_test_init(&ty, 80, 24);
   termpty_backlog_size_set(&ty, 0);
   termpty_backlog_size_set(&ty, 2000);
   _ty_padded_feed(&ty, 1, 100 + 23, 0);
   termpty_backlog_follow(&ty);
   assert(backlog_view_active_get(ty.backlog_view));
   assert(_ty_view_mapped_count(&ty) == 1);
   memory = backlog_store_memory_get(ty.backlog_store);

   _ty_view_quiet_wait(&ty);
   assert(_ty_view_mapped_count(&ty) == 0);
   assert(_ty_backlog_number(&ty, 1) == 100);
   _ty_head_compress(&ty);
   assert(backlog_store_memory_get(ty.backlog_store) < memory);
   assert(_ty_backlog_number(&ty, 1) == 100);
   assert(_ty_view_mapped_count(&ty) == 0);
   assert(!termpty_cellrow_get_writeable(&ty, -1, &w));

   /* a read of an older row maps the head, which is let go of again */
   head = _ty_store_head_id(&ty);
   _ty_backlog_text(&ty, 2);
   assert(_ty_view_mapped_count(&ty) == 1);
   /* and so is a head read again while mapped, its release pass not
    * scheduled by the mapping any more */
   assert(ty.backlog_view->release_idler);
   ecore_idler_del(ty.backlog_view->release_idler);
   ty.backlog_view->release_idler = NULL;
   assert(BACKLOG_ROW_GET(&ty, 3)->cells[0].codepoint == 0);
   _ty_backlog_text(&ty, 3);
   assert(ty.backlog_view->release_idler);
   for (i = 0; (i < 1000) &&
        !backlog_store_page_ready(ty.backlog_store, head); i++)
     _ty_loop_run(0.01);
   _ty_loop_run(0.01);
   assert(_ty_view_mapped_count(&ty) == 0);
   _ty_test_shutdown(&ty);
   backlog_view_test_quiet_seconds_set(BACKLOG_QUIET_SECONDS);
   return 0;
}

/* Test: a resize of a quiet terminal, whose compressed head ends with a
 * line that wrapped, rejoins that line once. */
int
tytest_backlog_view_quiet_resize(void)
{
   const Termcell *cells;
   Termpty ty;
   ssize_t w = 0;
   int i;

   backlog_view_test_quiet_seconds_set(0.05);
   _ty_test_init(&ty, 80, 24);
   termpty_backlog_size_set(&ty, 0);
   termpty_backlog_size_set(&ty, 2000);
   _ty_padded_feed(&ty, 1, 100 + 23, 0);
   _ty_feed(&ty, "\033[2J\033[H");
   for (i = 0; i < 100; i++)
     _ty_feed(&ty, "w");
   _ty_feed(&ty, "\r\n");
   for (i = 0; i < 22; i++)
     _ty_feed(&ty, "z\r\n");
   termpty_backlog_follow(&ty);
   _ty_view_quiet_wait(&ty);
   _ty_head_compress(&ty);
   assert(_ty_view_mapped_count(&ty) == 0);
   assert(BACKLOG_ROW_GET(&ty, 1)->w == 80);
   assert(BACKLOG_ROW_GET(&ty, 1)->cells[79].att.autowrapped);

   termpty_resize(&ty, 120, 24);
   /* the whole line, once, scrolled back off the screen it fills */
   cells = termpty_cellrow_get(&ty, -1, &w);
   assert(cells && (w == 100) && (cells[99].codepoint == 'w'));
   assert(_ty_backlog_number(&ty, 2) == 100);
   _ty_backlog_rows_check(&ty);
   _ty_backlog_pages_check(&ty);
   _ty_test_shutdown(&ty);
   backlog_view_test_quiet_seconds_set(BACKLOG_QUIET_SECONDS);
   return 0;
}

/* Test: a line saved into a compressed head is read at once, along with
 * the newest entry before it, while the older entries read blank until the
 * thread restoring the head is done. */
int
tytest_backlog_view_restoring_reads(void)
{
   const char *mapped, *older;
   Termpty ty;
   uint32_t head;
   size_t size;
   int i;

   backlog_view_test_quiet_seconds_set(0.05);
   _ty_test_init(&ty, 80, 24);
   termpty_backlog_size_set(&ty, 0);
   termpty_backlog_size_set(&ty, 2000);
   _ty_padded_feed(&ty, 1, 100 + 23, 0);
   termpty_backlog_follow(&ty);
   _ty_view_quiet_wait(&ty);
   _ty_head_compress(&ty);
   head = _ty_store_head_id(&ty);

   /* 101 leaves the screen */
   _ty_padded_feed(&ty, 2000, 2000, 0);
   termpty_backlog_follow(&ty);
   assert(!backlog_store_page_ready(ty.backlog_store, head));
   assert(_ty_view_mapped_count(&ty) == 1);
   assert(_ty_backlog_number(&ty, 1) == 101);
   assert(_ty_backlog_number(&ty, 2) == 100);
   assert(_ty_backlog_text(&ty, 3)[0] == '\0');
   /* not even zeros of the mapping the thread writes to */
   mapped = (const char *)backlog_store_page_get(ty.backlog_store, head);
   size = backlog_store_page_map_size(ty.backlog_store, head);
   older = (const char *)BACKLOG_ROW_GET(&ty, 3)->cells;
   assert((older < mapped) || (older >= mapped + size));

   for (i = 0; (i < 1000) &&
        !backlog_store_page_ready(ty.backlog_store, head); i++)
     _ty_loop_run(0.01);
   assert(backlog_store_page_ready(ty.backlog_store, head));
   for (i = 1; i <= 101; i++)
     assert(_ty_backlog_number(&ty, i) == 102 - i);
   _ty_backlog_rows_check(&ty);
   _ty_test_shutdown(&ty);
   backlog_view_test_quiet_seconds_set(BACKLOG_QUIET_SECONDS);
   return 0;
}

/* Test: output that seals a quiet, compressed head within one follow: the
 * head's entries are taken in full, the newest no longer points at the copy
 * made when the head was let go of, and the old head comes back as the page
 * before the new short head. */
int
tytest_backlog_view_quiet_head_sealed(void)
{
   const Termcell *tail;
   BacklogView *view;
   Termpty ty;
   uint32_t old_head;
   int i;

   backlog_view_test_quiet_seconds_set(0.05);
   _ty_test_init(&ty, 80, 24);
   termpty_backlog_size_set(&ty, 0);
   /* 128 entries a page */
   termpty_backlog_size_set(&ty, 2000);
   view = ty.backlog_view;
   _ty_padded_feed(&ty, 1, 100 + 23, 0);
   termpty_backlog_follow(&ty);
   _ty_view_quiet_wait(&ty);
   _ty_head_compress(&ty);
   old_head = _ty_store_head_id(&ty);
   tail = BACKLOG_ROW_GET(&ty, 1)->cells;
   assert(tail == view->tail);

   /* 101 to 140 leave the screen: 28 fill the head, 12 start a new one */
   _ty_padded_feed(&ty, 124, 163, 0);
   termpty_backlog_follow(&ty);
   assert(_ty_store_head_id(&ty) == old_head + 1);
   assert(view->pages_count == 2);
   assert(!view->tail);
   assert(BACKLOG_ROW_GET(&ty, 1)->cells != tail);
   assert(termpty_backlog_length(&ty) == 140);
   _ty_backlog_rows_check(&ty);
   for (i = 1; i <= 12; i++)
     assert(_ty_backlog_number(&ty, i) == 141 - i);

   for (i = 0; (i < 1000) && !(view->pages[0].mapped &&
        backlog_store_page_ready(ty.backlog_store, old_head)); i++)
     _ty_loop_run(0.01);
   assert(view->pages[0].mapped && view->pages[1].mapped);
   for (i = 1; i <= 140; i++)
     assert(_ty_backlog_number(&ty, i) == 141 - i);
   _ty_backlog_rows_check(&ty);
   _ty_backlog_pages_check(&ty);
   _ty_test_shutdown(&ty);
   backlog_view_test_quiet_seconds_set(BACKLOG_QUIET_SECONDS);
   return 0;
}

/* Test: a terminal without the focus that keeps printing stays active even
 * though nothing reads its ring: its head is held, and not compressed. */
int
tytest_backlog_view_busy_unread(void)
{
   BacklogView *view;
   Termpty ty;
   uint32_t head;
   double now;
   int i;

   /* a line every fifth of the quiet delay */
   backlog_view_test_quiet_seconds_set(0.2);
   _ty_test_init(&ty, 80, 24);
   termpty_backlog_size_set(&ty, 0);
   termpty_backlog_size_set(&ty, 2000);
   _ty_padded_feed(&ty, 1, 50 + 23, 0);
   termpty_backlog_follow(&ty);
   view = ty.backlog_view;
   head = _ty_store_head_id(&ty);
   for (i = 0; i < 20; i++)
     {
        _ty_padded_feed(&ty, 100 + i, 100 + i, 0);
        _ty_loop_run(0.04);
        assert(backlog_view_active_get(view));
        assert(view->pages[view->pages_count - 1].mapped);
     }
   now = ecore_time_get();
   backlog_store_maintain(ty.backlog_store, now);
   backlog_store_maintain(ty.backlog_store, now + 3600.0);
   _ty_loop_run(0.01);
   assert(head == _ty_store_head_id(&ty));
   assert(backlog_store_page_ready(ty.backlog_store, head));

   /* once it stops, it goes quiet */
   _ty_view_quiet_wait(&ty);
   _ty_head_compress(&ty);
   _ty_test_shutdown(&ty);
   backlog_view_test_quiet_seconds_set(BACKLOG_QUIET_SECONDS);
   return 0;
}

/* Test: focusing a quiet terminal whose head is compressed starts its
 * restore at once, and the head ends mapped and ready without anything
 * being printed. */
int
tytest_backlog_view_focus_in_restores(void)
{
   BacklogView *view;
   Termpty ty;
   uint32_t head;
   int i;

   backlog_view_test_quiet_seconds_set(0.05);
   _ty_test_init(&ty, 80, 24);
   termpty_backlog_size_set(&ty, 0);
   termpty_backlog_size_set(&ty, 2000);
   _ty_padded_feed(&ty, 1, 100 + 23, 0);
   termpty_backlog_follow(&ty);
   view = ty.backlog_view;
   _ty_view_quiet_wait(&ty);
   _ty_head_compress(&ty);
   head = _ty_store_head_id(&ty);

   backlog_view_focus_set(view, EINA_TRUE);
   assert(backlog_view_active_get(view));
   assert(backlog_store_page_ready_from(ty.backlog_store, head) > 0);
   for (i = 0; (i < 1000) && !view->pages[view->pages_count - 1].mapped;
        i++)
     _ty_loop_run(0.01);
   assert(view->pages[view->pages_count - 1].mapped);
   assert(backlog_store_page_ready(ty.backlog_store, head));
   for (i = 1; i <= 100; i++)
     assert(_ty_backlog_number(&ty, i) == 101 - i);
   /* focused, it stays so */
   _ty_loop_run(0.2);
   assert(view->pages[view->pages_count - 1].mapped);
   _ty_test_shutdown(&ty);
   backlog_view_test_quiet_seconds_set(BACKLOG_QUIET_SECONDS);
   return 0;
}

/* Test: tymuxd's own view renders nothing, so even active at the bottom
 * with a short head it holds only the head: the compressed page before it
 * is neither held nor rebuilt, and the head is restored without waiting. */
int
tytest_backlog_view_daemon_short_head(void)
{
#if defined(__linux__)
   BacklogView *view;
   Termpty ty;
   uint32_t head;

   backlog_view_test_quiet_seconds_set(0.05);
   _ty_test_init(&ty, 80, 24);
   termpty_backlog_size_set(&ty, 0);
   termpty_backlog_store_backing_set(&ty, BACKLOG_STORE_MEMFD);
   /* 128 entries a page */
   termpty_backlog_size_set(&ty, 2000);
   ty.backlog_head_only = 1;
   view = ty.backlog_view;
   /* a head short of a screen, yet worth compressing */
   _ty_padded_feed(&ty, 1, 128 + 20 + 23, 0);
   termpty_backlog_follow(&ty);
   _ty_view_quiet_wait(&ty);
   _ty_head_compress(&ty);
   head = _ty_store_head_id(&ty);
   assert(view->pages_count == 2);
   assert(!backlog_store_page_ready(ty.backlog_store, head - 1));

   /* 149 leaves the screen */
   _ty_padded_feed(&ty, 2000, 2000, 0);
   termpty_backlog_follow(&ty);
   assert(backlog_view_active_get(view));
   assert(view->pages[1].mapped);
   assert(backlog_store_page_ready_from(ty.backlog_store, head) > 0);
   _ty_loop_run(0.01);
   assert(!view->pages[0].mapped);
   assert(!backlog_store_page_ready(ty.backlog_store, head - 1));
   assert(!backlog_store_page_map_size(ty.backlog_store, head - 1));
   _ty_test_shutdown(&ty);
   backlog_view_test_quiet_seconds_set(BACKLOG_QUIET_SECONDS);
#endif
   return 0;
}

/* Test: the focus of a terminal reaches its backlog view, and the views
 * made later: by a clear of the scrollback, a change of its size, or once
 * a pty that had none gets one. */
int
tytest_backlog_focus_kept(void)
{
   Termpty ty;

   _ty_test_init(&ty, 80, 24);
   termpty_backlog_size_set(&ty, 0);
   assert(!ty.backlog_view);
   termpty_backlog_focus_set(&ty, EINA_TRUE);

   termpty_backlog_size_set(&ty, 2000);
   assert(ty.backlog_view && ty.backlog_view->focused);
   _ty_padded_feed(&ty, 1, 100, 0);
   termpty_backlog_follow(&ty);
   termpty_clear_backlog(&ty);
   assert(ty.backlog_view && ty.backlog_view->focused);
   termpty_backlog_size_set(&ty, 4000);
   assert(ty.backlog_view && ty.backlog_view->focused);

   termpty_backlog_focus_set(&ty, EINA_FALSE);
   assert(!ty.backlog_view->focused);
   termpty_clear_backlog(&ty);
   assert(ty.backlog_view && !ty.backlog_view->focused);
   _ty_test_shutdown(&ty);
   return 0;
}

/* Test: a window that reaches compressed pages has them rebuilt on a
 * thread, rather than on the next read. */
int
tytest_backlog_view_local_prefetch(void)
{
   BacklogView *view;
   Termpty ty;
   uint32_t first;
   int len, i;

   _ty_test_init(&ty, 80, 24);
   termpty_backlog_size_set(&ty, 0);
   termpty_backlog_size_set(&ty, 2000);
   _ty_padded_feed(&ty, 1, 2023, 0);
   len = termpty_backlog_length(&ty);
   termpty_backlog_viewport_set(&ty, 0);
   _ty_backlog_settle(&ty);
   first = backlog_store_first_id(ty.backlog_store);
   view = ty.backlog_view;
   assert(!backlog_store_page_ready(ty.backlog_store, first + 5));

   /* the top of the viewport in page 7: read from it, page 6 is asked for
    * and rebuilt ahead */
   termpty_backlog_viewport_set(&ty, len - 7 * 128 - 10);
   assert(view->anchor_id == first + 7);
   assert(view->page_pending && (view->page_pending_id == first + 6));
   assert(!backlog_view_page_find(view, first + 6)->mapped);
   for (i = 0; i < 500 && view->page_pending; i++)
     _ty_loop_run(0.01);
   for (i = first + 5; i <= (int)first + 8; i++)
     assert(backlog_view_page_find(view, i)->mapped);
   assert(!backlog_view_page_find(view, first + 4)->mapped);
   _ty_backlog_ring_readable(&ty);

   _ty_test_shutdown(&ty);
   return 0;
}

/* Test: rows saved while a page is being rebuilt ahead, across the sealing
 * of the head, a line wrapped over it included, are read back as they were
 * written: the new head is followed at once, and the wrapped line stays one
 * entry. */
int
tytest_backlog_view_local_seal_pending(void)
{
   char wrapped[128];
   const Termsave *ts;
   BacklogView *view;
   Termpty ty;
   uint32_t first;
   int i, y;

   _ty_test_init(&ty, 80, 24);
   termpty_backlog_size_set(&ty, 0);
   termpty_backlog_size_set(&ty, 2000);
   _ty_padded_feed(&ty, 1, 2023, 0);
   termpty_backlog_viewport_set(&ty, 0);
   _ty_backlog_settle(&ty);
   first = backlog_store_first_id(ty.backlog_store);
   view = ty.backlog_view;
   termpty_backlog_viewport_set(&ty, termpty_backlog_length(&ty) - 7 * 128 -
                                10);
   assert(view->page_pending && (view->page_pending_id == first + 6));

   /* the head holds 80 entries: the 23 lines of the screen and 24 more,
    * then a line of two rows as its last entry, then the next ones open a
    * new page */
   assert(backlog_store_count(ty.backlog_store) == 16);
   _ty_padded_feed(&ty, 3000, 3023, 0);
   memset(wrapped, 'W', 100);
   strcpy(wrapped + 100, "\r\n");
   _ty_feed(&ty, wrapped);
   _ty_padded_feed(&ty, 4000, 4029, 0);
   assert(view->page_pending);
   assert(backlog_store_count(ty.backlog_store) == 17);

   /* 4000 to 4006 left the screen after it */
   assert(_ty_backlog_number(&ty, 1) == 4006);
   termpty_backlog_follow(&ty);
   for (y = 1; y <= 8; y++)
     {
        ts = BACKLOG_ROW_GET((&ty), y);
        assert(ts->cells && ts->cells[0].codepoint);
     }
   ts = BACKLOG_ROW_GET((&ty), 8);
   assert((ts->w == 100) && (ts->cells[0].codepoint == 'W') &&
          (ts->cells[99].codepoint == 'W'));
   assert(ts->page_id == first + 15);
   assert(BACKLOG_ROW_GET((&ty), 7)->page_id == first + 16);
   assert(_ty_backlog_number(&ty, 10) == 3023);
   for (i = 0; i < 500 && view->page_pending; i++)
     _ty_loop_run(0.01);
   _ty_backlog_rows_check(&ty);
   _ty_backlog_ring_readable(&ty);
   _ty_test_shutdown(&ty);
   return 0;
}

/* Test: a cell of the backlog read alone, as termio's hover does between a
 * read from the pty and the next render, is read from what the store holds
 * now: not from an entry of a page it evicted meanwhile, along with the
 * link its cells name. */
int
tytest_backlog_view_cell_follow(void)
{
   const Term_Link *link;
   const Termcell *cell;
   uint16_t link_id;
   ssize_t w = 0;
   Termpty ty;
   int len;

   _ty_test_init(&ty, 80, 24);
   termpty_backlog_size_set(&ty, 0);
   termpty_backlog_size_set(&ty, 64);
   _ty_numbers_feed(&ty, 1, 10 + 23, 10, 0);
   len = termpty_backlog_length(&ty);
   cell = termpty_cell_get(&ty, -(len - 10 + 1), 0);
   assert(cell && cell->att.link_id);
   link_id = cell->att.link_id;
   assert(termpty_cellrow_get(&ty, -1, &w));

   /* nothing reads the ring while the page of line 10 goes */
   _ty_numbers_feed(&ty, 34, 300, 0, 0);
   link = &ty.hl.links[link_id];
   assert(!link->url);
   cell = termpty_cell_get(&ty, -1, 0);
   assert(cell && !cell->att.link_id);
   assert(cell[0].codepoint == '2' && cell[1].codepoint == '7' &&
          cell[2].codepoint == '7');
   _ty_backlog_pages_check(&ty);

   _ty_test_shutdown(&ty);
   free(ty.hl.links);
   return 0;
}

/* Test: saving rows that seal pages starts the maintenance timer again,
 * even while nothing reads the ring. */
int
tytest_backlog_maintain_wake(void)
{
   Termpty ty;

   _ty_test_init(&ty, 80, 24);
   termpty_backlog_size_set(&ty, 0);
   termpty_backlog_size_set(&ty, 64);
   termpty_save_register(&ty);
   termpty_backlog_maintain_set(EINA_TRUE);
   assert(termpty_backlog_maintain_armed());
   /* nothing to do: it stops */
   _ty_loop_run(1.2);
   assert(!termpty_backlog_maintain_armed());

   _ty_padded_feed(&ty, 1, 200, 0);
   assert(termpty_backlog_maintain_armed());

   termpty_backlog_maintain_set(EINA_FALSE);
   termpty_save_unregister(&ty);
   _ty_test_shutdown(&ty);
   return 0;
}

/* Test: when the backlog shrinks under a terminal scrolled back, from
 * either end or by a page leaving the store, termio's scroll offset is
 * clamped by termpty_backscroll_adjust() to what is left. */
int
tytest_backlog_view_scroll_clamp(void)
{
   Termpty ty;
   int scroll;

   _ty_test_init(&ty, 80, 24);
   termpty_backlog_size_set(&ty, 0);
   termpty_backlog_size_set(&ty, 100);
   _ty_numbers_feed(&ty, 1, 100 + 23, 0, 0);
   assert(termpty_backlog_length(&ty) == 100);
   scroll = 100;
   termpty_backscroll_adjust(&ty, &scroll);
   assert(scroll == 100);

   assert(termpty_backlog_pop(&ty));
   termpty_backscroll_adjust(&ty, &scroll);
   assert(scroll == 99);

   /* 128 kept: the store evicts its oldest page of 64 */
   termpty_backlog_size_set(&ty, 128);
   _ty_numbers_feed(&ty, 200, 200 + 64 + 40, 0, 0);
   scroll = 1000;
   termpty_backscroll_adjust(&ty, &scroll);
   assert(scroll == termpty_backlog_length(&ty));
   assert(scroll <= 128);
   termpty_backlog_size_set(&ty, 64);
   scroll = 1000;
   termpty_backscroll_adjust(&ty, &scroll);
   assert(scroll == 64);

   _ty_test_shutdown(&ty);
   return 0;
}

#if defined(__linux__)
static int
_ty_fd_count(void)
{
   Eina_Iterator *it = eina_file_ls("/proc/self/fd");
   const char *name;
   int n = 0;

   assert(it);
   EINA_ITERATOR_FOREACH(it, name)
     {
        n++;
        eina_stringshare_del(name);
     }
   eina_iterator_free(it);
   return n;
}
#endif

/* Test: many terminals with a long scrollback hold no descriptor for it,
 * and compressing it gives back at least half of what it takes. */
int
tytest_backlog_store_anon_no_fd(void)
{
#if defined(__linux__)
   const int count = 50;
   Termpty *tys = calloc(count, sizeof(Termpty));
   size_t raw = 0, settled = 0;
   int fds, i;

   assert(tys);
   eina_init();
   ecore_init();
   fds = _ty_fd_count();
   for (i = 0; i < count; i++)
     {
        _ty_test_init(&tys[i], 80, 24);
        termpty_backlog_size_set(&tys[i], 0);
        termpty_backlog_size_set(&tys[i], 10000);
        _ty_numbers_feed(&tys[i], 1, 10023, 0, 0);
        termpty_backlog_viewport_set(&tys[i], 0);
        raw += backlog_store_memory_get(tys[i].backlog_store);
     }
   assert(_ty_fd_count() == fds);
   for (i = 0; i < count; i++)
     {
        _ty_backlog_settle(&tys[i]);
        settled += backlog_store_memory_get(tys[i].backlog_store);
     }
   assert(_ty_fd_count() == fds);
   assert(settled * 2 <= raw);
   for (i = 0; i < count; i++)
     _ty_test_shutdown(&tys[i]);
   free(tys);
   ecore_shutdown();
   eina_shutdown();
#endif
   return 0;
}

#endif /* BINARY_TYTEST */

#endif /* BINARY_TYFUZZ || BINARY_TYTEST */
