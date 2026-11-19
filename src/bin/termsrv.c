#include "private.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sched.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <Eina.h>
#include "termsrv.h"

static const char *
_runtime_dir_get(void)
{
   const char *dir = getenv("XDG_RUNTIME_DIR");

   return (dir && *dir) ? dir : "/tmp";
}

void
termsrv_shm_write_begin(TermSrvShmHeader *shm)
{
   uint64_t seq = atomic_load_explicit(&shm->write_seq, memory_order_relaxed);

   atomic_store_explicit(&shm->write_seq, seq + 1, memory_order_relaxed);
   /* readers seeing any of the frame's data see write_seq odd */
   atomic_thread_fence(memory_order_release);
}

uint64_t
termsrv_shm_write_end(TermSrvShmHeader *shm)
{
   uint64_t seq = atomic_load_explicit(&shm->write_seq, memory_order_relaxed);

   /* readers seeing the even value see all of the frame's data */
   atomic_store_explicit(&shm->write_seq, seq + 1, memory_order_release);
   return seq + 1;
}

int
termsrv_shm_read(const TermSrvShmHeader *shm, TermSrvFrame *frame,
                 TermSrvCell *cells, size_t capacity)
{
   int attempt;

   for (attempt = 0; attempt < 100; attempt++)
     {
        uint64_t seq;
        bool valid, fits;

        seq = atomic_load_explicit(&shm->write_seq, memory_order_acquire);
        if (seq & 1)
          {
             sched_yield();
             continue;
          }
        frame->seq = seq;
        frame->cols = shm->cols;
        frame->rows = shm->rows;
        frame->cursor_x = shm->cursor_x;
        frame->cursor_y = shm->cursor_y;
        frame->cursor_visible = shm->cursor_visible;
        valid = frame->cols > 0 && frame->cols <= TERMSRV_MAX_COLS &&
           frame->rows > 0 && frame->rows <= TERMSRV_MAX_ROWS;
        fits = valid && (size_t)frame->cols * frame->rows <= capacity;
        if (fits)
          memcpy(cells, TERMSRV_SHM_CELLS(shm),
                 frame->cols * frame->rows * sizeof(TermSrvCell));
        /* the copies above are done before write_seq is checked again */
        atomic_thread_fence(memory_order_acquire);
        if (atomic_load_explicit(&shm->write_seq, memory_order_relaxed) != seq)
          continue;
        return valid ? !fits : -1;
     }
   return -1;
}

int
termsrv_name_check(const char *name)
{
   if (!name || !name[0] || name[0] == '-')
     return -1;
   if (strlen(name) > TERMSRV_NAME_MAX || strchr(name, '/'))
     return -1;
   return 0;
}

int
termsrv_tymux_dir(char *buf, size_t bufsz)
{
   int n = snprintf(buf, bufsz, "%s/terminology/tymux", _runtime_dir_get());

   return (n > 0 && (size_t)n < bufsz) ? 0 : -1;
}

int
termsrv_socket_path(const char *name, char *buf, size_t bufsz)
{
   int n;

   if (termsrv_name_check(name) < 0)
     return -1;
   n = snprintf(buf, bufsz, "%s/terminology/tymux/%s.sock",
                _runtime_dir_get(), name);
   return (n > 0 && (size_t)n < bufsz) ? 0 : -1;
}

/* With XDG_RUNTIME_DIR unset, the directories live in /tmp where another
 * user may have created them first to intercept the sockets. */
static int
_private_dir_ensure(const char *path, mode_t forbidden_mode)
{
   struct stat st;

   if (mkdir(path, 0700) < 0 && errno != EEXIST)
     return -1;
   if (lstat(path, &st) < 0)
     return -1;
   if (!S_ISDIR(st.st_mode) || st.st_uid != getuid() ||
       (st.st_mode & forbidden_mode))
     {
        errno = EPERM;
        return -1;
     }
   return 0;
}

int
termsrv_ensure_tymux_dir(void)
{
   char buf[4096];
   int n;

   n = snprintf(buf, sizeof(buf), "%s/terminology", _runtime_dir_get());
   if (n < 0 || (size_t)n >= sizeof(buf))
     {
        errno = ENAMETOOLONG;
        return -1;
     }
   if (_private_dir_ensure(buf, S_IWGRP | S_IWOTH) < 0)
     return -1;
   if (termsrv_tymux_dir(buf, sizeof(buf)) < 0)
     {
        errno = ENAMETOOLONG;
        return -1;
     }
   return _private_dir_ensure(buf, S_IRWXG | S_IRWXO);
}

int
termsrv_connect(const char *name)
{
   struct sockaddr_un sa = { .sun_family = AF_UNIX };
   int fd;

   if (termsrv_socket_path(name, sa.sun_path, sizeof(sa.sun_path)) < 0)
     {
        errno = EINVAL;
        return -1;
     }
   fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
   if (fd < 0)
     return -1;
   if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0)
     {
        int err = errno;

        if (err == ECONNREFUSED)
          unlink(sa.sun_path);
        close(fd);
        errno = err;
        return -1;
     }
   return fd;
}

int
termsrv_listen_socket_new(const char *name, struct sockaddr_un *sa)
{
   char tmp[sizeof(sa->sun_path)];
   struct sockaddr_un sa_tmp = { .sun_family = AF_UNIX };
   int fd, probe, n, err;

   if (termsrv_socket_path(name, sa->sun_path, sizeof(sa->sun_path)) < 0)
     {
        errno = EINVAL;
        return -1;
     }
   /* the temporary name carries our pid: a file left behind by a dead
    * daemon with the same name cannot be ours */
   n = snprintf(tmp, sizeof(tmp), "%s.%ld.tmp", sa->sun_path, (long)getpid());
   if (n < 0 || (size_t)n >= sizeof(tmp))
     {
        errno = ENAMETOOLONG;
        return -1;
     }
   memcpy(sa_tmp.sun_path, tmp, (size_t)n + 1);

   unlink(tmp);
   fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
   if (fd < 0)
     return -1;
   if (bind(fd, (struct sockaddr *)&sa_tmp, sizeof(sa_tmp)) < 0)
     goto err;
   if (listen(fd, 8) < 0)
     goto err;
   /* link() fails with EEXIST when the final path is taken, atomically:
    * it lands only once the socket accepts, never between bind() and
    * listen(), the window in which a peer would unlink it as stale */
   for (;;)
     {
        if (link(tmp, sa->sun_path) == 0)
          break;
        if (errno != EEXIST)
          goto err;
        probe = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (probe < 0)
          goto err;
        if (connect(probe, (struct sockaddr *)sa, sizeof(*sa)) == 0)
          {
             close(probe);
             errno = EEXIST;
             goto err;
          }
        err = errno;
        close(probe);
        if (err == ECONNREFUSED)
          {
             /* left behind by a daemon that did not exit cleanly */
             unlink(sa->sun_path);
             continue;
          }
        errno = err;
        goto err;
     }
   unlink(tmp);
   return fd;

err:
   err = errno;
   unlink(tmp);
   close(fd);
   errno = err;
   return -1;
}

/* SO_PEERPIDFD and pidfd_send_signal() are Linux 6.5 and 5.1 additions that
 * only the headers of a recent enough libc define, and whose numbers differ
 * between architectures. */
#if defined(SO_PEERPIDFD) && defined(SYS_pidfd_send_signal)
# define TERMSRV_PIDFD 1
#endif

/* A pid of 0 or 1 is never signaled: kill(0, ...) would hit our own process
 * group, and 0 is what a process in another PID namespace shows up as. kill()
 * can name another process if the daemon exited and its number was reused. */
static int
_sigterm_pid_send(pid_t pid)
{
   if (pid <= 1)
     {
        errno = ESRCH;
        return -1;
     }
   return kill(pid, SIGTERM);
}

pid_t
termsrv_daemon_pid(int sock)
{
   struct ucred cred;
   socklen_t cred_len = sizeof(cred);

   if (getsockopt(sock, SOL_SOCKET, SO_PEERCRED, &cred, &cred_len) < 0)
     return -1;
   if (cred.uid != getuid())
     {
        errno = EPERM;
        return -1;
     }
   return cred.pid;
}

int
termsrv_daemon_kill(int sock)
{
   pid_t pid = termsrv_daemon_pid(sock);

   if (pid < 0)
     return -1;
#if defined(TERMSRV_PIDFD)
   {
      /* The kernel resolves the pidfd from the same record as SO_PEERCRED,
       * so it cannot name a process that reused the pid. Only a kernel
       * that does not know the option, or the syscall, falls back to the
       * pid: any other failure is the caller's to see. */
      int pidfd = -1, ret, err;
      socklen_t cred_len = sizeof(pidfd);

      if (getsockopt(sock, SOL_SOCKET, SO_PEERPIDFD, &pidfd, &cred_len) < 0)
        {
           if (errno != ENOPROTOOPT && errno != EOPNOTSUPP)
             return -1;
        }
      else
        {
           ret = (int)syscall(SYS_pidfd_send_signal, pidfd, SIGTERM, NULL, 0);
           err = errno;
           close(pidfd);
           if (ret == 0 || err != ENOSYS)
             {
                errno = err;
                return ret;
             }
        }
   }
#endif
   return _sigterm_pid_send(pid);
}

static void
_daemon_exec(const char *name)
{
   char path[PATH_MAX];
   ssize_t len;
   char *slash;

   len = readlink("/proc/self/exe", path, sizeof(path) - 1);
   if (len > 0)
     {
        path[len] = '\0';
        slash = strrchr(path, '/');
        if (slash && (size_t)(slash - path) + sizeof("/tymuxd") <= sizeof(path))
          {
             strcpy(slash, "/tymuxd");
             execl(path, "tymuxd", name, (char *)NULL);
          }
     }
   execlp("tymuxd", "tymuxd", name, (char *)NULL);
}

int
termsrv_daemon_spawn(const char *name)
{
   const struct timespec delay = { .tv_sec = 0, .tv_nsec = 10 * 1000 * 1000 };
   pid_t pid;
   int i;

   pid = fork();
   if (pid < 0)
     return -1;
   if (pid == 0)
     {
        int devnull;

        /* fork again so that the daemon is not our child: it neither
         * becomes a zombie nor gets our terminal back */
        setsid();
        pid = fork();
        if (pid != 0)
          _exit(pid < 0);
        devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0)
          {
             dup2(devnull, STDIN_FILENO);
             dup2(devnull, STDOUT_FILENO);
             dup2(devnull, STDERR_FILENO);
             if (devnull > STDERR_FILENO)
               close(devnull);
          }
        _daemon_exec(name);
        _exit(127);
     }
   waitpid(pid, NULL, 0);

   for (i = 0; i < 1000; i++)
     {
        int fd;

        nanosleep(&delay, NULL);
        fd = termsrv_connect(name);
        if (fd >= 0)
          {
             close(fd);
             return 0;
          }
     }
   return -1;
}

int
termsrv_attach_mode_parse(const void *payload, uint32_t size,
                          TermSrvAttachMode *mode)
{
   uint8_t m;

   if (size == 0)
     {
        *mode = TSRV_ATTACH_HIJACK;
        return 0;
     }
   if (!payload || size != 1)
     return -1;
   m = *(const uint8_t *)payload;
   switch (m)
     {
      case TSRV_ATTACH_HIJACK:
      case TSRV_ATTACH_SHARED:
      case TSRV_ATTACH_READONLY:
         *mode = m;
         return 0;
      default:
         return -1;
     }
}

/* Blocking sockets may still return short counts when a signal handler
 * interrupts a transfer, so keep going until everything went through. */
static int
_sendmsg_all(int fd, struct msghdr *msg)
{
   size_t left = 0;
   size_t i;

   for (i = 0; i < msg->msg_iovlen; i++)
     left += msg->msg_iov[i].iov_len;

   while (left > 0)
     {
        ssize_t n = sendmsg(fd, msg, MSG_NOSIGNAL);

        if (n < 0)
          {
             if (errno == EINTR)
               continue;
             return -1;
          }
        left -= (size_t)n;
        /* ancillary data goes with the first byte only */
        msg->msg_control = NULL;
        msg->msg_controllen = 0;
        while (msg->msg_iovlen > 0 && (size_t)n >= msg->msg_iov->iov_len)
          {
             n -= (ssize_t)msg->msg_iov->iov_len;
             msg->msg_iov++;
             msg->msg_iovlen--;
          }
        if (msg->msg_iovlen > 0)
          {
             msg->msg_iov->iov_base = (char *)msg->msg_iov->iov_base + n;
             msg->msg_iov->iov_len -= (size_t)n;
          }
     }
   return 0;
}

static int
_recv_all(int fd, void *buf, size_t len)
{
   size_t got = 0;

   while (got < len)
     {
        ssize_t n = recv(fd, (char *)buf + got, len - got, MSG_WAITALL);

        if (n == 0)
          return -1;
        if (n < 0)
          {
             if (errno == EINTR)
               continue;
             return -1;
          }
        got += (size_t)n;
     }
   return 0;
}

int
termsrv_msg_send_fd(int fd, TermSrvMsgType type,
                    const void *payload, uint32_t size, int pass_fd)
{
   TermSrvMsgHdr hdr = { .type = type, .size = payload ? size : 0 };
   struct iovec iov[2] = {
        { .iov_base = &hdr, .iov_len = sizeof(hdr) },
        { .iov_base = (void *)payload, .iov_len = hdr.size },
   };
   union {
      char buf[CMSG_SPACE(sizeof(int))];
      struct cmsghdr align;
   } control;
   struct msghdr msg = { .msg_iov = iov, .msg_iovlen = hdr.size ? 2 : 1 };

   if (pass_fd >= 0)
     {
        struct cmsghdr *cm;

        memset(&control, 0, sizeof(control));
        msg.msg_control = control.buf;
        msg.msg_controllen = sizeof(control.buf);
        cm = CMSG_FIRSTHDR(&msg);
        cm->cmsg_level = SOL_SOCKET;
        cm->cmsg_type = SCM_RIGHTS;
        cm->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(cm), &pass_fd, sizeof(int));
     }
   return _sendmsg_all(fd, &msg);
}

int
termsrv_msg_send(int fd, TermSrvMsgType type,
                 const void *payload, uint32_t size)
{
   return termsrv_msg_send_fd(fd, type, payload, size, -1);
}

int
termsrv_backlog_line_append(void *buf, uint32_t bufsz, uint32_t *off,
                            uint32_t cols, const TermSrvCell *cells)
{
   uint64_t need = (uint64_t)sizeof(cols) + (uint64_t)cols * sizeof(*cells);

   if (*off > bufsz || need > (uint64_t)(bufsz - *off))
     return -1;
   memcpy((unsigned char *)buf + *off, &cols, sizeof(cols));
   *off += sizeof(cols);
   memcpy((unsigned char *)buf + *off, cells, cols * sizeof(*cells));
   *off += cols * sizeof(*cells);
   return 0;
}

int
termsrv_backlog_line_next(const void *payload, uint32_t size,
                          uint32_t *off, uint32_t *cols_out,
                          const TermSrvCell **cells_out)
{
   uint32_t cols;
   uint64_t need;

   if (*off == size)
     return 0;
   if (*off > size || size - *off < sizeof(cols))
     return -1;
   memcpy(&cols, (const unsigned char *)payload + *off, sizeof(cols));
   need = (uint64_t)sizeof(cols) + (uint64_t)cols * sizeof(TermSrvCell);
   if (need > (uint64_t)(size - *off))
     return -1;
   *cols_out = cols;
   *cells_out = (const TermSrvCell *)
      ((const unsigned char *)payload + *off + sizeof(cols));
   *off += (uint32_t)need;
   return 1;
}

int
termsrv_backlog_map_page_append(void *buf, uint32_t bufsz, uint32_t *off,
                                uint32_t page_id, uint32_t num_entries,
                                const _Atomic uint32_t *widths)
{
   uint64_t need = 2 * sizeof(uint32_t) +
      (uint64_t)num_entries * sizeof(uint32_t);
   unsigned char *out = buf;
   uint32_t i;

   if (num_entries > TERMSRV_BACKLOG_PAGE_ENTRIES ||
       *off > bufsz || need > (uint64_t)(bufsz - *off))
     return -1;
   memcpy(out + *off, &page_id, sizeof(page_id));
   memcpy(out + *off + sizeof(page_id), &num_entries, sizeof(num_entries));
   *off += 2 * sizeof(uint32_t);
   for (i = 0; i < num_entries; i++)
     {
        uint32_t w = atomic_load_explicit(&widths[i], memory_order_relaxed);

        memcpy(out + *off, &w, sizeof(w));
        *off += sizeof(w);
     }
   return 0;
}

int
termsrv_backlog_map_page_next(const void *payload, uint32_t size,
                              uint32_t *off, uint32_t *page_id,
                              uint32_t *num_entries, const uint32_t **widths)
{
   const unsigned char *in = payload;
   uint32_t count;

   if (*off == size)
     return 0;
   if (*off > size || size - *off < 2 * sizeof(uint32_t))
     return -1;
   memcpy(&count, in + *off + sizeof(uint32_t), sizeof(count));
   if (count > TERMSRV_BACKLOG_PAGE_ENTRIES ||
       (uint64_t)count * sizeof(uint32_t) >
       (uint64_t)(size - *off - 2 * sizeof(uint32_t)))
     return -1;
   memcpy(page_id, in + *off, sizeof(*page_id));
   *num_entries = count;
   *widths = (const uint32_t *)(in + *off + 2 * sizeof(uint32_t));
   *off += 2 * sizeof(uint32_t) + count * (uint32_t)sizeof(uint32_t);
   return 1;
}

/* What one call reads at most, so that a fast peer cannot keep the other
 * end busy */
#define READER_FILL_MAX (4 * (TERMSRV_MAX_MSG_PAYLOAD + sizeof(TermSrvMsgHdr)))

/* Queue the file descriptor that came with a read ending at stream offset
 * end. Returns -1 if it was not exactly one descriptor, or on allocation
 * failure. */
static int
_reader_fd_queue(TermSrvReader *reader, struct msghdr *msg, uint64_t end)
{
   struct cmsghdr *cm;
   int fd = -1;
   int ret = 0;

   for (cm = CMSG_FIRSTHDR(msg); cm; cm = CMSG_NXTHDR(msg, cm))
     {
        size_t i, count;
        unsigned char *data = CMSG_DATA(cm);

        if (cm->cmsg_level != SOL_SOCKET || cm->cmsg_type != SCM_RIGHTS)
          continue;
        count = (cm->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        for (i = 0; i < count; i++)
          {
             int got;

             memcpy(&got, data + i * sizeof(int), sizeof(int));
             if (fd < 0)
               fd = got;
             else
               {
                  close(got);
                  ret = -1;
               }
          }
     }
   if (msg->msg_flags & MSG_CTRUNC)
     ret = -1;
   if (fd < 0)
     return ret;
   if (ret < 0 || reader->fds_count >= TERMSRV_READER_FDS_MAX)
     {
        close(fd);
        return -1;
     }
   if (reader->fds_count == reader->fds_cap)
     {
        unsigned int cap = reader->fds_cap ? reader->fds_cap * 2 : 4;
        void *fds = realloc(reader->fds, cap * sizeof(*reader->fds));

        if (!fds)
          {
             close(fd);
             return -1;
          }
        reader->fds = fds;
        reader->fds_cap = cap;
     }
   reader->fds[reader->fds_count].fd = fd;
   reader->fds[reader->fds_count].end = end;
   reader->fds_count++;
   return 0;
}

int
termsrv_reader_fill(TermSrvReader *reader, int fd)
{
   Eina_Binbuf *buf = reader->buf;
   size_t got = 0;

   if (!buf)
     {
        buf = eina_binbuf_new();
        EINA_SAFETY_ON_NULL_RETURN_VAL(buf, -1);
        reader->buf = buf;
     }
   if (reader->start > 0)
     {
        eina_binbuf_remove(buf, 0, reader->start);
        reader->base += reader->start;
        reader->start = 0;
     }
   while (got < READER_FILL_MAX)
     {
        unsigned char chunk[4096];
        struct iovec iov = { .iov_base = chunk, .iov_len = sizeof(chunk) };
        union {
           char buf[CMSG_SPACE(sizeof(int))];
           struct cmsghdr align;
        } control;
        struct msghdr msg = {
             .msg_iov = &iov,
             .msg_iovlen = 1,
             .msg_control = control.buf,
             .msg_controllen = sizeof(control.buf),
        };
        ssize_t n;

        /* leave the rest in the socket until the caller has consumed the
         * messages that own these descriptors */
        if (reader->fds_count >= TERMSRV_READER_FDS_MAX)
          return 0;
        n = recvmsg(fd, &msg, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
        if (n == 0)
          {
             reader->eof = 1;
             return 0;
          }
        if (n < 0)
          {
             if (errno == EINTR)
               continue;
             if (errno == EAGAIN || errno == EWOULDBLOCK)
               return 0;
             return -1;
          }
        if (!eina_binbuf_append_length(buf, chunk, (size_t)n))
          return -1;
        got += (size_t)n;
        /* the descriptor goes with the message that has the last header
         * starting before the end of this read */
        if (msg.msg_controllen > 0 &&
            _reader_fd_queue(reader, &msg,
                             reader->base + eina_binbuf_length_get(buf)) < 0)
          return -1;
     }
   return 0;
}

int
termsrv_reader_next_fd(TermSrvReader *reader,
                       void **payload_out, uint32_t *size_out, int *fd_out)
{
   Eina_Binbuf *buf = reader->buf;
   size_t len = buf ? eina_binbuf_length_get(buf) : 0;
   size_t avail = len - reader->start;
   const unsigned char *data;
   TermSrvMsgHdr hdr;
   void *payload = NULL;
   uint64_t msg_start, msg_end;
   unsigned int taken = 0;

   *payload_out = NULL;
   *size_out = 0;
   *fd_out = -1;
   /* A full queue with no whole message to take descriptors from can only
    * come from a peer passing more than one per message: fill() would
    * never read again, so end the connection rather than stall. */
   if (avail < sizeof(hdr))
     return reader->fds_count >= TERMSRV_READER_FDS_MAX ? -1 : 0;
   data = eina_binbuf_string_get(buf);
   memcpy(&hdr, data + reader->start, sizeof(hdr));
   if (hdr.type == 0 || hdr.type > TSRV_MSG_LAST ||
       hdr.size > TERMSRV_MAX_MSG_PAYLOAD)
     return -1;
   if (avail < sizeof(hdr) + hdr.size)
     return reader->fds_count >= TERMSRV_READER_FDS_MAX ? -1 : 0;
   if (hdr.size > 0)
     {
        payload = malloc(hdr.size);
        if (!payload)
          return -1;
        memcpy(payload, data + reader->start + sizeof(hdr), hdr.size);
     }
   msg_start = reader->base + reader->start;
   msg_end = msg_start + sizeof(hdr) + hdr.size;
   /* a descriptor read before this message starts has no owner left */
   while (taken < reader->fds_count && reader->fds[taken].end <= msg_start)
     close(reader->fds[taken++].fd);
   if (taken < reader->fds_count && reader->fds[taken].end <= msg_end)
     *fd_out = reader->fds[taken++].fd;
   if (taken > 0)
     {
        reader->fds_count -= taken;
        memmove(reader->fds, reader->fds + taken,
                reader->fds_count * sizeof(*reader->fds));
     }
   reader->start += sizeof(hdr) + hdr.size;
   *payload_out = payload;
   *size_out = hdr.size;
   return (int)hdr.type;
}

int
termsrv_reader_next(TermSrvReader *reader,
                    void **payload_out, uint32_t *size_out)
{
   int fd;
   int type = termsrv_reader_next_fd(reader, payload_out, size_out, &fd);

   if (fd >= 0)
     close(fd);
   return type;
}

void
termsrv_reader_clear(TermSrvReader *reader)
{
   unsigned int i;

   for (i = 0; i < reader->fds_count; i++)
     close(reader->fds[i].fd);
   free(reader->fds);
   eina_binbuf_free(reader->buf);
   memset(reader, 0, sizeof(*reader));
}

int
termsrv_send_attached(int fd, int shm_fd,
                      uint32_t cols, uint32_t rows, int32_t shell_pid,
                      uint32_t first_page_id, uint32_t page_count)
{
   TermSrvMsgAttached attached = {
        .cols = cols,
        .rows = rows,
        .shell_pid = shell_pid,
        .first_page_id = first_page_id,
        .page_count = page_count,
   };

   return termsrv_msg_send_fd(fd, TSRV_MSG_ATTACHED,
                              &attached, sizeof(attached), shm_fd);
}

int
termsrv_recv_attached(int fd, int *shm_fd_out,
                      TermSrvMsgAttached *attached_out)
{
   struct {
      TermSrvMsgHdr hdr;
      TermSrvMsgAttached attached;
   } msg_buf;
   struct iovec iov = { .iov_base = &msg_buf, .iov_len = sizeof(msg_buf) };
   union {
      char buf[CMSG_SPACE(sizeof(int))];
      struct cmsghdr align;
   } control;
   struct msghdr msg = {
        .msg_iov = &iov,
        .msg_iovlen = 1,
        .msg_control = control.buf,
        .msg_controllen = sizeof(control.buf),
   };
   struct cmsghdr *cm;
   int shm_fd = -1;
   ssize_t n;

   *shm_fd_out = -1;
   memset(&control, 0, sizeof(control));
   do
     n = recvmsg(fd, &msg, MSG_WAITALL | MSG_CMSG_CLOEXEC);
   while (n < 0 && errno == EINTR);
   if (n <= 0)
     return -1;

   {
      int n_fds = 0;

      for (cm = CMSG_FIRSTHDR(&msg); cm; cm = CMSG_NXTHDR(&msg, cm))
        {
           unsigned char *data;
           size_t len;

           if (cm->cmsg_level != SOL_SOCKET || cm->cmsg_type != SCM_RIGHTS)
             continue;
           /* the protocol passes exactly one fd: keep the first, close
            * the rest whatever becomes of the message */
           data = CMSG_DATA(cm);
           len = cm->cmsg_len - CMSG_LEN(0);
           while (len >= sizeof(int))
             {
                int fd;

                memcpy(&fd, data, sizeof(int));
                data += sizeof(int);
                len -= sizeof(int);
                if (shm_fd < 0)
                  shm_fd = fd;
                else
                  close(fd);
                n_fds++;
             }
        }
      if (shm_fd < 0 || n_fds != 1 || (msg.msg_flags & MSG_CTRUNC))
        goto err;
   }

   if ((size_t)n < sizeof(msg_buf) &&
       _recv_all(fd, (char *)&msg_buf + n, sizeof(msg_buf) - (size_t)n) < 0)
     goto err;
   if (msg_buf.hdr.type != TSRV_MSG_ATTACHED ||
       msg_buf.hdr.size != sizeof(TermSrvMsgAttached))
     goto err;

   *shm_fd_out = shm_fd;
   *attached_out = msg_buf.attached;
   return 0;

err:
   if (shm_fd >= 0)
     close(shm_fd);
   return -1;
}

Eina_Bool
termsrv_chord_filter(TermSrvChord *chord, const char *in, int in_len,
                     Eina_Binbuf *out)
{
   int i;

   EINA_SAFETY_ON_NULL_RETURN_VAL(chord, EINA_FALSE);
   EINA_SAFETY_ON_NULL_RETURN_VAL(out, EINA_FALSE);
   for (i = 0; i < in_len; i++)
     {
        unsigned char c = (unsigned char)in[i];

        if (chord->prefix_pending)
          {
             unsigned char pair[2] = { TERMSRV_CHORD_PREFIX, c };

             chord->prefix_pending = 0;
             if (c == TERMSRV_CHORD_KEY)
               return EINA_TRUE;
             eina_binbuf_append_length(out, pair, sizeof(pair));
          }
        else if (c == TERMSRV_CHORD_PREFIX)
          chord->prefix_pending = 1;
        else
          eina_binbuf_append_length(out, &c, 1);
     }
   return EINA_FALSE;
}

Eina_Bool
termsrv_chord_flush(TermSrvChord *chord, Eina_Binbuf *out)
{
   unsigned char c = TERMSRV_CHORD_PREFIX;

   EINA_SAFETY_ON_NULL_RETURN_VAL(chord, EINA_FALSE);
   EINA_SAFETY_ON_NULL_RETURN_VAL(out, EINA_FALSE);
   if (!chord->prefix_pending) return EINA_FALSE;
   chord->prefix_pending = 0;
   eina_binbuf_append_length(out, &c, 1);
   return EINA_TRUE;
}

#if defined(BINARY_TYTEST)
#include <assert.h>
#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sys/mman.h>
#include <Elementary.h>
#include "termpty.h"

/* Test: termsrv_chord_filter() forwards plain input untouched, drops the
 * detach chord, forwards Ctrl+b followed by anything else, and recognizes
 * a chord split across two calls. out is one Eina_Binbuf reused (and reset)
 * across cases, as a real caller is expected to reuse one per client. */
int
tytest_termsrv_chord_filter(void)
{
   TermSrvChord chord;
   Eina_Binbuf *out = eina_binbuf_new();

   assert(out);

   memset(&chord, 0, sizeof(chord));
   eina_binbuf_reset(out);
   assert(termsrv_chord_filter(&chord, "hi", 2, out) == EINA_FALSE);
   assert(eina_binbuf_length_get(out) == 2 &&
          !memcmp(eina_binbuf_string_get(out), "hi", 2));

   /* Ctrl+b followed by anything but 'd' is forwarded whole */
   memset(&chord, 0, sizeof(chord));
   eina_binbuf_reset(out);
   assert(termsrv_chord_filter(&chord, "p\x02q", 3, out) == EINA_FALSE);
   assert(eina_binbuf_length_get(out) == 3 &&
          !memcmp(eina_binbuf_string_get(out), "p\x02q", 3));

   /* Ctrl+b Ctrl+b forwards both bytes of the pair; only "Ctrl+b d"
    * detaches, so the second Ctrl+b is treated as ruling out the chord,
    * the same as any other non-'d' byte */
   memset(&chord, 0, sizeof(chord));
   eina_binbuf_reset(out);
   assert(termsrv_chord_filter(&chord, "\x02\x02", 2, out) == EINA_FALSE);
   assert(eina_binbuf_length_get(out) == 2 &&
          !memcmp(eina_binbuf_string_get(out), "\x02\x02", 2));
   assert(!chord.prefix_pending);

   /* the chord, in one call */
   memset(&chord, 0, sizeof(chord));
   eina_binbuf_reset(out);
   assert(termsrv_chord_filter(&chord, "x\x02" "d", 3, out) == EINA_TRUE);
   assert(eina_binbuf_length_get(out) == 1 &&
          ((const char *)eina_binbuf_string_get(out))[0] == 'x');

   /* the chord, split across two calls: Ctrl+b at the end of one, 'd' at
    * the start of the next */
   memset(&chord, 0, sizeof(chord));
   eina_binbuf_reset(out);
   assert(termsrv_chord_filter(&chord, "x\x02", 2, out) == EINA_FALSE);
   assert(eina_binbuf_length_get(out) == 1 &&
          ((const char *)eina_binbuf_string_get(out))[0] == 'x');
   assert(chord.prefix_pending);
   eina_binbuf_reset(out);
   assert(termsrv_chord_filter(&chord, "d", 1, out) == EINA_TRUE);
   assert(eina_binbuf_length_get(out) == 0);

   /* a trailing Ctrl+b held back, then ruled out by the next call's byte */
   memset(&chord, 0, sizeof(chord));
   eina_binbuf_reset(out);
   assert(termsrv_chord_filter(&chord, "x\x02", 2, out) == EINA_FALSE);
   assert(eina_binbuf_length_get(out) == 1 &&
          ((const char *)eina_binbuf_string_get(out))[0] == 'x');
   eina_binbuf_reset(out);
   assert(termsrv_chord_filter(&chord, "q", 1, out) == EINA_FALSE);
   assert(eina_binbuf_length_get(out) == 2 &&
          !memcmp(eina_binbuf_string_get(out), "\x02q", 2));
   assert(!chord.prefix_pending);

   /* a long write with a Ctrl+b held from a previous call: nothing is
    * dropped or truncated. The filtered output can be one byte longer
    * than the input, since the held Ctrl+b is released ahead of it -
    * which is why the filter appends to a caller-owned Eina_Binbuf
    * rather than a fixed-size buffer. big_in is longer than any single
    * key press, so writes of any length are covered. */
   {
      char big_in[100];
      int i;

      for (i = 0; i < (int)sizeof(big_in); i++) big_in[i] = 'a' + (i % 26);

      memset(&chord, 0, sizeof(chord));
      eina_binbuf_reset(out);
      assert(termsrv_chord_filter(&chord, "\x02", 1, out) == EINA_FALSE);
      assert(eina_binbuf_length_get(out) == 0 && chord.prefix_pending);
      assert(termsrv_chord_filter(&chord, big_in, (int)sizeof(big_in),
                                  out) == EINA_FALSE);
      assert(eina_binbuf_length_get(out) == (size_t)sizeof(big_in) + 1);
      assert(((const unsigned char *)eina_binbuf_string_get(out))[0] ==
             TERMSRV_CHORD_PREFIX);
      assert(!memcmp((const char *)eina_binbuf_string_get(out) + 1,
                     big_in, sizeof(big_in)));
      assert(!chord.prefix_pending);

      /* the same held Ctrl+b, but this long call's first byte completes
       * the chord instead of ruling it out */
      memset(&chord, 0, sizeof(chord));
      eina_binbuf_reset(out);
      assert(termsrv_chord_filter(&chord, "\x02", 1, out) == EINA_FALSE);
      assert(eina_binbuf_length_get(out) == 0 && chord.prefix_pending);
      big_in[0] = 'd';
      eina_binbuf_reset(out);
      assert(termsrv_chord_filter(&chord, big_in, (int)sizeof(big_in),
                                  out) == EINA_TRUE);
      assert(eina_binbuf_length_get(out) == 0);
      assert(!chord.prefix_pending);
   }

   eina_binbuf_free(out);
   return 0;
}

/* Test: termsrv_chord_flush() releases a held Ctrl+b on its own and clears
 * prefix_pending, or does nothing when none is held. */
int
tytest_termsrv_chord_flush(void)
{
   TermSrvChord chord;
   Eina_Binbuf *out = eina_binbuf_new();

   assert(out);

   memset(&chord, 0, sizeof(chord));
   assert(termsrv_chord_flush(&chord, out) == EINA_FALSE);
   assert(eina_binbuf_length_get(out) == 0);

   memset(&chord, 0, sizeof(chord));
   assert(termsrv_chord_filter(&chord, "\x02", 1, out) == EINA_FALSE);
   assert(eina_binbuf_length_get(out) == 0 && chord.prefix_pending);
   assert(termsrv_chord_flush(&chord, out) == EINA_TRUE);
   assert(eina_binbuf_length_get(out) == 1 &&
          ((const unsigned char *)eina_binbuf_string_get(out))[0] ==
          TERMSRV_CHORD_PREFIX);
   assert(!chord.prefix_pending);

   /* flushing again with nothing held is a no-op */
   eina_binbuf_reset(out);
   assert(termsrv_chord_flush(&chord, out) == EINA_FALSE);
   assert(eina_binbuf_length_get(out) == 0);

   eina_binbuf_free(out);
   return 0;
}
#include "unit_tests.h"

int
tytest_termsrv_name(void)
{
   char name[TERMSRV_NAME_MAX + 2];

   assert(termsrv_name_check("work") == 0);
   assert(termsrv_name_check("a.b_c-d") == 0);
   assert(termsrv_name_check(NULL) < 0);
   assert(termsrv_name_check("") < 0);
   assert(termsrv_name_check("-r") < 0);
   assert(termsrv_name_check("a/b") < 0);
   assert(termsrv_name_check("../x") < 0);

   memset(name, 'n', sizeof(name));
   name[TERMSRV_NAME_MAX] = '\0';
   assert(termsrv_name_check(name) == 0);
   name[TERMSRV_NAME_MAX] = 'n';
   name[TERMSRV_NAME_MAX + 1] = '\0';
   assert(termsrv_name_check(name) < 0);
   return 0;
}

int
tytest_termsrv_socket_path(void)
{
   char buf[108]; /* sizeof(struct sockaddr_un.sun_path) on Linux */
   char long_dir[128];

   setenv("XDG_RUNTIME_DIR", "/run/user/1000", 1);
   assert(termsrv_tymux_dir(buf, sizeof(buf)) == 0);
   assert(strcmp(buf, "/run/user/1000/terminology/tymux") == 0);
   assert(termsrv_socket_path("work", buf, sizeof(buf)) == 0);
   assert(strcmp(buf, "/run/user/1000/terminology/tymux/work.sock") == 0);

   assert(termsrv_socket_path("", buf, sizeof(buf)) < 0);
   assert(termsrv_socket_path("a/b", buf, sizeof(buf)) < 0);

   memset(long_dir, 'd', sizeof(long_dir));
   long_dir[0] = '/';
   long_dir[sizeof(long_dir) - 1] = '\0';
   setenv("XDG_RUNTIME_DIR", long_dir, 1);
   assert(termsrv_tymux_dir(buf, sizeof(buf)) < 0);
   assert(termsrv_socket_path("work", buf, sizeof(buf)) < 0);

   setenv("XDG_RUNTIME_DIR", "", 1);
   assert(termsrv_socket_path("work", buf, sizeof(buf)) == 0);
   assert(strcmp(buf, "/tmp/terminology/tymux/work.sock") == 0);
   unsetenv("XDG_RUNTIME_DIR");
   assert(termsrv_socket_path("work", buf, sizeof(buf)) == 0);
   assert(strcmp(buf, "/tmp/terminology/tymux/work.sock") == 0);
   return 0;
}

int
tytest_termsrv_tymux_dir_ensure(void)
{
   char base[] = "/tmp/tytest-termsrv-XXXXXX";
   char dir[4096], parent[4096];
   struct stat st;

   assert(mkdtemp(base));
   setenv("XDG_RUNTIME_DIR", base, 1);
   assert(termsrv_tymux_dir(dir, sizeof(dir)) == 0);
   snprintf(parent, sizeof(parent), "%s/terminology", base);

   assert(termsrv_ensure_tymux_dir() == 0);
   assert(stat(dir, &st) == 0 && S_ISDIR(st.st_mode));
   assert((st.st_mode & 0777) == 0700);
   assert(termsrv_ensure_tymux_dir() == 0);

   /* readable or writable by others */
   assert(chmod(dir, 0750) == 0);
   assert(termsrv_ensure_tymux_dir() < 0 && errno == EPERM);
   assert(chmod(dir, 0700) == 0);
   assert(chmod(parent, 0777) == 0);
   assert(termsrv_ensure_tymux_dir() < 0 && errno == EPERM);
   assert(chmod(parent, 0755) == 0);
   assert(termsrv_ensure_tymux_dir() == 0);

   /* not a directory */
   assert(rmdir(dir) == 0);
   assert(symlink(base, dir) == 0);
   assert(termsrv_ensure_tymux_dir() < 0 && errno == EPERM);

   assert(unlink(dir) == 0);
   assert(rmdir(parent) == 0);
   assert(rmdir(base) == 0);
   unsetenv("XDG_RUNTIME_DIR");
   return 0;
}

/* Test: termsrv_daemon_kill() sends SIGTERM to the process listening on
 * the socket, here a forked stand-in for tymuxd, and _sigterm_pid_send()
 * refuses the pids that would hit more than one process. */
int
tytest_termsrv_daemon_kill(void)
{
   char base[] = "/tmp/tytest-termsrv-XXXXXX";
   char dir[4096], parent[4096];
   struct sockaddr_un sa = { .sun_family = AF_UNIX };
   char *old_runtime = getenv("XDG_RUNTIME_DIR");
   char *saved_runtime = old_runtime ? strdup(old_runtime) : NULL;
   int pass, ready[2], sock, status, waited;
   char byte;
   pid_t pid;

   assert(mkdtemp(base));
   setenv("XDG_RUNTIME_DIR", base, 1);
   assert(termsrv_ensure_tymux_dir() == 0);
   assert(termsrv_socket_path("kill", sa.sun_path, sizeof(sa.sun_path)) == 0);

   /* would signal this very process group if it were not refused */
   assert(_sigterm_pid_send(0) == -1 && errno == ESRCH);
   assert(_sigterm_pid_send(1) == -1 && errno == ESRCH);

   /* pass 0 goes through termsrv_daemon_kill(), which uses a pidfd where
    * it was built for and the kernel has one; pass 1 signals the pid */
   for (pass = 0; pass < 2; pass++)
     {
        assert(pipe(ready) == 0);
        pid = fork();
        assert(pid >= 0);
        if (pid == 0)
          {
             sigset_t none;
             int listener = socket(AF_UNIX, SOCK_STREAM, 0);

             /* the unit tests ran Ecore, which handles SIGTERM */
             signal(SIGTERM, SIG_DFL);
             sigemptyset(&none);
             sigprocmask(SIG_SETMASK, &none, NULL);
             if (listener < 0 ||
                 bind(listener, (struct sockaddr *)&sa, sizeof(sa)) < 0 ||
                 listen(listener, 1) < 0 || write(ready[1], "r", 1) != 1)
               _exit(1);
             alarm(30);
             for (;;) pause();
          }
        close(ready[1]);
        if (read(ready[0], &byte, 1) != 1)
          {
             kill(pid, SIGKILL);
             waitpid(pid, NULL, 0);
             assert(!"stand-in daemon did not start");
          }
        close(ready[0]);

        sock = termsrv_connect("kill");
        if (sock < 0 ||
            (pass == 0 ? termsrv_daemon_kill(sock) : _sigterm_pid_send(pid)) < 0)
          {
             kill(pid, SIGKILL);
             waitpid(pid, NULL, 0);
             assert(!"could not signal the stand-in daemon");
          }
        close(sock);

        for (waited = 0; waited < 500; waited++)
          {
             if (waitpid(pid, &status, WNOHANG) == pid)
               break;
             usleep(10 * 1000);
          }
        if (waited == 500)
          {
             kill(pid, SIGKILL);
             waitpid(pid, NULL, 0);
             assert(!"stand-in daemon did not exit");
          }
        assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGTERM);
        assert(unlink(sa.sun_path) == 0);
     }

   assert(termsrv_tymux_dir(dir, sizeof(dir)) == 0);
   snprintf(parent, sizeof(parent), "%s/terminology", base);
   assert(rmdir(dir) == 0);
   assert(rmdir(parent) == 0);
   assert(rmdir(base) == 0);
   if (saved_runtime)
     setenv("XDG_RUNTIME_DIR", saved_runtime, 1);
   else
     unsetenv("XDG_RUNTIME_DIR");
   free(saved_runtime);
   return 0;
}

/* The listening socket's file appears at its final path only once it
 * accepts, so a peer connecting right after never sees it as stale; a
 * second listener on the same name is refused, a stale file is replaced. */
int
tytest_termsrv_listen_socket(void)
{
   char base[] = "/tmp/tytest-termsrv-listen-XXXXXX";
   char dir[4096], parent[4096];
   struct sockaddr_un sa = { .sun_family = AF_UNIX };
   char *old_runtime = getenv("XDG_RUNTIME_DIR");
   char *saved_runtime = old_runtime ? strdup(old_runtime) : NULL;
   int fd, c, stale;

   assert(mkdtemp(base));
   setenv("XDG_RUNTIME_DIR", base, 1);
   assert(termsrv_ensure_tymux_dir() == 0);

   fd = termsrv_listen_socket_new("work", &sa);
   assert(fd >= 0);
   assert(!access(sa.sun_path, F_OK));
   c = termsrv_connect("work");
   assert(c >= 0);
   close(c);

   errno = 0;
   assert(termsrv_listen_socket_new("work", &sa) < 0 && errno == EEXIST);

   /* a socket file nobody listens on is stale and gets replaced */
   close(fd);
   unlink(sa.sun_path);
   stale = socket(AF_UNIX, SOCK_STREAM, 0);
   assert(stale >= 0);
   assert(bind(stale, (struct sockaddr *)&sa, sizeof(sa)) == 0);
   close(stale);
   fd = termsrv_listen_socket_new("work", &sa);
   assert(fd >= 0);
   c = termsrv_connect("work");
   assert(c >= 0);
   close(c);
   close(fd);
   unlink(sa.sun_path);

   assert(termsrv_tymux_dir(dir, sizeof(dir)) == 0);
   snprintf(parent, sizeof(parent), "%s/terminology", base);
   assert(rmdir(dir) == 0);
   assert(rmdir(parent) == 0);
   assert(rmdir(base) == 0);
   if (saved_runtime)
     setenv("XDG_RUNTIME_DIR", saved_runtime, 1);
   else
     unsetenv("XDG_RUNTIME_DIR");
   free(saved_runtime);
   return 0;
}

int
tytest_termsrv_attach_mode(void)
{
   TermSrvAttachMode mode = TSRV_ATTACH_READONLY;
   uint8_t m;
   uint8_t two[2] = { TSRV_ATTACH_SHARED, 0 };

   assert(termsrv_attach_mode_parse(NULL, 0, &mode) == 0);
   assert(mode == TSRV_ATTACH_HIJACK);
   for (m = TSRV_ATTACH_HIJACK; m <= TSRV_ATTACH_READONLY; m++)
     {
        assert(termsrv_attach_mode_parse(&m, 1, &mode) == 0);
        assert(mode == m);
     }
   mode = TSRV_ATTACH_SHARED;
   m = TSRV_ATTACH_READONLY + 1;
   assert(termsrv_attach_mode_parse(&m, 1, &mode) < 0);
   m = 0xff;
   assert(termsrv_attach_mode_parse(&m, 1, &mode) < 0);
   assert(termsrv_attach_mode_parse(two, sizeof(two), &mode) < 0);
   assert(termsrv_attach_mode_parse(NULL, 1, &mode) < 0);
   assert(mode == TSRV_ATTACH_SHARED);
   return 0;
}

/* Reads what fd has and returns the next message, as a client would */
static int
_msg_recv(TermSrvReader *reader, int fd, void **payload, uint32_t *size)
{
   assert(termsrv_reader_fill(reader, fd) == 0);
   return termsrv_reader_next(reader, payload, size);
}

static Eina_Bool
_readable(int fd)
{
   struct pollfd pfd = { .fd = fd, .events = POLLIN };

   return poll(&pfd, 1, 0) == 1;
}

int
tytest_termsrv_msg_round_trip(void)
{
   TermSrvReader reader = { 0 };
   int sv[2];
   void *payload;
   uint32_t size;
   TermSrvMsgResize resize = { .cols = 132, .rows = 43 };
   char big[4096];

   assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

   assert(termsrv_msg_send(sv[0], TSRV_MSG_RESIZE,
                           &resize, sizeof(resize)) == 0);
   assert(_msg_recv(&reader, sv[1], &payload, &size) == TSRV_MSG_RESIZE);
   assert(size == sizeof(resize));
   assert(memcmp(payload, &resize, sizeof(resize)) == 0);
   free(payload);

   assert(termsrv_msg_send(sv[0], TSRV_MSG_BELL, NULL, 0) == 0);
   assert(_msg_recv(&reader, sv[1], &payload, &size) == TSRV_MSG_BELL);
   assert(!payload && size == 0);

   /* several messages read at once */
   memset(big, 'x', sizeof(big));
   big[sizeof(big) - 1] = '\0';
   assert(termsrv_msg_send(sv[0], TSRV_MSG_TITLE, big, sizeof(big)) == 0);
   assert(termsrv_msg_send(sv[0], TSRV_MSG_DETACH, NULL, 0) == 0);
   assert(_msg_recv(&reader, sv[1], &payload, &size) == TSRV_MSG_TITLE);
   assert(size == sizeof(big) && memcmp(payload, big, sizeof(big)) == 0);
   free(payload);
   assert(termsrv_reader_next(&reader, &payload, &size) == TSRV_MSG_DETACH);
   assert(termsrv_reader_next(&reader, &payload, &size) == 0);

   /* nothing to read */
   assert(_msg_recv(&reader, sv[1], &payload, &size) == 0);
   assert(!reader.eof);

   close(sv[0]);
   assert(_msg_recv(&reader, sv[1], &payload, &size) == 0);
   assert(reader.eof);
   close(sv[1]);
   termsrv_reader_clear(&reader);
   return 0;
}

/* Returns what the reader makes of bytes, then the end of the stream */
static int
_msg_recv_raw(const void *bytes, size_t len, Eina_Bool *eof)
{
   TermSrvReader reader = { 0 };
   int sv[2];
   void *payload = NULL;
   uint32_t size;
   int ret;

   assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
   assert(write(sv[0], bytes, len) == (ssize_t)len);
   close(sv[0]);
   ret = _msg_recv(&reader, sv[1], &payload, &size);
   free(payload);
   *eof = reader.eof;
   close(sv[1]);
   termsrv_reader_clear(&reader);
   return ret;
}

int
tytest_termsrv_msg_invalid(void)
{
   TermSrvMsgHdr hdr;
   struct {
      TermSrvMsgHdr hdr;
      char payload[2];
   } truncated = {
        .hdr = { .type = TSRV_MSG_INPUT, .size = 4 },
        .payload = { 'a', 'b' },
   };
   Eina_Bool eof;

   hdr.type = 0;
   hdr.size = 0;
   assert(_msg_recv_raw(&hdr, sizeof(hdr), &eof) < 0);
   hdr.type = TSRV_MSG_LAST + 1;
   assert(_msg_recv_raw(&hdr, sizeof(hdr), &eof) < 0);
   hdr.type = TSRV_MSG_INPUT;
   hdr.size = TERMSRV_MAX_MSG_PAYLOAD + 1;
   assert(_msg_recv_raw(&hdr, sizeof(hdr), &eof) < 0);

   /* cut short by the end of the stream */
   assert(_msg_recv_raw(&truncated, sizeof(truncated.hdr) + 2, &eof) == 0);
   assert(eof);
   hdr.type = TSRV_MSG_RESIZE;
   assert(_msg_recv_raw(&hdr, 3, &eof) == 0);
   assert(eof);
   return 0;
}

int
tytest_termsrv_msg_split(void)
{
   TermSrvMsgHdr hdr = { .type = TSRV_MSG_RESIZE };
   TermSrvMsgResize resize = { .cols = 80, .rows = 24 };
   TermSrvReader reader = { 0 };
   int sv[2];
   void *payload;
   uint32_t size;

   /* a message arriving in pieces comes out once, when complete, and each
    * piece is drained so that the socket does not stay readable */
   assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
   hdr.size = sizeof(resize);
   assert(write(sv[0], &hdr, 3) == 3);
   assert(_readable(sv[1]));
   assert(_msg_recv(&reader, sv[1], &payload, &size) == 0);
   assert(!_readable(sv[1]));
   assert(write(sv[0], (char *)&hdr + 3, sizeof(hdr) - 3)
          == (ssize_t)sizeof(hdr) - 3);
   assert(_msg_recv(&reader, sv[1], &payload, &size) == 0);
   assert(!_readable(sv[1]));
   assert(write(sv[0], &resize, 5) == 5);
   assert(_msg_recv(&reader, sv[1], &payload, &size) == 0);
   assert(!_readable(sv[1]));
   assert(write(sv[0], (char *)&resize + 5, sizeof(resize) - 5)
          == (ssize_t)sizeof(resize) - 5);
   assert(_msg_recv(&reader, sv[1], &payload, &size) == TSRV_MSG_RESIZE);
   assert(size == sizeof(resize) && !memcmp(payload, &resize, size));
   free(payload);
   assert(termsrv_reader_next(&reader, &payload, &size) == 0);
   assert(!_readable(sv[1]));
   assert(!reader.eof);
   close(sv[0]);
   close(sv[1]);
   termsrv_reader_clear(&reader);
   return 0;
}

int
tytest_termsrv_msg_send_full(void)
{
   TermSrvReader reader = { 0 };
   char title[4096];
   int sv[2];
   int i, ret = 0;
   void *payload;
   uint32_t size;

   /* a peer that does not read fails the send instead of blocking it */
   assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, sv) == 0);
   memset(title, 't', sizeof(title));
   title[sizeof(title) - 1] = '\0';
   for (i = 0; i < 100000 && ret == 0; i++)
     ret = termsrv_msg_send(sv[0], TSRV_MSG_TITLE, title, sizeof(title));
   assert(ret < 0 && (errno == EAGAIN || errno == EWOULDBLOCK));
   assert(i > 1);
   /* the complete messages sent before are intact */
   assert(_msg_recv(&reader, sv[1], &payload, &size) == TSRV_MSG_TITLE);
   assert(size == sizeof(title) && !memcmp(payload, title, size));
   free(payload);
   close(sv[0]);
   close(sv[1]);
   termsrv_reader_clear(&reader);
   return 0;
}

int
tytest_termsrv_attached(void)
{
   int sv[2];
   int pipefd[2];
   int shm_fd = -1;
   TermSrvMsgAttached attached;
   TermSrvReader reader = { 0 };
   void *payload;
   uint32_t size;
   char buf[4];

   assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
   assert(pipe(pipefd) == 0);

   assert(termsrv_send_attached(sv[0], pipefd[0], 132, 43, 4242,
                                   17, 3) == 0);
   assert(termsrv_recv_attached(sv[1], &shm_fd, &attached) == 0);
   assert(shm_fd >= 0 && shm_fd != pipefd[0]);
   assert(fcntl(shm_fd, F_GETFD) & FD_CLOEXEC);
   assert(attached.cols == 132 && attached.rows == 43);
   assert(attached.shell_pid == 4242);
   assert(attached.first_page_id == 17 && attached.page_count == 3);
   assert(write(pipefd[1], "ty", 3) == 3);
   assert(read(shm_fd, buf, 3) == 3 && strcmp(buf, "ty") == 0);
   close(shm_fd);

   /* the message after ATTACHED is left to the reader */
   assert(termsrv_send_attached(sv[0], pipefd[0], 80, 24, -1, 0, 0) == 0);
   assert(termsrv_msg_send(sv[0], TSRV_MSG_BELL, NULL, 0) == 0);
   assert(termsrv_recv_attached(sv[1], &shm_fd, &attached) == 0);
   assert(shm_fd >= 0 && attached.cols == 80 && attached.shell_pid == -1);
   close(shm_fd);
   assert(_msg_recv(&reader, sv[1], &payload, &size) == TSRV_MSG_BELL);
   termsrv_reader_clear(&reader);

   /* ATTACHED without a file descriptor */
   assert(termsrv_msg_send(sv[0], TSRV_MSG_ATTACHED,
                           &attached, sizeof(attached)) == 0);
   assert(termsrv_recv_attached(sv[1], &shm_fd, &attached) < 0);
   assert(shm_fd == -1);

   /* another message */
   assert(termsrv_msg_send(sv[0], TSRV_MSG_BELL, NULL, 0) == 0);
   close(sv[0]);
   assert(termsrv_recv_attached(sv[1], &shm_fd, &attached) < 0);

   close(sv[1]);
   close(pipefd[0]);
   close(pipefd[1]);
   return 0;
}

static int
_fd_count(void)
{
   DIR *d = opendir("/proc/self/fd");
   struct dirent *de;
   int n = 0;

   assert(d);
   while ((de = readdir(d)))
     n++;
   closedir(d);
   return n - 2; /* "." and ".." */
}

/* ATTACHED carrying more than the one fd the protocol passes: the
 * message is refused and every fd it carried is closed, not left open
 * until the process exits. */
int
tytest_termsrv_attached_extra_fds(void)
{
   TermSrvMsgHdr hdr = {
        .type = TSRV_MSG_ATTACHED,
        .size = sizeof(TermSrvMsgAttached),
   };
   TermSrvMsgAttached attached = { .cols = 80, .rows = 24, .shell_pid = -1 };
   struct iovec iov[2] = {
        { .iov_base = &hdr, .iov_len = sizeof(hdr) },
        { .iov_base = &attached, .iov_len = sizeof(attached) },
   };
   union {
      char buf[CMSG_SPACE(sizeof(int) * 2)];
      struct cmsghdr align;
   } control;
   struct msghdr msg = {
        .msg_iov = iov,
        .msg_iovlen = 2,
        .msg_control = control.buf,
        .msg_controllen = sizeof(control.buf),
   };
   struct cmsghdr *cm;
   int sv[2], pipefd[2], shm_fd = -1, before;
   TermSrvMsgAttached out;

   assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
   assert(pipe(pipefd) == 0);
   memset(&control, 0, sizeof(control));
   cm = CMSG_FIRSTHDR(&msg);
   cm->cmsg_level = SOL_SOCKET;
   cm->cmsg_type = SCM_RIGHTS;
   cm->cmsg_len = CMSG_LEN(sizeof(int) * 2);
   memcpy(CMSG_DATA(cm), pipefd, sizeof(int) * 2);
   assert(sendmsg(sv[0], &msg, 0) ==
          (ssize_t)(sizeof(hdr) + sizeof(attached)));

   before = _fd_count();
   assert(termsrv_recv_attached(sv[1], &shm_fd, &out) < 0);
   assert(shm_fd == -1);
   assert(_fd_count() == before);

   close(sv[0]);
   close(sv[1]);
   close(pipefd[0]);
   close(pipefd[1]);
   return 0;
}

typedef struct
{
   TermSrvShmHeader   *shm;
   _Atomic int          stop;
   /* the last frame fully published, valid once wrote is set: lets the test
    * check the final state deterministically instead of counting how many
    * reads raced it, which depends on scheduling. Relaxed ordering is
    * enough for all three: the seqlock in shm already orders the frame data
    * itself, these just pass a plain counter and two flags between the
    * threads. */
   _Atomic uint32_t     last_n;
   _Atomic int          wrote;
} Seqlock_Writer;

/* Writes frames whose header and cells all derive from one counter */
static void *
_seqlock_writer(void *data)
{
   Seqlock_Writer *w = data;
   uint32_t n = 0;

   while (!atomic_load_explicit(&w->stop, memory_order_relaxed))
     {
        uint32_t cols = 1 + n % 80, rows = 1 + n % 24, i;
        TermSrvCell *cells = TERMSRV_SHM_CELLS(w->shm);

        termsrv_shm_write_begin(w->shm);
        w->shm->cols = cols;
        w->shm->rows = rows;
        w->shm->cursor_x = n;
        w->shm->cursor_y = ~n;
        for (i = 0; i < cols * rows; i++)
          cells[i].codepoint = n;
        termsrv_shm_write_end(w->shm);
        atomic_store_explicit(&w->last_n, n, memory_order_relaxed);
        atomic_store_explicit(&w->wrote, 1, memory_order_relaxed);
        n++;
        if (n % 4 == 0)
          sched_yield();
     }
   return NULL;
}

int
tytest_termsrv_shm_seqlock(void)
{
   TermSrvShmHeader *shm = calloc(1, TERMSRV_SHM_TOTAL_SIZE);
   const size_t max_cells = (size_t)TERMSRV_MAX_COLS * TERMSRV_MAX_ROWS;
   TermSrvCell *cells = malloc(max_cells * sizeof(TermSrvCell));
   Seqlock_Writer w = { .shm = shm, .stop = 0 };
   TermSrvFrame frame;
   pthread_t thread;
   int i;
   uint32_t j, last_n;

   assert(shm && cells);
   /* no frame yet */
   assert(termsrv_shm_read(shm, &frame, cells, max_cells) < 0);

   termsrv_shm_write_begin(shm);
   shm->cols = 2;
   shm->rows = 1;
   TERMSRV_SHM_CELLS(shm)[1].codepoint = 'x';
   /* being written */
   assert(termsrv_shm_read(shm, &frame, cells, max_cells) < 0);
   assert(termsrv_shm_write_end(shm) == 2);
   assert(termsrv_shm_read(shm, &frame, cells, max_cells) == 0);
   assert(frame.seq == 2 && frame.cols == 2 && frame.rows == 1);
   assert(cells[1].codepoint == 'x');
   /* too small a buffer: the size is reported, nothing is copied */
   cells[1].codepoint = 0;
   assert(termsrv_shm_read(shm, &frame, cells, 1) == 1);
   assert(frame.cols == 2 && frame.rows == 1 && cells[1].codepoint == 0);

   /* never a torn frame while another thread writes. How many of these
    * races are won or missed depends on scheduling, so nothing is asserted
    * about that count, only that whatever is read back is consistent.
    * Waiting for the first frame before racing it keeps the check below
    * deterministic: without it, an unlucky scheduler could starve the
    * writer entirely and it would never publish anything to compare to. */
   assert(pthread_create(&thread, NULL, _seqlock_writer, &w) == 0);
   while (!atomic_load_explicit(&w.wrote, memory_order_relaxed))
     sched_yield();
   for (i = 0; i < 20000; i++)
     {
        if (termsrv_shm_read(shm, &frame, cells, max_cells) < 0)
          continue;
        /* written before the thread started */
        if (frame.seq == 2)
          continue;
        assert(frame.seq % 2 == 0);
        assert(frame.cursor_y == ~frame.cursor_x);
        assert(frame.cols == 1 + frame.cursor_x % 80);
        assert(frame.rows == 1 + frame.cursor_x % 24);
        for (j = 0; j < frame.cols * frame.rows; j++)
          assert(cells[j].codepoint == frame.cursor_x);
     }
   atomic_store_explicit(&w.stop, 1, memory_order_relaxed);
   pthread_join(thread, NULL);

   /* deterministic once the writer is stopped and joined: a read now must
    * succeed and match the last frame it published. */
   last_n = atomic_load_explicit(&w.last_n, memory_order_relaxed);
   assert(termsrv_shm_read(shm, &frame, cells, max_cells) == 0);
   assert(frame.cursor_x == last_n && frame.cursor_y == ~last_n);
   assert(frame.cols == 1 + last_n % 80);
   assert(frame.rows == 1 + last_n % 24);
   for (j = 0; j < frame.cols * frame.rows; j++)
     assert(cells[j].codepoint == last_n);

   free(cells);
   free(shm);
   return 0;
}

int
tytest_termsrv_cell_layout(void)
{
   Termcell src;
   TermSrvCell dst;

   assert(sizeof(Termcell) == sizeof(TermSrvCell));

#define CHECK_BIT(field) \
   do { \
        memset(&src, 0, sizeof(src)); \
        src.att.field = 1; \
        memcpy(&dst, &src, sizeof(dst)); \
        assert(dst.att.field == 1); \
        dst.att.field = 0; \
        assert(!memcmp(&dst.att, &(TermSrvAtt){ 0 }, sizeof(dst.att))); \
   } while (0)

   CHECK_BIT(fgrgb);
   CHECK_BIT(bold);
   CHECK_BIT(faint);
   CHECK_BIT(italic);
   CHECK_BIT(dblwidth);
   CHECK_BIT(underline);
   CHECK_BIT(blink);
   CHECK_BIT(blink2);
   CHECK_BIT(bgrgb);
   CHECK_BIT(inverse);
   CHECK_BIT(invisible);
   CHECK_BIT(strike);
   CHECK_BIT(fg256);
   CHECK_BIT(bg256);
   CHECK_BIT(fgintense);
   CHECK_BIT(bgintense);
   CHECK_BIT(autowrapped);
   CHECK_BIT(newline);
   CHECK_BIT(fraktur);
   CHECK_BIT(framed);
   CHECK_BIT(encircled);
   CHECK_BIT(overlined);
   CHECK_BIT(tab_inserted);
   CHECK_BIT(tab_last);
#undef CHECK_BIT

   memset(&src, 0, sizeof(src));
   src.codepoint = 0x1F600;
   src.att.fg = 0x123456;
   src.att.bg = 0xABCDEF;
   src.att.link_id = 0xBEEF;
   memcpy(&dst, &src, sizeof(dst));
   assert(dst.codepoint == 0x1F600);
   assert(dst.att.fg == 0x123456 && dst.att.bg == 0xABCDEF);
   assert(dst.att.link_id == 0xBEEF);
   return 0;
}

int
tytest_termsrv_backlog_line(void)
{
   unsigned char buf[256];
   TermSrvCell line1[3], line2[2];
   uint32_t off = 0, cols;
   const TermSrvCell *cells;

   memset(line1, 0, sizeof(line1));
   line1[0].codepoint = 'a';
   line1[1].codepoint = 'b';
   line1[2].codepoint = 'c';
   memset(line2, 0, sizeof(line2));
   line2[0].codepoint = 'd';
   line2[1].codepoint = 'e';

   assert(termsrv_backlog_line_append(buf, sizeof(buf), &off, 3, line1) == 0);
   assert(termsrv_backlog_line_append(buf, sizeof(buf), &off, 2, line2) == 0);

   off = 0;
   assert(termsrv_backlog_line_next(buf, sizeof(buf), &off, &cols, &cells) == 1);
   assert(cols == 3);
   assert(cells[0].codepoint == 'a' && cells[2].codepoint == 'c');

   assert(termsrv_backlog_line_next(buf, off + (uint32_t)sizeof(cols) +
                                    2 * (uint32_t)sizeof(TermSrvCell),
                                    &off, &cols, &cells) == 1);
   assert(cols == 2);
   assert(cells[1].codepoint == 'e');

   assert(termsrv_backlog_line_next(buf, off, &off, &cols, &cells) == 0);

   /* too small a buffer to fit the line */
   off = sizeof(buf) - 4;
   assert(termsrv_backlog_line_append(buf, sizeof(buf), &off, 3, line1) < 0);

   /* truncated payload: the header claims more cells than are there */
   off = 0;
   assert(termsrv_backlog_line_append(buf, sizeof(buf), &off, 3, line1) == 0);
   assert(termsrv_backlog_line_next(buf, off - 1, &off, &cols, &cells) < 0);

   return 0;
}

int
tytest_termsrv_backlog_page_fd(void)
{
   TermSrvReader reader = { 0 };
   TermSrvMsgBacklogPageId id = { .page_id = 42 }, *got;
   void *payload;
   uint32_t size;
   char buf[4];
   int sv[2], mem_fd, page_fd = -1, i;

   assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
   mem_fd = memfd_create("test-page", MFD_CLOEXEC);
   assert(mem_fd >= 0);
   assert(write(mem_fd, "TMBP", 4) == 4);

   assert(termsrv_msg_send_fd(sv[0], TSRV_MSG_BACKLOG_PAGE,
                              &id, sizeof(id), mem_fd) == 0);
   id.page_id = 43;
   assert(termsrv_msg_send(sv[0], TSRV_MSG_BACKLOG_PAGE_REQ,
                           &id, sizeof(id)) == 0);

   assert(termsrv_reader_fill(&reader, sv[1]) == 0);
   assert(termsrv_reader_next_fd(&reader, &payload, &size, &page_fd) ==
          TSRV_MSG_BACKLOG_PAGE);
   got = payload;
   assert(size == sizeof(*got) && got->page_id == 42);
   free(payload);
   assert(page_fd >= 0 && page_fd != mem_fd);
   assert(fcntl(page_fd, F_GETFD) & FD_CLOEXEC);
   assert(pread(page_fd, buf, 4, 0) == 4 && !memcmp(buf, "TMBP", 4));
   close(page_fd);

   page_fd = 123;
   assert(termsrv_reader_next_fd(&reader, &payload, &size, &page_fd) ==
          TSRV_MSG_BACKLOG_PAGE_REQ);
   got = payload;
   assert(got->page_id == 43 && page_fd == -1);
   free(payload);

   /* termsrv_reader_next() closes the fd it is not asked for */
   assert(termsrv_msg_send_fd(sv[0], TSRV_MSG_BACKLOG_PAGE,
                              &id, sizeof(id), mem_fd) == 0);
   assert(_msg_recv(&reader, sv[1], &payload, &size) ==
          TSRV_MSG_BACKLOG_PAGE);
   free(payload);

   /* an fd arriving in the same read as plain messages before and after
    * it stays with its own message */
   assert(termsrv_msg_send(sv[0], TSRV_MSG_BELL, NULL, 0) == 0);
   assert(termsrv_msg_send_fd(sv[0], TSRV_MSG_BACKLOG_PAGE,
                              &id, sizeof(id), mem_fd) == 0);
   assert(termsrv_msg_send(sv[0], TSRV_MSG_BELL, NULL, 0) == 0);
   assert(termsrv_reader_fill(&reader, sv[1]) == 0);
   assert(termsrv_reader_next_fd(&reader, &payload, &size, &page_fd) ==
          TSRV_MSG_BELL && page_fd == -1);
   assert(termsrv_reader_next_fd(&reader, &payload, &size, &page_fd) ==
          TSRV_MSG_BACKLOG_PAGE && page_fd >= 0);
   free(payload);
   close(page_fd);
   assert(termsrv_reader_next_fd(&reader, &payload, &size, &page_fd) ==
          TSRV_MSG_BELL && page_fd == -1);

   /* more fd messages than the reader queues in one fill: it stops early
    * and the rest is read once the earlier messages are consumed */
   {
      int mem[100], received = 0;

      for (i = 0; i < 100; i++)
        {
           char tag = (char)i;

           mem[i] = memfd_create("test-page", MFD_CLOEXEC);
           assert(mem[i] >= 0 && write(mem[i], &tag, 1) == 1);
           id.page_id = (uint32_t)i;
           assert(termsrv_msg_send_fd(sv[0], TSRV_MSG_BACKLOG_PAGE,
                                      &id, sizeof(id), mem[i]) == 0);
        }
      while (received < 100)
        {
           int type;

           assert(termsrv_reader_fill(&reader, sv[1]) == 0);
           while ((type = termsrv_reader_next_fd(&reader, &payload, &size,
                                                 &page_fd)) > 0)
             {
                char tag;

                got = payload;
                assert(type == TSRV_MSG_BACKLOG_PAGE &&
                       got->page_id == (uint32_t)received);
                assert(page_fd >= 0 &&
                       pread(page_fd, &tag, 1, 0) == 1 &&
                       tag == (char)received);
                free(payload);
                close(page_fd);
                received++;
             }
           assert(type == 0);
        }
      assert(!_readable(sv[1]));
      for (i = 0; i < 100; i++)
        close(mem[i]);
   }

   /* a peer that keeps passing descriptors inside one unfinished message
    * ends the stream instead of leaving the reader stalled */
   {
      TermSrvReader stuck = { 0 };
      TermSrvMsgHdr hdr = { TSRV_MSG_INPUT, TERMSRV_MAX_MSG_PAYLOAD };
      int pair[2], type;

      assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
      assert(write(pair[0], &hdr, sizeof(hdr)) == (ssize_t)sizeof(hdr));
      for (i = 0; i < TERMSRV_READER_FDS_MAX + 1; i++)
        {
           struct iovec iov = { "x", 1 };
           union {
              char buf[CMSG_SPACE(sizeof(int))];
              struct cmsghdr align;
           } control;
           struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1,
                                 .msg_control = control.buf,
                                 .msg_controllen = sizeof(control.buf) };
           struct cmsghdr *cm;

           memset(&control, 0, sizeof(control));
           cm = CMSG_FIRSTHDR(&msg);
           cm->cmsg_level = SOL_SOCKET;
           cm->cmsg_type = SCM_RIGHTS;
           cm->cmsg_len = CMSG_LEN(sizeof(int));
           memcpy(CMSG_DATA(cm), &mem_fd, sizeof(int));
           assert(sendmsg(pair[0], &msg, MSG_NOSIGNAL) == 1);
        }
      assert(termsrv_reader_fill(&stuck, pair[1]) == 0);
      type = termsrv_reader_next(&stuck, &payload, &size);
      assert(type < 0);
      termsrv_reader_clear(&stuck);
      close(pair[0]);
      close(pair[1]);
   }

   /* two descriptors in one message are refused */
   {
      struct {
         TermSrvMsgHdr hdr;
         TermSrvMsgBacklogPageId id;
      } msg_buf = { .hdr = { TSRV_MSG_BACKLOG_PAGE, sizeof(id) } };
      struct iovec iov = { &msg_buf, sizeof(msg_buf) };
      union {
         char buf[CMSG_SPACE(2 * sizeof(int))];
         struct cmsghdr align;
      } control;
      struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1,
                            .msg_control = control.buf,
                            .msg_controllen = sizeof(control.buf) };
      struct cmsghdr *cm;
      int two[2] = { mem_fd, mem_fd };

      memset(&control, 0, sizeof(control));
      cm = CMSG_FIRSTHDR(&msg);
      cm->cmsg_level = SOL_SOCKET;
      cm->cmsg_type = SCM_RIGHTS;
      cm->cmsg_len = CMSG_LEN(sizeof(two));
      memcpy(CMSG_DATA(cm), two, sizeof(two));
      assert(sendmsg(sv[0], &msg, MSG_NOSIGNAL) == (ssize_t)sizeof(msg_buf));
      assert(termsrv_reader_fill(&reader, sv[1]) < 0);
   }

   /* fds still queued when the reader is cleared are closed: ASan's
    * leak checker reports them otherwise */
   for (i = 0; i < 4; i++)
     assert(termsrv_msg_send_fd(sv[0], TSRV_MSG_BACKLOG_PAGE,
                                &id, sizeof(id), mem_fd) == 0);
   assert(termsrv_reader_fill(&reader, sv[1]) == 0);
   termsrv_reader_clear(&reader);

   close(mem_fd);
   close(sv[0]);
   close(sv[1]);
   return 0;
}

int
tytest_termsrv_backlog_map(void)
{
   _Alignas(uint32_t) unsigned char buf[2048];
   _Atomic uint32_t widths[TERMSRV_BACKLOG_PAGE_ENTRIES];
   const uint32_t *got;
   uint32_t off = 0, end, page_id, num_entries, bad;

   memset(widths, 0, sizeof(widths));
   atomic_store(&widths[0], 1);
   atomic_store(&widths[1], 2);
   atomic_store(&widths[2], 3);

   assert(termsrv_backlog_map_page_append(buf, sizeof(buf), &off,
                                          7, 3, widths) == 0);
   assert(termsrv_backlog_map_page_append(buf, sizeof(buf), &off,
                                          8, 0, widths) == 0);
   assert(off == 2 * 2 * sizeof(uint32_t) + 3 * sizeof(uint32_t));
   end = off;

   off = 0;
   assert(termsrv_backlog_map_page_next(buf, end, &off, &page_id,
                                        &num_entries, &got) == 1);
   assert(page_id == 7 && num_entries == 3);
   assert(got[0] == 1 && got[1] == 2 && got[2] == 3);
   assert(termsrv_backlog_map_page_next(buf, end, &off, &page_id,
                                        &num_entries, &got) == 1);
   assert(page_id == 8 && num_entries == 0);
   assert(termsrv_backlog_map_page_next(buf, end, &off, &page_id,
                                        &num_entries, &got) == 0);

   /* truncated in the middle of the widths, or of the page header */
   off = 0;
   assert(termsrv_backlog_map_page_next(buf, 2 * sizeof(uint32_t) + 4, &off,
                                        &page_id, &num_entries, &got) < 0);
   off = 0;
   assert(termsrv_backlog_map_page_next(buf, 4, &off, &page_id,
                                        &num_entries, &got) < 0);

   /* more entries than a page holds */
   bad = TERMSRV_BACKLOG_PAGE_ENTRIES + 1;
   memcpy(buf, &(uint32_t){ 9 }, sizeof(uint32_t));
   memcpy(buf + sizeof(uint32_t), &bad, sizeof(bad));
   memset(buf + 2 * sizeof(uint32_t), 0, bad * sizeof(uint32_t));
   off = 0;
   assert(termsrv_backlog_map_page_next(buf, sizeof(buf), &off, &page_id,
                                        &num_entries, &got) < 0);
   assert(termsrv_backlog_map_page_append(buf, sizeof(buf), &(uint32_t){ 0 },
                                          9, bad, widths) < 0);

   /* a full page that does not fit, and one that fits exactly */
   off = 0;
   assert(termsrv_backlog_map_page_append(buf, 2 * sizeof(uint32_t) + 8,
                                          &off, 1, 3, widths) < 0);
   assert(off == 0);
   assert(termsrv_backlog_map_page_append(buf, 2 * sizeof(uint32_t) + 8,
                                          &off, 1, 2, widths) == 0);
   assert(off == 2 * sizeof(uint32_t) + 8);

   /* after the echoed range of a TermSrvMsgBacklogMapReq */
   off = sizeof(TermSrvMsgBacklogMapReq);
   assert(termsrv_backlog_map_page_append(buf, sizeof(buf), &off,
                                          5, 1, widths) == 0);
   end = off;
   off = sizeof(TermSrvMsgBacklogMapReq);
   assert(termsrv_backlog_map_page_next(buf, end, &off, &page_id,
                                        &num_entries, &got) == 1);
   assert(page_id == 5 && num_entries == 1 && got[0] == 1);
   return 0;
}
#endif
