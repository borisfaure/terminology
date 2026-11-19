#ifndef TERMINOLOGY_TERMD_BACKLOG_H_
#define TERMINOLOGY_TERMD_BACKLOG_H_ 1

/* The scrollback of a tymuxd session, kept once in memfd pages that its
 * clients map read-only (see TermSrvBacklogPage in termsrv.h). Pages are
 * identified by an id that only grows; the last page is the head, the only
 * one still written to. Include termpty.h and termsrv.h first. */
typedef struct tag_TermDBacklog TermDBacklog;

/* A store whose memfds are named "ty-backlog-<name>-<id>", that evicts its
 * oldest pages once the others still hold max_entries entries. Returns NULL
 * on failure. */
TermDBacklog *termd_backlog_new(const char *name, uint32_t max_entries);

void termd_backlog_free(TermDBacklog *bl);

/* Store a row of w cells that left the screen. If extends, the row
 * continues the last entry (clamped to TERMSRV_BACKLOG_ENTRY_MAX_CELLS),
 * otherwise it starts a new one. Returns EINA_FALSE if the row could not be
 * stored. */
Eina_Bool termd_backlog_append(TermDBacklog *bl, const Termcell *cells,
                               ssize_t w, Eina_Bool extends);

/* The id of the oldest page, and how many pages there are up to the head. */
uint32_t termd_backlog_first_id(const TermDBacklog *bl);
uint32_t termd_backlog_count(const TermDBacklog *bl);

/* The memfd of page_id, owned by the store: send it, do not close it.
 * Returns -1 for an unknown or evicted page. */
int termd_backlog_page_fd(TermDBacklog *bl, uint32_t page_id);

/* Whether page_id is held, whatever state it is in. */
Eina_Bool termd_backlog_page_exists(TermDBacklog *bl, uint32_t page_id);

/* Count a client holding page_id, or one letting go of it. Unknown ids are
 * ignored. */
void termd_backlog_hold(TermDBacklog *bl, uint32_t page_id);
void termd_backlog_release(TermDBacklog *bl, uint32_t page_id);

/* Write a TSRV_MSG_BACKLOG_MAP payload into buf for the pages in
 * [first, first + count): the TermSrvMsgBacklogMapReq echo of the range
 * covered, clipped to the pages that exist and to what fits in bufsz, then
 * those pages. Returns the bytes written, 0 if bufsz cannot hold the
 * echo. */
uint32_t termd_backlog_map_write(TermDBacklog *bl, uint32_t first,
                                 uint32_t count, void *buf, uint32_t bufsz);

#endif
