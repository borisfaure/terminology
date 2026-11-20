/* Throughput benchmark for tymuxd.
 *
 * Starts a tymuxd, attaches to it and has its shell print the numbers from 1
 * to LINES, then measures the time until the shell exits. This covers what
 * the daemon does for every byte the shell prints: parsing it, publishing
 * the screen and notifying the client, which only counts the notifications.
 *
 * By default the numbers come from seq(1), in large writes. With -l, the
 * shell prints them one write per line, like an interactive program would.
 */
#include "private.h"
#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <Eina.h>
#include <Ecore.h>
#include <Ecore_File.h>
#include "config.h"
#include "termsrv.h"

#define DEFAULT_ITERATIONS 5
#define DEFAULT_LINES      100000
#define DAEMON_SCROLLBACK  10000

typedef struct
{
   double seconds;
   long   notifies;
} Run;

int _log_domain = -1;

/* config_save() has nobody to tell here. */
void
main_config_sync(const Config *config EINA_UNUSED)
{
}

static char _config_home[] = "/tmp/tybenchd-XXXXXX";
static bool _config_home_made = false;

/* The daemon reads its scrollback from the Terminology config: give it a
 * private one, so the numbers do not depend on the user's settings. */
static int
_config_home_pin(void)
{
   Config *config;
   int level = eina_log_domain_registered_level_get(_log_domain);

   if (!mkdtemp(_config_home))
     return -1;
   _config_home_made = true;
   setenv("XDG_CONFIG_HOME", _config_home, 1);
   config_init();
   /* the color scheme lookup of config_new() finds no theme data in a build
    * tree, and does not matter here */
   eina_log_domain_level_set("tybenchd", EINA_LOG_LEVEL_CRITICAL);
   config = config_new();
   eina_log_domain_level_set("tybenchd", level);
   if (config)
     {
        config->scrollback = DAEMON_SCROLLBACK;
        config_save(config);
        config_del(config);
     }
   config_shutdown();
   return 0;
}

static double
_now(void)
{
   struct timespec ts;

   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

/* Watches the daemon's socket for the run in progress: NOTIFY messages are
 * counted, EXIT ends the run successfully, and 60s without any message ends
 * it as a failure (a daemon that hung would otherwise wait forever). */
typedef struct
{
   Run          *run;
   int           sock;
   TermSrvReader reader;
   Ecore_Timer  *timeout;
   Eina_Bool     ok;
} Bench_Watch;

static Eina_Bool
_cb_timeout(void *data)
{
   Bench_Watch *watch = data;

   fprintf(stderr, "tybenchd: no answer from tymuxd\n");
   watch->timeout = NULL;
   ecore_main_loop_quit();
   return ECORE_CALLBACK_CANCEL;
}

static Eina_Bool
_cb_fd(void *data, Ecore_Fd_Handler *fdh __attribute__((unused)))
{
   Bench_Watch *watch = data;
   void *payload;
   uint32_t size;
   int type = 0;

   ecore_timer_reset(watch->timeout);
   /* _run() deletes the handler once the loop is done */
   if (termsrv_reader_fill(&watch->reader, watch->sock) < 0)
     {
        ecore_main_loop_quit();
        return ECORE_CALLBACK_RENEW;
     }
   while ((type = termsrv_reader_next(&watch->reader, &payload, &size)) > 0)
     {
        free(payload);
        if (type == TSRV_MSG_NOTIFY)
          watch->run->notifies++;
        else if (type == TSRV_MSG_EXIT)
          {
             watch->ok = EINA_TRUE;
             ecore_main_loop_quit();
             return ECORE_CALLBACK_RENEW;
          }
     }
   if (type < 0 || watch->reader.eof)
     ecore_main_loop_quit();
   return ECORE_CALLBACK_RENEW;
}

static int
_run(const char *name, const char *cmd, Run *run)
{
   TermSrvMsgAttached attached;
   Bench_Watch watch = { .run = run, .ok = EINA_FALSE };
   Ecore_Fd_Handler *fdh;
   int sock, shm_fd;
   double start;
   int ret = -1;

   if (termsrv_daemon_spawn(name) < 0)
     {
        fprintf(stderr, "tybenchd: could not start tymuxd\n");
        return -1;
     }
   sock = termsrv_connect(name);
   if (sock < 0)
     return -1;
   if (termsrv_msg_send(sock, TSRV_MSG_ATTACH, NULL, 0) < 0 ||
       termsrv_recv_attached(sock, &shm_fd, &attached) < 0)
     goto end;
   close(shm_fd);

   run->notifies = 0;
   start = _now();
   if (termsrv_msg_send(sock, TSRV_MSG_INPUT, cmd, strlen(cmd)) < 0)
     goto end;

   watch.sock = sock;
   watch.timeout = ecore_timer_add(60.0, _cb_timeout, &watch);
   fdh = ecore_main_fd_handler_add(sock, ECORE_FD_READ | ECORE_FD_ERROR,
                                   _cb_fd, &watch, NULL, NULL);
   ecore_main_loop_begin();
   ecore_main_fd_handler_del(fdh);
   if (watch.timeout)
     ecore_timer_del(watch.timeout);
   if (!watch.ok)
     goto end;

   run->seconds = _now() - start;
   ret = 0;

end:
   if (ret < 0)
     termsrv_daemon_kill(sock);
   termsrv_reader_clear(&watch.reader);
   close(sock);
   return ret;
}

static int
_cmp_run(const void *a, const void *b)
{
   double sa = ((const Run *)a)->seconds, sb = ((const Run *)b)->seconds;

   return (sa > sb) - (sa < sb);
}

static int
_main(int argc, char **argv)
{
   long iterations = DEFAULT_ITERATIONS, lines = DEFAULT_LINES;
   long bytes = 0, n, i;
   char name[TERMSRV_NAME_MAX + 1];
   char cmd[128];
   bool line_by_line = false;
   Run *runs;
   int opt;

   while ((opt = getopt(argc, argv, "i:lh")) != -1)
     {
        switch (opt)
          {
           case 'i':
              iterations = strtol(optarg, NULL, 10);
              break;
           case 'l':
              line_by_line = true;
              break;
           default:
              fprintf(stderr, "Usage: %s [-i ITERATIONS] [-l] [LINES]\n",
                      argv[0]);
              return opt == 'h' ? 0 : 1;
          }
     }
   if (optind < argc)
     lines = strtol(argv[optind], NULL, 10);
   if (iterations <= 0 || lines <= 0)
     {
        fprintf(stderr, "tybenchd: invalid arguments\n");
        return 1;
     }
   runs = calloc(iterations, sizeof(Run));
   if (!runs)
     return 1;

   signal(SIGPIPE, SIG_IGN);
   /* a plain shell: the startup files of the user's shell are not what is
    * measured */
   setenv("SHELL", "/bin/sh", 1);
   if (_config_home_pin() < 0)
     {
        perror("tybenchd");
        free(runs);
        return 1;
     }
   if (termsrv_ensure_tymux_dir() < 0)
     {
        perror("tybenchd");
        return 1;
     }

   if (line_by_line)
     snprintf(cmd, sizeof(cmd),
              "i=1; while [ $i -le %ld ]; do echo $i; i=$((i+1)); done; exit\n",
              lines);
   else
     snprintf(cmd, sizeof(cmd), "seq 1 %ld; exit\n", lines);
   for (n = 1; n <= lines; n *= 10)
     bytes += (lines - n + 1);
   bytes += lines;

   for (i = 0; i < iterations; i++)
     {
        snprintf(name, sizeof(name), "tybenchd-%d-%ld", (int)getpid(), i);
        if (_run(name, cmd, &runs[i]) < 0)
          {
             free(runs);
             return 1;
          }
        printf("run %ld: %.3f s, %.1f MB/s, %ld notifications\n", i + 1,
               runs[i].seconds, bytes / runs[i].seconds / 1e6,
               runs[i].notifies);
     }
   qsort(runs, iterations, sizeof(Run), _cmp_run);
   printf("%s1 to %ld (%ld bytes): median %.3f s, %.1f MB/s,"
          " %ld notifications\n", line_by_line ? "line by line, " : "",
          lines, bytes,
          runs[iterations / 2].seconds,
          bytes / runs[iterations / 2].seconds / 1e6,
          runs[iterations / 2].notifies);
   free(runs);
   return 0;
}

int
main(int argc, char **argv)
{
   int ret;

   eina_init();
   /* no use for power/timezone/D-Bus system monitoring in a benchmark */
   ecore_app_no_system_modules();
   ecore_init();
   _log_domain = eina_log_domain_register("tybenchd", NULL);
   ret = _main(argc, argv);
   if (_config_home_made)
     ecore_file_recursive_rm(_config_home);
   ecore_shutdown();
   eina_shutdown();
   return ret;
}
