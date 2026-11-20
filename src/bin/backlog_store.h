#ifndef TERMINOLOGY_BACKLOG_STORE_H_
#define TERMINOLOGY_BACKLOG_STORE_H_ 1

/* A scrollback kept in pages of logical lines (see TermSrvBacklogPage in
 * termsrv.h), whose idle pages are compressed. Pages are identified by
 * consecutive ids; the last page is the head, the only one still written
 * to. Include termpty.h and termsrv.h first. */
typedef struct tag_BacklogStore BacklogStore;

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

/* Store a row of w cells that left the screen. If extends, the row
 * continues the last entry (clamped to TERMSRV_BACKLOG_ENTRY_MAX_CELLS),
 * otherwise it starts a new one. refs tells whether the cells may hold
 * hyperlink ids or blocks, which the store then counts: without, they are
 * not looked at, and must hold none. Returns EINA_FALSE if the row could
 * not be stored. */
Eina_Bool backlog_store_append(BacklogStore *bs, const Termcell *cells,
                               ssize_t w, Eina_Bool extends, Eina_Bool refs);

/* The geometry the store keeps its pages in. */
const BacklogStoreGeometry *backlog_store_geometry(const BacklogStore *bs);

/* Keep the entries of scrollback, rounded up to whole pages of the store's
 * entries_per_page, which does not change: the pages beyond are evicted at
 * once. */
void backlog_store_scrollback_set(BacklogStore *bs, uint32_t scrollback);

/* The cells of the newest entry, in the head page, its width in *w and the
 * id of the head in *page_id. The cells do not move while the entry grows.
 * Returns NULL if the head holds no entry, as when it is new or
 * backlog_store_pop() emptied it: backlog_store_append() always leaves one
 * there. */
Termcell *backlog_store_newest_get(BacklogStore *bs, uint32_t *w,
                                   uint32_t *page_id);

/* Tell the store that cells of page_id were written to, through a mapping
 * that backlog_store_page_get() returned: a compressed copy of the page is
 * stale, and is dropped. */
void backlog_store_page_dirty(BacklogStore *bs, uint32_t page_id);

/* The bytes that the store's pages use: the cells and headers of the raw
 * pages, the blobs and header copies of the compressed ones, and the pages
 * rebuilt from them. */
size_t backlog_store_memory_get(const BacklogStore *bs);

/* Take the newest entry back, to wrap it again. Its cells stay mapped:
 * a reader still pointing at them reads stale cells. If the head is empty,
 * it is dropped and the page before becomes the head again, rebuilt if it
 * was compressed, and the entry comes from that page. A dropped head keeps
 * its holds and comes back, with the same id and memory, as the next head.
 * Returns EINA_FALSE if there is no entry, or if the previous page could not
 * be rebuilt. */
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

/* The memfd of page_id, owned by the store: send it, do not close it, and
 * do not use it past the next call into the store, which may close it. A
 * compressed page is rebuilt into a new memfd, named "ty-export-", and a
 * client that was sent a duplicate keeps it. Returns -1 for an unknown or
 * evicted page, if the rebuild fails, or for an ANON store. */
int backlog_store_page_fd(BacklogStore *bs, uint32_t page_id);

/* The mapping of page_id. A compressed page is rebuilt first, into
 * anonymous memory or into the memfd that backlog_store_page_fd() returns.
 * Hold the page to keep the mapping valid: it then stays valid, even once
 * the page is evicted, until the last backlog_store_release() of the page
 * or backlog_store_free(). Returns NULL for an unknown or evicted page, or
 * if the rebuild fails. */
const TermSrvBacklogPage *backlog_store_page_get(BacklogStore *bs,
                                                 uint32_t page_id);

/* Whether page_id is held, whatever state it is in. */
Eina_Bool backlog_store_page_exists(BacklogStore *bs, uint32_t page_id);

/* Count a client holding page_id, or one letting go of it. Holds do not
 * keep a page from being evicted: an evicted page is gone from the store,
 * but its mappings are only released with its last hold, which must still
 * be released. Unknown ids are ignored. */
void backlog_store_hold(BacklogStore *bs, uint32_t page_id);
void backlog_store_release(BacklogStore *bs, uint32_t page_id);

/* To be called about once a second, with the ecore_time_get() clock.
 * Compresses, on up to two threads, the sealed pages that no client holds
 * and that were idle for 5 seconds, unless they hardly shrink. A page that
 * a client asks for while it is compressed stays as it is. Drops the
 * rebuilt pages that were not used for 60 seconds. A job still running
 * when the store is freed is left to finish by itself. The main loop must
 * run for the jobs to complete. */
void backlog_store_maintain(BacklogStore *bs, double now);

/* Write a TSRV_MSG_BACKLOG_MAP payload into buf for the pages in
 * [first, first + count): the TermSrvMsgBacklogMapReq echo of the range
 * covered, clipped to the pages that exist and to what fits in bufsz, then
 * those pages. Returns the bytes written, 0 if bufsz cannot hold the
 * echo. */
uint32_t backlog_store_map_write(BacklogStore *bs, uint32_t first,
                                 uint32_t count, void *buf, uint32_t bufsz);

#endif
