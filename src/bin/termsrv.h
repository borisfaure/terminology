#ifndef TERMINOLOGY_TERMSRV_H_
#define TERMINOLOGY_TERMSRV_H_ 1

/* Wire protocol between tymuxd and its clients.
 *
 * A client connects to the daemon's unix socket, sends ATTACH and receives
 * ATTACHED along with a memfd (SCM_RIGHTS) holding the screen: a
 * TermSrvShmHeader followed by rows * cols TermSrvCell, row 0 at the top.
 * The daemon then sends NOTIFY whenever the screen was updated. */

#include <stdint.h>
#include <stddef.h>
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

/* A backlog page is a memfd: a TERMSRV_BACKLOG_HEADER_SIZE header, then the
 * cells of its entries packed with no gap, entry_off[] in cells. A page takes
 * no new entry once it holds TERMSRV_BACKLOG_PAGE_ENTRIES entries or
 * TERMSRV_BACKLOG_PAGE_SEAL_CELLS cells. The entry in progress may still
 * grow to TERMSRV_BACKLOG_ENTRY_MAX_CELLS, so it always fits. The memfd is
 * sparse: only the cells actually written take memory. */
#define TERMSRV_BACKLOG_MAGIC              0x544D4250u /* "TMBP" */
#define TERMSRV_BACKLOG_VERSION            1u
#define TERMSRV_BACKLOG_PAGE_ENTRIES       256u
#define TERMSRV_BACKLOG_PAGE_SEAL_CELLS    (1u << 20)
#define TERMSRV_BACKLOG_ENTRY_MAX_CELLS    ((1u << 22) - 1) /* Termsave.w */
#define TERMSRV_BACKLOG_HEADER_SIZE        4096u
#define TERMSRV_BACKLOG_PAGE_SIZE \
   (TERMSRV_BACKLOG_HEADER_SIZE + \
    ((size_t)TERMSRV_BACKLOG_PAGE_SEAL_CELLS + \
     TERMSRV_BACKLOG_ENTRY_MAX_CELLS) * sizeof(TermSrvCell))

typedef struct
{
   uint32_t         magic;
   uint32_t         version;
   uint32_t         page_id;
   _Atomic uint32_t num_entries;     /* release-stored after the entry */
   uint32_t         entry_off[TERMSRV_BACKLOG_PAGE_ENTRIES]; /* in cells */
   _Atomic uint32_t entry_w[TERMSRV_BACKLOG_PAGE_ENTRIES];   /* only grows */
} TermSrvBacklogPage;

_Static_assert(sizeof(TermSrvBacklogPage) <= TERMSRV_BACKLOG_HEADER_SIZE,
               "the backlog page header must fit its header area");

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
   /* daemon: one or more lines that entered the backlog, packed with
    * termsrv_backlog_line_append() and read back with
    * termsrv_backlog_line_next(); sent for lines already in the backlog
    * right after ATTACHED, and again for every line that scrolls off the
    * screen afterwards. */
   TSRV_MSG_BACKLOG  = 12,
   /* daemon: the client's shadow backlog is stale and must be discarded
    * before the fresh snapshot that immediately follows, in one or more
    * TSRV_MSG_BACKLOG messages, is applied. Sent either because this
    * client fell behind on TSRV_MSG_BACKLOG and stopped receiving it for
    * a while, or because the daemon's own backlog was cleared (CSI 3 J,
    * RIS). NOTIFY and screen updates were not affected and need no such
    * reset. */
   TSRV_MSG_BACKLOG_RESET = 13,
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

/* Backlog lines are packed one after another in a TSRV_MSG_BACKLOG
 * payload, each as a uint32_t cell count followed by that many
 * TermSrvCell, so several lines can share one message within the
 * TERMSRV_MAX_MSG_PAYLOAD cap.
 *
 * Append one line to buf (of bufsz bytes, *off already used). Returns 0 on
 * success, -1 if it does not fit. */
int termsrv_backlog_line_append(void *buf, uint32_t bufsz, uint32_t *off,
                                uint32_t cols, const TermSrvCell *cells);

/* Take the next line out of a TSRV_MSG_BACKLOG payload of size bytes,
 * starting at *off (0 on the first call), and advance *off past it.
 * Returns 1 and sets cols_out and cells_out (pointing inside payload) when a
 * line was read, 0 once *off reaches size, -1 if the payload is
 * malformed. */
int termsrv_backlog_line_next(const void *payload, uint32_t size,
                              uint32_t *off, uint32_t *cols_out,
                              const TermSrvCell **cells_out);

/* The payload of TSRV_MSG_BACKLOG_MAP is a TermSrvMsgBacklogMapReq, then per
 * page its page_id and num_entries as uint32_t, followed by num_entries
 * uint32_t widths in cells.
 *
 * Append one page to buf (of bufsz bytes, *off already used, at least
 * sizeof(TermSrvMsgBacklogMapReq) once the echoed range is written). widths
 * is TermSrvBacklogPage.entry_w of the page. Returns 0 on success, -1 if it
 * does not fit or has more than TERMSRV_BACKLOG_PAGE_ENTRIES entries. */
int termsrv_backlog_map_page_append(void *buf, uint32_t bufsz, uint32_t *off,
                                    uint32_t page_id, uint32_t num_entries,
                                    const _Atomic uint32_t *widths);

/* Read the page at *off in payload, and advance *off. *widths points into
 * payload, aligned for uint32_t if payload is. Returns 1 for a
 * page, 0 at the end of the payload, -1 if it is malformed. */
int termsrv_backlog_map_page_next(const void *payload, uint32_t size,
                                  uint32_t *off, uint32_t *page_id,
                                  uint32_t *num_entries,
                                  const uint32_t **widths);

#endif
