#ifndef TERMINOLOGY_BACKLOG_VIEW_H_
#define TERMINOLOGY_BACKLOG_VIEW_H_ 1

/* The entries of a Termpty's backlog, over the pages of a backlog store
 * (see TermSrvBacklogPage in termsrv.h) that a source hands out: each entry
 * points into the mapping of its page, or into a shared read-only blank
 * while the page is not mapped. Only the pages around the viewport are kept
 * mapped, and at the bottom those that backlog_view_focus_set() tells.
 * Include termpty.h and termsrv.h first. */

typedef struct tag_BacklogView BacklogView;

/* Where the pages come from. A request returns EINA_FALSE when it could not
 * be made, to be made again later; it is answered, then or later, with
 * backlog_view_page_set() or backlog_view_map_set(). page_release() lets
 * go of a page that backlog_view_page_set() handed over. */
typedef struct
{
   Eina_Bool (*page_request)(void *data, uint32_t page_id);
   void      (*page_release)(void *data, uint32_t page_id);
   Eina_Bool (*map_request)(void *data, uint32_t first, uint32_t count);
} BacklogViewSource;

/* A backlog page, as the view knows it. Each entry of it that the pty holds
 * points into the mapping, or into the blank while it is not mapped. */
typedef struct
{
   uint32_t                  id;
   const TermSrvBacklogPage *mapped;     /* or NULL */
   size_t                    map_size;   /* to unmap it with, 0 if the
                                          * source keeps the mapping */
   size_t                    mapped_size;      /* bytes the mapping holds:
                                                * map_size, or what the store
                                                * mapped if it keeps it */
   uint32_t                  header_size;      /* of the mapping, checked */
   uint32_t                  entries_per_page; /* when it was handed over:
                                                * not the header's */
   uint32_t                 *widths;     /* final widths, or NULL if unknown */
   uint32_t                  num_widths;
   uint32_t                  dropped;    /* entries that left the ring from
                                          * its old end, before those the
                                          * pty holds */
   uint32_t                  pushed;     /* entries the pty holds */
   uint32_t                  last_w;     /* width the last of them was given */
   uint32_t                  generation; /* of the mapping, when they were
                                          * pointed at its cells */
   uint32_t                  ready_from; /* the entries before point at the
                                          * blank while a thread restores
                                          * their cells */
   Eina_Bool                 failed;     /* could not be mapped, not asked
                                          * again before the range of pages
                                          * changes or the viewport moves */
   Eina_Bool                 map_asked;  /* in a map request, not asked again
                                          * before the next range or a move
                                          * of the viewport, unless the reply
                                          * made progress */
} BacklogViewPage;

struct tag_BacklogView
{
   Termpty                *ty;
   BacklogViewSource       src;
   void                   *data;
   /* an in-process store the view is its own source of, or NULL */
   struct tag_BacklogStore *store;
   uint32_t                store_first_id; /* the range last followed */
   uint32_t                store_count;
   Eina_Bool               stale; /* rows were saved since it synced */
   /* mapped only for a read, outside of the window */
   uint32_t                read_page_id;
   Eina_Bool               read_page;
   BacklogViewPage        *pages;       /* consecutive ids, oldest first */
   unsigned int            pages_count;
   unsigned int            pages_cap;
   uint32_t                pages_next_id; /* the id after the newest page */
   uint32_t                pushed_total;  /* sum of the pages' pushed */
   unsigned int            settled;       /* the pages before are left
                                           * alone by syncs */
   uint32_t                page_pending_id;
   Eina_Bool               page_pending;  /* a page request waits */
   Eina_Bool               map_pending;   /* a map request waits */
   uint32_t                map_first;     /* its first page id */
   uint32_t                map_count;     /* and its page count */
   Eina_Bool               source_lost;   /* nothing is asked or released */
   Eina_Bool               changed;       /* entries changed since the last
                                           * backlog_view_sync() */
   Eina_Bool               viewport_scrolled; /* else at the bottom */
   uint32_t                anchor_id;     /* page at the top of the viewport */
   Eina_Bool               released;      /* a release pass ran */
   uint32_t                release_anchor_id; /* anchor_id of the last pass */
   Ecore_Idler            *release_idler;
   Eina_Bool               focused;
   /* output reached the backlog since quiet_timer last looked */
   Eina_Bool               output_seen;
   /* armed while output keeps the view active */
   Ecore_Timer            *quiet_timer;
   /* a copy of the newest entry, that a local view points it at while it
    * does not hold the head, tail_page_id */
   Termcell               *tail;
   uint32_t                tail_page_id;
};

/* A view filling the backlog of ty, which has no store of its own, from the
 * pages of src. ty must outlive the view. Returns NULL on failure. */
BacklogView *backlog_view_new(Termpty *ty, const BacklogViewSource *src,
                              void *data);

/* A view filling the backlog of ty from bs, an in-process store that ty
 * owns, as ty->backlog_view. The entries of a full ring leave it one by one
 * from its old end, as they do in a ring without a store, rather than page
 * by page. ty and bs must outlive the view. Returns NULL on failure. */
BacklogView *backlog_view_local_new(Termpty *ty, struct tag_BacklogStore *bs);

/* Follow the store of a view made by backlog_view_local_new() once rows
 * were saved in it or taken back. Returns whether the backlog of the pty
 * changed. */
Eina_Bool backlog_view_local_sync(BacklogView *view);

/* A row was saved into the store, or the newest entry taken back: the
 * ring follows at the next backlog_view_local_follow(), and the view is
 * active for a while. */
void backlog_view_local_saved(BacklogView *view);

/* Bring the ring of a view made by backlog_view_local_new() up to date,
 * if a row was saved since: every reader of the ring calls it first. */
static inline void
backlog_view_local_follow(BacklogView *view)
{
   if (view && EINA_UNLIKELY(view->stale))
     backlog_view_local_sync(view);
}

/* Make sure that the entry ts of the pty of a view made by
 * backlog_view_local_new() points at its cells rather than at the blank,
 * mapping its page if it is not, rebuilt if it was compressed. A compressed
 * head is mapped at once while a thread restores it: its entries before
 * backlog_store_page_ready_from() keep reading blank until the restore
 * ends. This only points entries at cells: it does not sync, so it may be
 * called in the middle of a walk over the ring. Of the pages it maps beyond
 * what the view keeps, only the last one stays held, until the main loop
 * runs again; a walk over the whole scrollback thus rebuilds every
 * compressed page in turn, and the store keeps each rebuilt copy for 60 s
 * once let go of. Returns EINA_FALSE if the page could not be mapped. */
Eina_Bool backlog_view_entry_map(BacklogView *view, const Termsave *ts);

/* Whether the terminal of the view has the focus. A view is active while
 * focused, or after output reached its backlog: it goes quiet between
 * BACKLOG_QUIET_SECONDS and twice that after the last output, as the timer
 * that watches for output only looks once a period. At the bottom, an
 * active view holds the head, and the page before it while the head has
 * fewer entries than the screen has rows, but for tymuxd's own view, which
 * renders nothing; a quiet one holds no page, so that the store may
 * compress the head. Focusing a view asks for those pages at once. */
void backlog_view_focus_set(BacklogView *view, Eina_Bool focus);
Eina_Bool backlog_view_active_get(const BacklogView *view);

#if defined(BINARY_TYTEST)
/* Views go quiet after seconds without output, rather than after
 * BACKLOG_QUIET_SECONDS. */
void backlog_view_test_quiet_seconds_set(double seconds);
#endif

/* Lets go of every page and drops the entries of ty that point at them. */
void backlog_view_free(BacklogView *view);

/* The source holds the pages [first_id, first_id + count), the last one
 * being the head. */
void backlog_view_range_set(BacklogView *view, uint32_t first_id,
                            uint32_t count);

/* The answer to a page request: the read-only mapping of page_id, of size
 * bytes, that the view unmaps when it lets go of the page; a size of 0
 * leaves the mapping to the source. A NULL page refuses the request: the
 * page is not asked for again before the range of pages changes or the
 * viewport moves. A page the view cannot take is given back at once. */
void backlog_view_page_set(BacklogView *view, uint32_t page_id,
                           const TermSrvBacklogPage *page, size_t size);

/* The answer to a map request: a TSRV_MSG_BACKLOG_MAP payload. */
void backlog_view_map_set(BacklogView *view, const void *payload,
                          uint32_t size);

/* Tells the view how far back, in rows, the terminal is scrolled, after
 * termpty_backscroll_adjust() clamped it. The pages around what is shown
 * are asked for, and the others released from an idler. */
void backlog_view_viewport_set(BacklogView *view, int scroll);

/* Push the entries of the pages that the pty does not hold yet, oldest page
 * first, and follow the head as it grows or gives entries back. A page's
 * entries go in only once its widths are known, from its mapping or from a
 * map, and never before those of an older page whose widths are not.
 * Returns whether the backlog of the pty changed since the last call. */
Eina_Bool backlog_view_sync(BacklogView *view);

/* The source can no longer answer: no page is asked for or released any
 * more, and the mapped ones stay as they are. */
void backlog_view_source_lost(BacklogView *view);

/* The page page_id, NULL if the view does not know it. */
BacklogViewPage *backlog_view_page_find(BacklogView *view, uint32_t page_id);

#endif
