#ifndef TERMINOLOGY_BACKLOG_STORE_H_
#define TERMINOLOGY_BACKLOG_STORE_H_ 1

/* A scrollback kept in pages of logical lines (see TermSrvBacklogPage in
 * termsrv.h), whose idle pages are compressed. Pages are identified by
 * consecutive ids; the last page is the head, the only one still written
 * to. Include termpty.h and termsrv.h first. */
typedef struct tag_BacklogStore BacklogStore;

/* A head that nobody holds is compressed once nothing was appended to it
 * for this long. */
#define BACKLOG_QUIET_SECONDS 10.0

typedef enum
{
   /* pages in anonymous memory, for a store read in-process: it holds no
    * file descriptor, and builds on every system */
   BACKLOG_STORE_ANON,
   /* pages in memfds, that tymuxd hands to its clients; Linux only */
   BACKLOG_STORE_MEMFD
} BacklogStoreBacking;

typedef struct
{
   uint32_t entries_per_page;
   uint32_t max_entries;
   uint32_t header_size;
   size_t   page_size;
} BacklogStoreGeometry;

/* The page geometry for a scrollback of scrollback entries, with pages
 * whose header is a multiple of sys_page_size: entries_per_page is
 * scrollback / 16 rounded up to a power of two within
 * [TERMSRV_BACKLOG_ENTRIES_MIN, TERMSRV_BACKLOG_ENTRIES_MAX], and
 * max_entries is scrollback rounded up to a whole number of pages. */
void backlog_store_geometry_get(uint32_t scrollback, size_t sys_page_size,
                                BacklogStoreGeometry *geo);

/* A store that evicts its oldest pages once the others still hold as many
 * entries as the geometry of scrollback gives. The memfds of a MEMFD
 * store are named "ty-backlog-<name>-<id>". Returns NULL on failure. */
BacklogStore *backlog_store_new(const char *name, BacklogStoreBacking backing,
                                uint32_t scrollback);

/* Frees the store, along with the pages still held: the mappings that
 * backlog_store_page_get() returned are invalid from then on. */
void backlog_store_free(BacklogStore *bs);

/* What backlog_store_append() did with a row */
typedef struct
{
   Termcell *cells;        /* the newest entry, in the head */
   uint32_t  w;            /* its width */
   uint32_t  added;        /* the cells of the row it took */
   Eina_Bool pages_changed; /* a page was added or evicted */
} BacklogStoreSaved;

/* Whether a row starts a new entry or continues the newest one */
typedef enum
{
   BACKLOG_STORE_NEW = 0,
   BACKLOG_STORE_EXTEND = 1,
   /* if the last cell of the newest entry wraps onto the next row */
   BACKLOG_STORE_EXTEND_WRAPPED = 2
} BacklogStoreJoin;

/* Store a row of w cells that left the screen. The row continues the last
 * entry as join says (clamped to TERMSRV_BACKLOG_ENTRY_MAX_CELLS), or
 * starts a new one: it does when backlog_store_pop() emptied the head.
 * refs tells whether the cells may hold hyperlink ids or blocks, which the
 * store then counts: without, they are not looked at, and must hold none.
 * What was done is told in *saved, unless it is NULL. Appending to a head
 * being compressed never waits for the compression, whose result is then
 * dropped. Appending to a compressed head starts its restore: if its
 * thread cannot start, the restore ends at once, and the prefetch callback
 * and the waiters of backlog_store_page_fd_async() are called from within
 * this call, as they may be from page_get, newest_get, page_prefetch and
 * page_fd_async.
 * Returns EINA_FALSE if the row could not be stored. */
Eina_Bool backlog_store_append(BacklogStore *bs, const Termcell *cells,
                               ssize_t w, BacklogStoreJoin join,
                               Eina_Bool refs, BacklogStoreSaved *saved);

#if defined(BINARY_TYTEST)
/* Make the next page creation, or the next link or block id new to its
 * page, fail, once. */
void backlog_store_test_fail_next_page(void);
void backlog_store_test_fail_next_refs(void);
/* Make the next restore fail to start its thread, once: it then ends
 * within the call that started it, as when ecore_thread_run() cannot
 * start the worker. */
void backlog_store_test_fail_next_thread(void);
#endif

/* The geometry the store keeps its pages in. */
const BacklogStoreGeometry *backlog_store_geometry(const BacklogStore *bs);

/* Keep the entries of scrollback, rounded up to whole pages of the store's
 * entries_per_page, which does not change: the pages beyond are evicted at
 * once. */
void backlog_store_scrollback_set(BacklogStore *bs, uint32_t scrollback);

/* The cells of the newest entry, in the head page, its width in *w and the
 * id of the head in *page_id. A compressed head starts its restore, which
 * gives the newest entry back at once. The cells may move when
 * backlog_store_append() grows the head's mapping, which
 * backlog_store_moved_cb_set() reports. Returns NULL if the head holds no
 * entry, as when it is new or backlog_store_pop() emptied it:
 * backlog_store_append() always leaves one there. */
Termcell *backlog_store_newest_get(BacklogStore *bs, uint32_t *w,
                                   uint32_t *page_id);

/* The cells of the newest entry and its width in *w, whatever state the
 * head is in: a compressed head keeps them aside, a head being restored has
 * them back in its mapping. Valid until the next call that may restore the
 * head (append, pop, page_get, page_fd, page_fd_async, page_dirty,
 * newest_get), free, or a return to the main loop. Returns NULL, and 0 in
 * *w, if there is no entry. */
const Termcell *backlog_store_head_tail_get(const BacklogStore *bs,
                                            uint32_t *w);

/* Tell the store that cells of page_id were written to, through a mapping
 * that backlog_store_page_get() returned: a compressed copy of the page is
 * stale, and is dropped. A head being compressed or restored is waited
 * for. */
void backlog_store_page_dirty(BacklogStore *bs, uint32_t page_id);

/* The bytes that the store's pages use: the cells and headers of the raw
 * pages, the blobs, or uncompressed copies, and header copies of the
 * compressed ones, and the pages rebuilt from them. */
size_t backlog_store_memory_get(const BacklogStore *bs);

/* Take the newest entry back, to wrap it again. Its cells stay mapped:
 * a reader still pointing at them reads stale cells. A compressed head, or
 * one being restored, is restored first, which waits for zlib. If the head
 * is empty, it is dropped and the page before becomes the head again,
 * rebuilt or restored if it was compressed or being restored, and the entry
 * comes from that page. A dropped head keeps its holds and comes back, with
 * the same id and memory, as the next head. Returns EINA_FALSE if there is
 * no entry, or if the previous page could not be rebuilt. */
Eina_Bool backlog_store_pop(BacklogStore *bs);

/* Where the store gives back the references that the cells it drops hold on
 * hyperlink ids (Termatt.link_id, 0 meaning none): cb(data, link_id, count)
 * is called, on the main loop, when a page is evicted, even if still held,
 * for the cells backlog_store_pop() takes back, and when the store is
 * freed. A count never exceeds UINT16_MAX: a bigger one comes in several
 * calls. */
void backlog_store_link_release_cb_set(BacklogStore *bs,
                                       void (*cb)(void *data,
                                                  uint16_t link_id,
                                                  uint16_t count),
                                       void *data);

/* As backlog_store_link_release_cb_set() for the references that the cells
 * hold on a block (the id in the bits 18 to 30 of a codepoint with bit 31
 * set): cb(data, block_id, count). */
void backlog_store_block_release_cb_set(BacklogStore *bs,
                                        void (*cb)(void *data,
                                                   uint16_t block_id,
                                                   uint16_t count),
                                        void *data);

/* The id of the oldest page, and how many pages there are up to the head. */
uint32_t backlog_store_first_id(const BacklogStore *bs);
uint32_t backlog_store_count(const BacklogStore *bs);

/* The id after every page the store ever made, those that pop parked
 * included: give it to backlog_store_first_id_set() of the store that
 * replaces this one, so that an id never means two pages to a client. */
uint32_t backlog_store_next_id(const BacklogStore *bs);
/* The id of the first page of a store that has made none yet. */
void backlog_store_first_id_set(BacklogStore *bs, uint32_t first_id);

/* The memfd of page_id, owned by the store: send it, do not close it, and
 * do not use it past the next call into the store, which may close it. A
 * compressed page is rebuilt into a new memfd, named "ty-export-", and a
 * client that was sent a duplicate keeps it. A compressed head, or a page
 * being restored, is restored first, which waits for zlib. Returns -1 for
 * an unknown or evicted page, if the rebuild fails, or for an ANON store. */
int backlog_store_page_fd(BacklogStore *bs, uint32_t page_id);

/* What backlog_store_page_fd() returns, given to done(data, page_id, fd),
 * on the main loop, with the same rules for fd, which is -1 if the page
 * could not be rebuilt or went away meanwhile. A compressed page of a
 * MEMFD store is rebuilt on a thread first, a compressed head, or one being
 * restored, is restored as the head itself: done is then called once that
 * is over, and not at all if the store is freed before. Otherwise done is
 * called before this returns, as it may be if the thread cannot start.
 * The memfd of a rebuild only counts against backlog_store_fd_budget_set()
 * once it is the page's. Returns EINA_FALSE, without calling done, for an
 * unknown or evicted page. */
Eina_Bool backlog_store_page_fd_async(BacklogStore *bs, uint32_t page_id,
                                      void (*done)(void *data,
                                                   uint32_t page_id, int fd),
                                      void *data);

/* The mapping of page_id. A compressed page is rebuilt first, into
 * anonymous memory or into the memfd that backlog_store_page_fd() returns.
 * A compressed head is restored as the head itself, never as a copy, on a
 * thread: its mapping is returned at once, and does not move until the
 * restore ended, which calls the prefetch callback; meanwhile only the
 * entries from backlog_store_page_ready_from() on are readable. Should the
 * blob fail to expand, which is logged, the entries before stay zeros.
 * Hold the page to keep the mapping valid: it then stays valid, even once
 * the page is evicted, until the last backlog_store_release() of the page
 * or backlog_store_free(). The exception is the head, whose mapping may be
 * replaced as it grows: the moved callback is told, and the page must be
 * got again. Returns NULL for an unknown or evicted page, or if the rebuild
 * fails. */
const TermSrvBacklogPage *backlog_store_page_get(BacklogStore *bs,
                                                 uint32_t page_id);

/* The bytes that backlog_store_page_get() maps for page_id, 0 for an unknown
 * page or one that is not rebuilt. A head being restored maps no more than
 * this either. */
size_t backlog_store_page_map_size(BacklogStore *bs, uint32_t page_id);

/* Whether page_id is held, whatever state it is in. */
Eina_Bool backlog_store_page_exists(BacklogStore *bs, uint32_t page_id);

/* Whether backlog_store_page_get() would return page_id without rebuilding
 * or restoring it: it exists and is not compressed or being restored, or was
 * rebuilt already. */
Eina_Bool backlog_store_page_ready(BacklogStore *bs, uint32_t page_id);

/* The index of the first entry of page_id whose cells
 * backlog_store_page_get() already maps: the newest entry the head had when
 * it was compressed, while its restore runs, 0 for any other page. */
uint32_t backlog_store_page_ready_from(const BacklogStore *bs,
                                       uint32_t page_id);

/* Start rebuilding the compressed page_id of an ANON store on a thread, for
 * backlog_store_page_get() to find it rebuilt, or restoring a compressed
 * head of any store, and call the callback set with
 * backlog_store_prefetch_cb_set() on the main loop once that is done, or
 * failed: the page may have been evicted meanwhile. A head being restored
 * is waited for the same way, and its restore calls the callback too when
 * it was started by another call: the callback may then run from within
 * backlog_store_append(), page_get or newest_get, if the restore's thread
 * cannot start. Returns EINA_FALSE, and nothing will be called, if the page
 * needs no rebuild or the job could not be made. The callback may be
 * called before this returns. */
Eina_Bool backlog_store_page_prefetch(BacklogStore *bs, uint32_t page_id);
void backlog_store_prefetch_cb_set(BacklogStore *bs,
                                   void (*cb)(void *data, uint32_t page_id),
                                   void *data);

/* Call cb when the mapping of the head page_id grows for the cells appended
 * to it. It may have moved: what backlog_store_page_get() gave for it must
 * be got again. Called from within backlog_store_append(). */
void backlog_store_moved_cb_set(BacklogStore *bs,
                                void (*cb)(void *data, uint32_t page_id),
                                void *data);

/* Count a client holding page_id, or one letting go of it. Holds do not
 * keep a page from being evicted: an evicted page is gone from the store,
 * but its mappings are only released with its last hold, which must still
 * be released. Unknown ids are ignored. */
void backlog_store_hold(BacklogStore *bs, uint32_t page_id);
void backlog_store_release(BacklogStore *bs, uint32_t page_id);

/* To be called about once a second, with the ecore_time_get() clock.
 * Compresses, on up to two threads, the sealed pages that no client holds
 * and that were idle for 5 seconds, unless they hardly shrink, and the head
 * too once no call saw an append to it for BACKLOG_QUIET_SECONDS, but for
 * its newest entry, which backlog_store_head_tail_get() still reads: what
 * needs the compressed head restores it in place, on a thread, which counts
 * as an append to it. A page that
 * a client asks for while it is compressed stays as it is. Drops the
 * rebuilt pages that were not used for 60 seconds. While the MEMFD stores
 * hold more memfds than backlog_store_fd_budget_set() allows, it first
 * drops the rebuilt pages that no client holds, then compresses the sealed
 * pages of all those stores that no client holds at once, the least
 * recently used first; one that hardly shrinks is copied as it is into
 * ordinary memory, so that its memfd is closed all the same. A job still
 * running when the store is freed is left to finish by itself. The main
 * loop must run for the jobs to complete. Returns whether a later call has
 * work left to do, as long as no page is released, sealed or written to
 * meanwhile. */
Eina_Bool backlog_store_maintain(BacklogStore *bs, double now);

/* The most memfds that the MEMFD stores of the process may hold together,
 * their raw pages and the pages they rebuilt for clients: no limit by
 * default. Beyond it, backlog_store_maintain() and the opening of a new
 * page free some early. Only the stores' own memfds count: not the
 * duplicates that are still on their way to clients. */
void backlog_store_fd_budget_set(uint32_t max_raw_fds);
/* The memfds that the MEMFD stores of the process hold. */
uint32_t backlog_store_raw_fds_get(void);

/* Write a TSRV_MSG_BACKLOG_MAP payload into buf for the pages in
 * [first, first + count): the TermSrvMsgBacklogMapReq echo of the range
 * covered, clipped to the pages that exist and to what fits in bufsz, then
 * those pages. Returns the bytes written, 0 if bufsz cannot hold the
 * echo. */
uint32_t backlog_store_map_write(BacklogStore *bs, uint32_t first,
                                 uint32_t count, void *buf, uint32_t bufsz);

#endif
