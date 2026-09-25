#include "private.h"
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <Elementary.h>
#include "termpty.h"
#include "termsrv.h"
#include "termd_tymux.h"

int _log_domain = -1;

static TermDTymux *_tymux = NULL;
static int _listen_fd = -1;

static Eina_Bool
_cb_client_connect(void *data EINA_UNUSED,
                   Ecore_Fd_Handler *fd_handler EINA_UNUSED)
{
   int cfd = accept4(_listen_fd, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);

   if (cfd < 0)
     {
        if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
          ERR("accept: %s", strerror(errno));
        return ECORE_CALLBACK_RENEW;
     }
   termd_tymux_client_add(_tymux, cfd);
   return ECORE_CALLBACK_RENEW;
}

static Eina_Bool
_cb_signal_exit(void *data EINA_UNUSED, int type EINA_UNUSED,
                void *event EINA_UNUSED)
{
   ecore_main_loop_quit();
   return ECORE_CALLBACK_DONE;
}

/* Bind the listening socket at sa, unless a daemon is already serving it.
 * Returns the socket, or -1. */
static int
_listen_socket_new(const struct sockaddr_un *sa, const char *name)
{
   int fd;

   fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
   if (fd < 0)
     {
        ERR("socket: %s", strerror(errno));
        return -1;
     }
   if (connect(fd, (const struct sockaddr *)sa, sizeof(*sa)) == 0)
     {
        fprintf(stderr, "tymuxd: '%s' is already running\n", name);
        close(fd);
        return -1;
     }
   /* left behind by a daemon that did not exit cleanly */
   if (errno == ECONNREFUSED)
     unlink(sa->sun_path);
   close(fd);

   fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
   if (fd < 0)
     {
        ERR("socket: %s", strerror(errno));
        return -1;
     }
   if (bind(fd, (const struct sockaddr *)sa, sizeof(*sa)) < 0)
     {
        ERR("bind '%s': %s", sa->sun_path, strerror(errno));
        close(fd);
        return -1;
     }
   if (listen(fd, 8) < 0)
     {
        ERR("listen: %s", strerror(errno));
        unlink(sa->sun_path);
        close(fd);
        return -1;
     }
   return fd;
}

int
main(int argc, char **argv)
{
   struct sockaddr_un sa = { .sun_family = AF_UNIX };
   Ecore_Fd_Handler *listen_handler = NULL;
   const char *name;
   int ret = 1;

   if (argc != 2 || termsrv_name_check(argv[1]) < 0)
     {
        fprintf(stderr, "Usage: tymuxd <name>\n"
                "Runs a shell in the background for tymux(1).\n");
        return 1;
     }
   name = argv[1];

   eina_init();
   /* no use for power/timezone/D-Bus system monitoring in a headless daemon
    * hosting a shell */
   ecore_app_no_system_modules();
   ecore_init();
   termpty_init();
   _log_domain = eina_log_domain_register("tymuxd", NULL);
   if (_log_domain < 0)
     EINA_LOG_ERR("Could not create log domain 'tymuxd'");

   signal(SIGPIPE, SIG_IGN);
   ecore_event_handler_add(ECORE_EVENT_SIGNAL_EXIT, _cb_signal_exit, NULL);

   if (termsrv_ensure_tymux_dir() < 0)
     {
        ERR("could not create the tymux directory: %s", strerror(errno));
        goto end;
     }
   if (termsrv_socket_path(name, sa.sun_path, sizeof(sa.sun_path)) < 0)
     {
        ERR("socket path too long for '%s'", name);
        goto end;
     }
   _listen_fd = _listen_socket_new(&sa, name);
   if (_listen_fd < 0)
     goto end;

   setenv("TYMUX_NAME", name, 1);
   _tymux = termd_tymux_new(name, NULL);
   if (!_tymux)
     goto end;

   listen_handler = ecore_main_fd_handler_add(_listen_fd, ECORE_FD_READ,
                                              _cb_client_connect, NULL,
                                              NULL, NULL);
   if (!listen_handler)
     goto end;

   ecore_main_loop_begin();
   ret = 0;

end:
   if (listen_handler)
     ecore_main_fd_handler_del(listen_handler);
   if (_listen_fd >= 0)
     {
        close(_listen_fd);
        unlink(sa.sun_path);
     }
   termd_tymux_free(_tymux);
   if (_log_domain >= 0)
     eina_log_domain_unregister(_log_domain);
   termpty_shutdown();
   ecore_shutdown();
   eina_shutdown();
   return ret;
}
