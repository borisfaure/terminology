#ifndef TERMINOLOGY_TERMSRV_H_
#define TERMINOLOGY_TERMSRV_H_ 1

/* Wire protocol between tymuxd and its clients.
 *
 * A client connects to the daemon's unix socket, sends ATTACH and receives
 * ATTACHED along with a read-only memfd (SCM_RIGHTS) holding the screen: a
 * TermSrvShmHeader followed by rows * cols TermSrvCell, row 0 at the top.
 * The daemon then sends NOTIFY whenever the screen was updated. */

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <sys/types.h>
#include <stdatomic.h>
#include <sys/un.h>
#include <Eina.h>

#include "termsrv_types.h"

#define TERMSRV_SHM_MAGIC        0x544D5348u /* "TMSH" */
#define TERMSRV_SHM_VERSION      1u
/* An 8K panel (7680x4320) with the smallest bundled font, 4x6, holds 1920
 * columns in landscape and 7680 / 6 = 1280 rows in portrait. Only the cells
 * of the current size are ever touched, so the rest of the screen memory
 * never becomes resident. */
#define TERMSRV_MAX_COLS         1920
#define TERMSRV_MAX_ROWS         1280
#define TERMSRV_NAME_MAX         64
/* Bounds what a peer can make the other end buffer. The largest message
 * sent is a chunk of typed or pasted input, which senders split. */
#define TERMSRV_MAX_MSG_PAYLOAD  (1u << 16)

/* write_seq is a sequence lock over the rest of the header and the cells.
 * The daemon makes it odd while it writes a frame and even again once the
 * frame is complete: see termsrv_shm_write_begin(), termsrv_shm_write_end()
 * and termsrv_shm_read(). */
typedef struct
{
   uint32_t         magic;
   uint32_t         version;
   uint32_t         cols;
   uint32_t         rows;
   uint32_t         cursor_x;
   uint32_t         cursor_y;
   uint8_t          cursor_visible;
   uint8_t          _pad[7];
   _Atomic uint64_t write_seq;
} TermSrvShmHeader;

/* The daemon copies termpty's Termcell verbatim into the shared memory.
 * These mirror Termatt and Termcell for clients that do not link EFL: the
 * daemon checks the sizes match at build time and tytest checks the bit
 * layout (tytest_termsrv_cell_layout). */
typedef struct
{
   uint32_t       fg : 24;
   uint32_t       fgrgb : 1;
   uint32_t       bold : 1;
   uint32_t       faint : 1;
   uint32_t       italic : 1;
   uint32_t       dblwidth : 1;
   uint32_t       underline : 1;
   uint32_t       blink : 1;
   uint32_t       blink2 : 1;
   uint32_t       bg : 24;
   uint32_t       bgrgb : 1;
   uint32_t       inverse : 1;
   uint32_t       invisible : 1;
   uint32_t       strike : 1;
   uint32_t       fg256 : 1;
   uint32_t       bg256 : 1;
   uint32_t       fgintense : 1;
   uint32_t       bgintense : 1;
   unsigned short autowrapped : 1;
   unsigned short newline : 1;
   unsigned short fraktur : 1;
   unsigned short framed : 1;
   unsigned short encircled : 1;
   unsigned short overlined : 1;
   unsigned short tab_inserted : 1;
   unsigned short tab_last : 1;
   unsigned short bit_padding : 8;
   uint16_t       link_id;
} TermSrvAtt;

typedef struct
{
   uint32_t   codepoint;
   TermSrvAtt att;
} TermSrvCell;

#define TERMSRV_SHM_HEADER_SIZE  4096u
#define TERMSRV_SHM_TOTAL_SIZE \
   (TERMSRV_SHM_HEADER_SIZE + \
    (size_t)TERMSRV_MAX_COLS * TERMSRV_MAX_ROWS * sizeof(TermSrvCell))
#define TERMSRV_SHM_CELLS(shm) \
   ((TermSrvCell *)((uint8_t *)(shm) + TERMSRV_SHM_HEADER_SIZE))

/* A backlog page is a memfd: a header_size header, then the cells of its
 * entries packed with no gap, entry_off[] in cells. The header is the
 * TermSrvBacklogPage fields followed by entry_off[entries_per_page] and
 * entry_w[entries_per_page]; header_size is a multiple of the system page
 * size so the cells start page aligned. A page takes no new entry once it
 * holds entries_per_page entries or TERMSRV_BACKLOG_PAGE_SEAL_CELLS cells.
 * The entry in progress may still grow to TERMSRV_BACKLOG_ENTRY_MAX_CELLS,
 * so it always fits. The head may also give its newest entries back, when
 * the screen is resized: num_entries and the last entry_w then go down,
 * and the page before may become the head again. The cells stay mapped.
 * The memfd is sparse: only the cells actually written take memory. */
#define TERMSRV_BACKLOG_MAGIC              0x544D4250u /* "TMBP" */
#define TERMSRV_BACKLOG_VERSION            1u
#define TERMSRV_BACKLOG_ENTRIES_MIN        64u
#define TERMSRV_BACKLOG_ENTRIES_MAX        4096u
#define TERMSRV_BACKLOG_PAGE_SEAL_CELLS    (1u << 20)
#define TERMSRV_BACKLOG_ENTRY_MAX_CELLS    ((1u << 22) - 1) /* Termsave.w */
/* the smallest system page: every header_size is a multiple of it */
#define TERMSRV_BACKLOG_HEADER_ALIGN       4096u

typedef struct
{
   uint32_t         magic;
   uint32_t         version;
   uint32_t         page_id;
   _Atomic uint32_t num_entries;     /* release-stored after the entry */
   uint32_t         header_size;     /* bytes, a multiple of the system page */
   uint32_t         entries_per_page;
   /* bumped, release-stored, each time an entry is taken back: the entries
    * after it may then reuse its offset and get new widths */
   _Atomic uint32_t generation;
   /* then uint32_t entry_off[entries_per_page] (in cells), then
    * _Atomic uint32_t entry_w[entries_per_page] */
} TermSrvBacklogPage;

static inline uint32_t *
termsrv_backlog_entry_off(TermSrvBacklogPage *page)
{
   return (uint32_t *)(page + 1);
}

/* entries_per_page is the value the caller trusts, not the shared
 * header's. */
static inline _Atomic uint32_t *
termsrv_backlog_entry_w(TermSrvBacklogPage *page, uint32_t entries_per_page)
{
   return (_Atomic uint32_t *)(termsrv_backlog_entry_off(page) +
                               entries_per_page);
}

static inline size_t
termsrv_backlog_header_size(uint32_t entries_per_page, size_t sys_page_size)
{
   size_t need = sizeof(TermSrvBacklogPage) +
      2 * sizeof(uint32_t) * (size_t)entries_per_page;

   if (sys_page_size == 0)
     sys_page_size = 4096;

   return (need + sys_page_size - 1) / sys_page_size * sys_page_size;
}

static inline size_t
termsrv_backlog_page_size(uint32_t header_size)
{
   return (size_t)header_size +
      ((size_t)TERMSRV_BACKLOG_PAGE_SEAL_CELLS +
       TERMSRV_BACKLOG_ENTRY_MAX_CELLS) * sizeof(TermSrvCell);
}

typedef enum
{
   TSRV_MSG_ATTACH   = 1,  /* client: TermSrvAttachMode as one byte, optional */
   TSRV_MSG_ATTACHED = 2,  /* daemon: TermSrvMsgAttached + screen memfd */
   TSRV_MSG_DETACH   = 3,  /* client */
   TSRV_MSG_INPUT    = 4,  /* client: bytes to write to the pty */
   TSRV_MSG_RESIZE   = 5,  /* client: TermSrvMsgResize */
   TSRV_MSG_NOTIFY   = 6,  /* daemon: TermSrvMsgNotify */
   TSRV_MSG_TITLE    = 7,  /* daemon: nul-terminated title */
   TSRV_MSG_BELL     = 8,  /* daemon */
   TSRV_MSG_EXIT     = 9,  /* daemon: TermSrvMsgExit, the shell exited */
   TSRV_MSG_PAUSE    = 10, /* daemon: another client took over the input */
   TSRV_MSG_RESUME   = 11, /* daemon: the client that took over left */
   /* 12 and 13 are retired: the backlog used to be streamed in them */
   /* client: ask for a backlog page, TermSrvMsgBacklogPageId. An unknown
    * or evicted page gets no reply. */
   TSRV_MSG_BACKLOG_PAGE_REQ = 14,
   /* daemon: TermSrvMsgBacklogPageId, then the page memfd over SCM_RIGHTS,
    * or no fd if the page exists but cannot be served */
   TSRV_MSG_BACKLOG_PAGE = 15,
   /* client: done with a page, TermSrvMsgBacklogPageId */
   TSRV_MSG_BACKLOG_PAGE_RELEASE = 16,
   /* client: TermSrvMsgBacklogMapReq */
   TSRV_MSG_BACKLOG_MAP_REQ = 17,
   /* daemon: a TermSrvMsgBacklogMapReq echoing the range covered, then per
    * page what termsrv_backlog_map_page_append() packs */
   TSRV_MSG_BACKLOG_MAP = 18,
   TSRV_MSG_LAST     = TSRV_MSG_BACKLOG_MAP
} TermSrvMsgType;

typedef struct
{
   uint32_t type;
   uint32_t size; /* payload bytes following this header */
} TermSrvMsgHdr;

typedef struct
{
   uint32_t cols;
   uint32_t rows;
   int32_t  shell_pid; /* -1 if unknown */
   uint32_t first_page_id; /* backlog pages held, the last one is the head */
   uint32_t page_count; /* 0: an empty store with no head, as after a reset
                         * until rows are saved: nothing to ask for */
} TermSrvMsgAttached;

typedef struct
{
   uint32_t cols;
   uint32_t rows;
} TermSrvMsgResize;

/* write_seq of the frame just published, and the input modes currently set
 * by the application, for clients that encode keys and mouse events
 * themselves. mouse_mode and mouse_ext hold termpty's MOUSE_* values. */
typedef struct
{
   uint64_t write_seq;
   uint8_t  appcursor;
   uint8_t  appkeypad;
   uint8_t  mouse_mode;
   uint8_t  mouse_ext;
   uint8_t  bracketed_paste;
   uint8_t  focus_reporting;
   uint8_t  reserved[2];
   uint32_t first_page_id; /* backlog pages held, the last one is the head */
   uint32_t page_count; /* 0: an empty store with no head, as after a reset
                         * until rows are saved: nothing to ask for */
} TermSrvMsgNotify;

typedef struct
{
   int32_t exit_code;
} TermSrvMsgExit;

typedef struct
{
   uint32_t page_id;
} TermSrvMsgBacklogPageId;

typedef struct
{
   uint32_t first_page_id;
   uint32_t count;
} TermSrvMsgBacklogMapReq;

/* A frame read from the shared memory with termsrv_shm_read() */
typedef struct
{
   uint64_t seq;
   uint32_t cols;
   uint32_t rows;
   uint32_t cursor_x;
   uint32_t cursor_y;
   uint8_t  cursor_visible;
} TermSrvFrame;

/* Bracket the update of the header fields and cells of shm, by its only
 * writer. termsrv_shm_write_end() returns the new, even, write_seq. */
void termsrv_shm_write_begin(TermSrvShmHeader *shm);
uint64_t termsrv_shm_write_end(TermSrvShmHeader *shm);

/* Copy a consistent frame out of shm: the header fields to *frame and the
 * frame->cols * frame->rows cells to cells, which holds capacity of them.
 * Returns 0 on success, 1 if the frame is consistent but has more cells than
 * capacity: *frame is set and no cell is copied, so the caller can grow its
 * buffer to frame->cols * frame->rows and read again. Returns -1 if the
 * frame kept changing while being copied or is invalid: try again once the
 * daemon notifies the next one. */
int termsrv_shm_read(const TermSrvShmHeader *shm, TermSrvFrame *frame,
                     TermSrvCell *cells, size_t capacity);

/* Returns 0 if name can be used as a tymux name, -1 otherwise. */
int termsrv_name_check(const char *name);

/* Ctrl+b d, as in tmux: the detach chord shared by every client that reads
 * raw keyboard bytes on behalf of a user (the command line client in
 * tymux.c, and the native client's key input in termtymux.c). */
#define TERMSRV_CHORD_PREFIX 0x02
#define TERMSRV_CHORD_KEY    'd'

/* Holds a Ctrl+b seen at the end of one termsrv_chord_filter() call so a
 * chord split across two calls (Ctrl+b at the end of one read or key,
 * 'd' at the start of the next) is still recognized. Zero it before use. */
typedef struct
{
   int prefix_pending;
} TermSrvChord;

/* Appends in[0..in_len) to out, an Eina_Binbuf the caller owns (and should
 * reset before each call it wants to start fresh, to reuse one binbuf
 * across many calls instead of allocating one per keystroke), leaving out
 * the "Ctrl+b d" detach chord. A Ctrl+b followed by any other byte, Ctrl+b
 * included, is forwarded with it, so Ctrl+b still reaches the application.
 * A Ctrl+b ending in is held in *chord and resolved by the next call.
 *
 * Returns EINA_TRUE when the chord completed: out holds only the bytes
 * before it, and the rest of in must be ignored, as it was typed after the
 * detach. Returns EINA_FALSE otherwise, with out holding what to
 * forward. */
Eina_Bool termsrv_chord_filter(TermSrvChord *chord, const char *in,
                               int in_len, Eina_Binbuf *out);

/* Flushes a Ctrl+b held in *chord (chord->prefix_pending) by appending it
 * to out, an Eina_Binbuf the caller owns, and clears prefix_pending; does
 * nothing if none was held. For input that must never be scanned for the
 * rest of the chord, such as pasted text: a held Ctrl+b was still actually
 * typed and has to reach the application, but nothing in that other input
 * can complete "Ctrl+b d", so it is forwarded on its own instead of being
 * handed to termsrv_chord_filter() ahead of it. Returns EINA_TRUE if a
 * byte was held, EINA_FALSE otherwise. */
Eina_Bool termsrv_chord_flush(TermSrvChord *chord, Eina_Binbuf *out);

/* Fill buf with $XDG_RUNTIME_DIR/terminology/tymux, or
 * /tmp/terminology/tymux when XDG_RUNTIME_DIR is unset.
 * Returns 0 on success, -1 if buf is too small. */
int termsrv_tymux_dir(char *buf, size_t bufsz);

/* Fill buf with the socket path of the tymux called name.
 * Returns 0 on success, -1 if the name is invalid or buf too small. */
int termsrv_socket_path(const char *name, char *buf, size_t bufsz);

/* Create the directory returned by termsrv_tymux_dir() and its parent, mode
 * 0700, if they do not exist, and check that they belong to the user and
 * that other users cannot write in them. Returns 0 on success, -1 with
 * errno set. */
int termsrv_ensure_tymux_dir(void);

/* Connect to the tymux called name. A socket nobody listens on anymore is
 * removed. Returns the connected socket, or -1 with errno set. */
int termsrv_connect(const char *name);

/* Create the listening socket of the tymux called name and fill sa with
 * its final address, for unlink() on shutdown. The socket file appears at
 * its final path only once listen() has been called, atomically, so a peer
 * connecting to it never sees it bound but not listening and mistakes it
 * for a stale socket to unlink. Returns the socket, or -1 with errno set:
 * EEXIST when a daemon already listens on the name. */
int termsrv_listen_socket_new(const char *name, struct sockaddr_un *sa);

/* The pid of the tymuxd listening on sock, a socket termsrv_connect()
 * returned, as the kernel recorded it when the daemon started listening.
 * Returns -1 with errno set on error, EPERM if the daemon belongs to
 * another user. */
pid_t termsrv_daemon_pid(int sock);

/* Ask the tymuxd listening on sock, a socket termsrv_connect() returned,
 * to end its session by sending it SIGTERM. Returns 0 on success, -1 on
 * error with errno set, EPERM if the daemon belongs to another user. */
int termsrv_daemon_kill(int sock);

/* Start tymuxd for name in the background, detached from the calling
 * terminal, and wait until it accepts connections. The tymuxd installed
 * next to the running program is preferred over the one in $PATH so that
 * both ends speak the same protocol. Returns 0 on success, -1 on error. */
int termsrv_daemon_spawn(const char *name);

/* Parse the payload of ATTACH. An empty payload means TSRV_ATTACH_HIJACK.
 * Returns 0 on success, -1 if the mode is unknown. */
int termsrv_attach_mode_parse(const void *payload, uint32_t size,
                              TermSrvAttachMode *mode);

/* Send a message. Never raises SIGPIPE: a client going away must not kill
 * the daemon. On a non-blocking socket, a message that does not fit in the
 * socket buffer is an error: the stream is then out of step and must be
 * closed. Returns 0 on success, -1 on error. */
int termsrv_msg_send(int fd, TermSrvMsgType type,
                     const void *payload, uint32_t size);

/* Like termsrv_msg_send(), passing pass_fd along (SCM_RIGHTS) unless it is
 * negative. The caller keeps its own copy of pass_fd. */
int termsrv_msg_send_fd(int fd, TermSrvMsgType type,
                        const void *payload, uint32_t size, int pass_fd);

#if defined(__linux__)
# include <errno.h>
# include <fcntl.h>

/* Seals memfd fd, which the caller has already mapped for writing, against
 * resizing and against any new write: a peer that truncates it would make
 * whoever touches a mapping raise SIGBUS, and a peer that can write to it
 * could change what the daemon reads back. Whoever is handed fd, read-only
 * or not, or reopens it, can then only map it read-only. The mappings made
 * before keep their access. Linux before 5.1 has no F_SEAL_FUTURE_WRITE:
 * there only the read-only fds peers are handed protect the memfd.
 * Returns 0 on success, -1 on error. */
static inline int
termsrv_memfd_seal(int fd)
{
   if (fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW) < 0)
     return -1;
# if defined(F_SEAL_FUTURE_WRITE)
   if ((fcntl(fd, F_ADD_SEALS, F_SEAL_FUTURE_WRITE) < 0) && (errno != EINVAL))
     return -1;
# endif
   return 0;
}
#endif

/* A read-only fd of the file that fd opens, for a peer: a reopen, as a
 * duplicate would share the read-write access of fd. Returns -1 on
 * error. */
int termsrv_fd_read_only(int fd);

/* Gathers the bytes of a connection until they make whole messages.
 * Zero it before use. */
typedef struct
{
   Eina_Binbuf *buf;
   size_t       start; /* first byte of buf not yet consumed */
   int          eof;   /* the peer will send nothing more */
   uint64_t     base;  /* stream offset of the first byte of buf */
   /* file descriptors received and not yet handed over, each with the
    * stream offset where the read that brought it ended */
   struct {
      int      fd;
      uint64_t end;
   }           *fds;
   unsigned int fds_count;
   unsigned int fds_cap;
} TermSrvReader;

/* How many passed descriptors a reader queues before it stops reading */
#define TERMSRV_READER_FDS_MAX 64

/* Read what fd has available, without blocking, so that it is not reported
 * readable again for the same bytes. A file descriptor passed along is
 * kept, close-on-exec, for termsrv_reader_next_fd(). Returns 0, or -1 on
 * error (end of file sets reader->eof). It stops reading, leaving the rest
 * in the socket, once TERMSRV_READER_FDS_MAX descriptors are queued, so the
 * caller must take the messages out with termsrv_reader_next*() after every
 * fill, until they return 0: that frees the queue, and a level-triggered
 * handler fires again for what is left. */
int termsrv_reader_fill(TermSrvReader *reader, int fd);

/* Take the next whole message out of reader. On success returns its type
 * and sets *payload_out to a malloc'd copy of the payload (NULL if empty)
 * that the caller frees. A file descriptor that came with the message is
 * closed. Returns 0 if no whole message is there, -1 if the stream is
 * invalid. */
int termsrv_reader_next(TermSrvReader *reader,
                        void **payload_out, uint32_t *size_out);

/* Like termsrv_reader_next(), and *fd_out is the file descriptor that came
 * with the message, owned by the caller, or -1 if it had none. */
int termsrv_reader_next_fd(TermSrvReader *reader,
                           void **payload_out, uint32_t *size_out,
                           int *fd_out);

/* Frees the reader, closing the file descriptors not handed over. */
void termsrv_reader_clear(TermSrvReader *reader);

/* Send ATTACHED with the screen memfd. Returns 0 on success, -1 on error. */
int termsrv_send_attached(int fd, int shm_fd,
                          uint32_t cols, uint32_t rows, int32_t shell_pid,
                          uint32_t first_page_id, uint32_t page_count);

/* Receive ATTACHED, blocking, before any other message: it must not go
 * through a TermSrvReader, which would lose the file descriptor that comes
 * with it. On success *shm_fd_out is the screen memfd, owned by the caller.
 * Returns 0 on success, -1 on error. */
int termsrv_recv_attached(int fd, int *shm_fd_out,
                          TermSrvMsgAttached *attached_out);

/* The payload of TSRV_MSG_BACKLOG_MAP is a TermSrvMsgBacklogMapReq, then per
 * page its page_id and num_entries as uint32_t, followed by num_entries
 * uint32_t widths in cells. Inline, as the page store builds where the
 * rest of the protocol does not.
 *
 * Append one page to buf (of bufsz bytes, *off already used, at least
 * sizeof(TermSrvMsgBacklogMapReq) once the echoed range is written). widths
 * is TermSrvBacklogPage.entry_w of the page. Returns 0 on success, -1 if it
 * does not fit or has more than TERMSRV_BACKLOG_ENTRIES_MAX entries. */
static inline int
termsrv_backlog_map_page_append(void *buf, uint32_t bufsz, uint32_t *off,
                                uint32_t page_id, uint32_t num_entries,
                                const _Atomic uint32_t *widths)
{
   uint64_t need = 2 * sizeof(uint32_t) +
      (uint64_t)num_entries * sizeof(uint32_t);
   unsigned char *out = buf;
   uint32_t i;

   if (num_entries > TERMSRV_BACKLOG_ENTRIES_MAX ||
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

/* Read the page at *off in payload, and advance *off. *widths points into
 * payload, aligned for uint32_t if payload is. Returns 1 for a
 * page, 0 at the end of the payload, -1 if it is malformed. */
static inline int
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
   if (count > TERMSRV_BACKLOG_ENTRIES_MAX ||
       (uint64_t)count * sizeof(uint32_t) >
       (uint64_t)(size - *off - 2 * sizeof(uint32_t)))
     return -1;
   memcpy(page_id, in + *off, sizeof(*page_id));
   *num_entries = count;
   *widths = (const uint32_t *)(in + *off + 2 * sizeof(uint32_t));
   *off += 2 * sizeof(uint32_t) + count * (uint32_t)sizeof(uint32_t);
   return 1;
}

#endif
