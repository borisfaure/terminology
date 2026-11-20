#ifndef TERMINOLOGY_BACKLOG_VIEW_H_
#define TERMINOLOGY_BACKLOG_VIEW_H_ 1

/* The entries of a Termpty's backlog, over the pages of a backlog store
 * (see TermSrvBacklogPage in termsrv.h) that a source hands out: each entry
 * points into the mapping of its page, or into a shared read-only blank
 * while the page is not mapped. Only the pages around the viewport, and the
 * head, are kept mapped. Include termpty.h and termsrv.h first. */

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
   uint32_t                  header_size;      /* of the mapping, checked */
   uint32_t                  entries_per_page; /* when it was handed over:
                                                * not the header's */
   uint32_t                 *widths;     /* final widths, or NULL if unknown */
   uint32_t                  num_widths;
   uint32_t                  pushed;     /* entries the pty holds */
   uint32_t                  last_w;     /* width the last of them was given */
   uint32_t                  generation; /* of the mapping, when they were
                                          * pointed at its cells */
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
   BacklogViewPage        *pages;       /* consecutive ids, oldest first */
   unsigned int            pages_count;
   unsigned int            pages_cap;
   uint32_t                pages_next_id; /* the id after the newest page */
   uint32_t                pushed_total;  /* sum of the pages' pushed */
   uint32_t                page_pending_id;
   Eina_Bool               page_pending;  /* a page request waits */
   Eina_Bool               map_pending;   /* a map request waits */
   Eina_Bool               source_lost;   /* nothing is asked or released */
   Eina_Bool               changed;       /* entries changed since the last
                                           * backlog_view_sync() */
   Eina_Bool               viewport_scrolled; /* else at the bottom */
   uint32_t                anchor_id;     /* page at the top of the viewport */
   Eina_Bool               released;      /* a release pass ran */
   uint32_t                release_anchor_id; /* anchor_id of the last pass */
   Ecore_Idler            *release_idler;
};

/* A view filling the backlog of ty, which has no store of its own, from the
 * pages of src. ty must outlive the view. Returns NULL on failure. */
BacklogView *backlog_view_new(Termpty *ty, const BacklogViewSource *src,
                              void *data);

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
