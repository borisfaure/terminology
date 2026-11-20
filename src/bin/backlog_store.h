#ifndef TERMINOLOGY_BACKLOG_STORE_H_
#define TERMINOLOGY_BACKLOG_STORE_H_ 1

/* The scrollback of a tymuxd session, kept once in memfd pages that its
 * clients map read-only (see TermSrvBacklogPage in termsrv.h). Pages are
 * identified by an id that only grows; the last page is the head, the only
 * one still written to. Include termpty.h and termsrv.h first. */
typedef struct tag_BacklogStore BacklogStore;

/* A store whose memfds are named "ty-backlog-<name>-<id>", that evicts its
 * oldest pages once the others still hold max_entries entries. Returns NULL
 * on failure. */
BacklogStore *backlog_store_new(const char *name, uint32_t max_entries);

void backlog_store_free(BacklogStore *bs);

/* Store a row of w cells that left the screen. If extends, the row
 * continues the last entry (clamped to TERMSRV_BACKLOG_ENTRY_MAX_CELLS),
 * otherwise it starts a new one. Returns EINA_FALSE if the row could not be
 * stored. */
Eina_Bool backlog_store_append(BacklogStore *bs, const Termcell *cells,
                               ssize_t w, Eina_Bool extends);

/* The id of the oldest page, and how many pages there are up to the head. */
uint32_t backlog_store_first_id(const BacklogStore *bs);
uint32_t backlog_store_count(const BacklogStore *bs);

/* The memfd of page_id, owned by the store: send it, do not close it, and
 * do not use it past the next call into the store, which may close it. A
 * compressed page is rebuilt into a new memfd, named "ty-export-", and a
 * client that was sent a duplicate keeps it. Returns -1 for an unknown or
 * evicted page, or if the rebuild fails. */
int backlog_store_page_fd(BacklogStore *bs, uint32_t page_id);

/* Whether page_id is held, whatever state it is in. */
Eina_Bool backlog_store_page_exists(BacklogStore *bs, uint32_t page_id);

/* Count a client holding page_id, or one letting go of it. Unknown ids are
 * ignored. */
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
