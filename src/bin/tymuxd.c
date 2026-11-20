#include "private.h"
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <Elementary.h>
#include <Emile.h>
#include "termpty.h"
#include "termsrv.h"
#include "backlog_store.h"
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
_cb_signal_exit(void *data EINA_UNUSED, int type EINA_UNUSED, void *event)
{
   Ecore_Event_Signal_Exit *ev = event;
   int exit_code = 128 + (ev ? ev->data.si_signo : SIGTERM);

   /* Tell every attached client the session ended, the same way it would
    * if the shell had exited on its own: without this a client only sees
    * its socket close (EOF, no EXIT), indistinguishable from a detach.
    * termd_tymux_free(), called after ecore_main_loop_begin() returns
    * below, still gives each client's queue - this EXIT included - a
    * bounded chance to reach the socket, and its termpty_free() still
    * SIGHUPs (then escalates against) the shell exactly as it always does
    * when this daemon shuts down. */
   termd_tymux_signal_exit(_tymux, exit_code);
   ecore_main_loop_quit();
   return ECORE_CALLBACK_DONE;
}

/* Raw scrollback pages each hold a memfd: keep three quarters of the
 * descriptors for the clients' sockets and everything else. */
static void
_fd_budget_set(void)
{
   struct rlimit rl;

   if (getrlimit(RLIMIT_NOFILE, &rl) < 0)
     {
        ERR("getrlimit: %s", strerror(errno));
        return;
     }
   if (rl.rlim_cur != RLIM_INFINITY)
     backlog_store_fd_budget_set(MIN(rl.rlim_cur / 4, UINT32_MAX));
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
   emile_init();
   termpty_init();
   _log_domain = eina_log_domain_register("tymuxd", NULL);
   if (_log_domain < 0)
     EINA_LOG_ERR("Could not create log domain 'tymuxd'");

   signal(SIGPIPE, SIG_IGN);
   _fd_budget_set();
   ecore_event_handler_add(ECORE_EVENT_SIGNAL_EXIT, _cb_signal_exit, NULL);

   if (termsrv_ensure_tymux_dir() < 0)
     {
        ERR("could not create the tymux directory: %s", strerror(errno));
        goto end;
     }
   _listen_fd = termsrv_listen_socket_new(name, &sa);
   if (_listen_fd < 0)
     {
        if (errno == EEXIST)
          fprintf(stderr, "tymuxd: '%s' is already running\n", name);
        else
          ERR("could not listen on '%s': %s", sa.sun_path, strerror(errno));
        goto end;
     }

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
   emile_shutdown();
   ecore_shutdown();
   eina_shutdown();
   return ret;
}
