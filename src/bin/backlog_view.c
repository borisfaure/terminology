#include "private.h"

#include <errno.h>
#include <stdatomic.h>
#include <string.h>
#include <sys/mman.h>

#include <Elementary.h>
#include "termpty.h"
#include "termsrv.h"
#include "backlog.h"
#include "backlog_store.h"
#include "backlog_view.h"
#include "backlog_window.h"

/* FreeBSD removed MAP_NORESERVE */
#ifndef MAP_NORESERVE
# define MAP_NORESERVE 0
#endif

static Termcell *_blank_cells = NULL;

#if defined(BINARY_TYTEST)
static double _test_quiet_seconds = BACKLOG_QUIET_SECONDS;
# define VIEW_QUIET_SECONDS _test_quiet_seconds
#else
# define VIEW_QUIET_SECONDS BACKLOG_QUIET_SECONDS
#endif

/* What the entries of the pages that are not mapped point at: one
 * read-only anonymous mapping, which takes no memory however wide the
 * entries, shared by every view of the process. It is never unmapped:
 * views come and go, and counting them would only give back address
 * space. */
static Termcell *
_blank_cells_get(void)
{
   void *cells;

   if (_blank_cells)
     return _blank_cells;
   cells = mmap(NULL, TERMSRV_BACKLOG_ENTRY_MAX_CELLS * sizeof(Termcell),
                PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
   if (cells == MAP_FAILED)
     {
        ERR("backlog_view: mmap blank cells: %s", strerror(errno));
        return NULL;
     }
   _blank_cells = cells;
   return _blank_cells;
}

/* How many entries page has, and whether that is known: from its mapping,
 * or from its widths. */
static uint32_t
_page_entries_get(const BacklogViewPage *page, Eina_Bool *known)
{
   uint32_t n;

   *known = EINA_TRUE;
   if (page->widths)
     return page->num_widths;
   if (!page->mapped)
     {
        *known = EINA_FALSE;
        return 0;
     }
   n = atomic_load_explicit(&page->mapped->num_entries, memory_order_acquire);
   return MIN(n, page->entries_per_page);
}

static const uint32_t *
_page_entry_off_get(const BacklogViewPage *page)
{
   return (const uint32_t *)(page->mapped + 1);
}

static const _Atomic uint32_t *
_page_entry_w_get(const BacklogViewPage *page)
{
   return (const _Atomic uint32_t *)(_page_entry_off_get(page) +
                                     page->entries_per_page);
}

/* How many cells the mapping of page holds after its header. */
static size_t
_page_cells_mapped(const BacklogViewPage *page)
{
   if (page->mapped_size <= page->header_size)
     return 0;
   return (page->mapped_size - page->header_size) / sizeof(Termcell);
}

/* The cells and width of entry k of page. An entry that would not fit in
 * the page is read as empty. Returns NULL if there are no cells to point
 * at. */
static Termcell *
_page_entry_get(const BacklogViewPage *page, uint32_t k, uint32_t *w)
{
   const TermSrvBacklogPage *mapped = page->mapped;
   uint32_t off;

   if (!mapped)
     {
        *w = page->widths[k];
        return _blank_cells_get();
     }
   if (k >= page->entries_per_page)
     {
        *w = 0;
        return _blank_cells_get();
     }
   off = _page_entry_off_get(page)[k];
   *w = atomic_load_explicit(&_page_entry_w_get(page)[k],
                            memory_order_acquire);
   if ((*w > TERMSRV_BACKLOG_ENTRY_MAX_CELLS) ||
       ((size_t)off + *w > _page_cells_mapped(page)))
     {
        off = 0;
        *w = 0;
     }
   /* a thread is still writing those cells */
   if (k < page->ready_from)
     return _blank_cells_get();
   return (Termcell *)((char *)mapped + page->header_size) + off;
}

BacklogViewPage *
backlog_view_page_find(BacklogView *view, uint32_t id)
{
   EINA_SAFETY_ON_NULL_RETURN_VAL(view, NULL);
   if (!view->pages_count || id < view->pages[0].id ||
       id - view->pages[0].id >= view->pages_count)
     return NULL;
   return &view->pages[id - view->pages[0].id];
}

/* The entries of the pages newer than page that the pty holds */
static uint32_t
_pages_pushed_after(const BacklogView *view, const BacklogViewPage *page)
{
   const BacklogViewPage *newer;
   uint32_t n = 0;

   for (newer = page + 1; newer < view->pages + view->pages_count; newer++)
     n += newer->pushed;
   return n;
}

/* Points the entries the pty holds for page at its cells again, as they
 * are after mapping or releasing it. */
static void
_page_entries_repoint(BacklogView *view, BacklogViewPage *page)
{
   uint32_t newer = _pages_pushed_after(view, page), k;

   for (k = 0; k < page->pushed; k++)
     {
        uint32_t w;
        Termcell *cells = _page_entry_get(page, page->dropped + k, &w);

        if (!cells)
          return;
        termpty_backlog_external_set(view->ty, newer + page->pushed - k,
                                     cells, w);
        page->last_w = w;
     }
}

/* Frees the copy of the newest entry of page, once no entry points at it
 * any more. */
static void
_tail_drop(BacklogView *view, const BacklogViewPage *page)
{
   if (view->tail && (view->tail_page_id == page->id))
     {
        free(view->tail);
        view->tail = NULL;
     }
}

static void
_page_unmap(BacklogView *view, BacklogViewPage *page)
{
   _tail_drop(view, page);
   view->pushed_total -= page->pushed;
   if (page->mapped)
     {
        if (page->map_size)
          munmap((void *)page->mapped, page->map_size);
        view->src.page_release(view->data, page->id);
     }
   free(page->widths);
}

/* A full ring that takes one more entry lets its oldest go, into its free
 * slot: counted as dropped from its page. Returns EINA_FALSE if no page
 * holds any. */
static Eina_Bool
_entry_slide(BacklogView *view)
{
   unsigned int i;

   if (EINA_LIKELY(view->pages_count && view->pages[0].pushed))
     {
        view->pages[0].pushed--;
        view->pages[0].dropped++;
        view->pushed_total--;
        return EINA_TRUE;
     }
   for (i = 0; i < view->pages_count; i++)
     {
        BacklogViewPage *page = &view->pages[i];

        if (!page->pushed)
          continue;
        page->pushed--;
        page->dropped++;
        view->pushed_total--;
        return EINA_TRUE;
     }
   return EINA_FALSE;
}

/* The oldest entry of a full ring, which the next push turns into its free
 * slot: it is only read again once it comes back, pointed at its cells
 * again, so it never points into a page that is gone by then. */
static inline void
_entry_slid_blank(Termpty *ty)
{
   Termsave *oldest = &ty->back[ty->backpos];

   oldest->cells = _blank_cells_get();
   if (!oldest->cells)
     oldest->w = 0;
}

/* When the newest entry of a full ring is dropped, the entry in its free
 * slot, the last one that left it, comes back as the oldest one: it is
 * counted and pointed at its cells again, or cleared if its page or the
 * entry itself is gone. */
static void
_entry_unslide(BacklogView *view)
{
   Termsave *slot = BACKLOG_ROW_GET(view->ty, 0);
   BacklogViewPage *page = NULL;
   unsigned int i;

   if (!slot->cells)
     return;
   for (i = 0; i < view->pages_count && !view->pages[i].pushed; i++)
     ;
   if ((i < view->pages_count) && view->pages[i].dropped)
     page = &view->pages[i];
   else if ((i > 0) && (i <= view->pages_count))
     page = &view->pages[i - 1];
   if (page && page->dropped && (page->id == slot->page_id))
     {
        Eina_Bool known;
        uint32_t entries = _page_entries_get(page, &known), w;
        Termcell *cells = NULL;

        if (known && (page->dropped - 1 < entries))
          cells = _page_entry_get(page, page->dropped - 1, &w);
        if (cells)
          {
             page->dropped--;
             page->pushed++;
             if (page->pushed == 1)
               page->last_w = w;
             view->pushed_total++;
             slot->cells = cells;
             slot->w = w;
             return;
          }
     }
   slot->cells = NULL;
   slot->w = 0;
}

/* Returns how many entries were dropped. */
static size_t
_entries_drop_newest(BacklogView *view, size_t count)
{
   Termpty *ty = view->ty;

   if (view->store && count && (view->pushed_total + 1 >= ty->backsize))
     _entry_unslide(view);
   return termpty_backlog_external_drop_newest(ty, count);
}

/* Drops the oldest page and its entries. */
static void
_page_forget_oldest(BacklogView *view)
{
   BacklogViewPage *page = &view->pages[0];

   if (page->pushed)
     termpty_backlog_external_drop_oldest(view->ty, page->pushed);
   _page_unmap(view, page);
   view->pages_count--;
   memmove(view->pages, view->pages + 1,
           view->pages_count * sizeof(*view->pages));
   if (view->settled)
     view->settled--;
}

/* Drops the head, that the source took back, and its entries. */
static void
_page_forget_newest(BacklogView *view)
{
   BacklogViewPage *page = &view->pages[view->pages_count - 1];

   if (page->pushed)
     _entries_drop_newest(view, page->pushed);
   _page_unmap(view, page);
   view->pages_count--;
   view->settled = 0;
}

/* The head gives back its newest entries when the screen of the source is
 * resized. Drops what the pty holds past the entries a page has now, along
 * with the entries of the pages after it, to be pushed again in order.
 * Returns whether entries were dropped. */
static Eina_Bool
_pages_retract(BacklogView *view)
{
   unsigned int i, j;

   for (i = view->settled; i < view->pages_count; i++)
     {
        BacklogViewPage *page = &view->pages[i];
        Eina_Bool known;
        uint32_t entries = _page_entries_get(page, &known), w;
        size_t drop;
        Termcell *cells;
        Eina_Bool short_drop;

        if (!known || entries >= page->dropped + page->pushed)
          continue;
        if (entries > page->dropped)
          drop = page->dropped + page->pushed - entries;
        else
          drop = page->pushed;
        drop += _pages_pushed_after(view, page);
        /* an entry of this page, or of an older one, may come back */
        short_drop = _entries_drop_newest(view, drop) < drop;
        if (entries >= page->dropped)
          page->pushed = entries - page->dropped;
        else
          {
             page->dropped = entries;
             page->pushed = 0;
          }
        for (j = i + 1; j < view->pages_count; j++)
          {
             view->pages[j].dropped = 0;
             view->pages[j].pushed = 0;
          }
        /* the ring held fewer entries than counted: it is empty now */
        if (short_drop)
          {
             for (j = 0; j <= i; j++)
               view->pages[j].pushed = 0;
          }
        view->pushed_total = 0;
        for (j = 0; j < view->pages_count; j++)
          view->pushed_total += view->pages[j].pushed;
        view->settled = 0;
        /* it may have grown again since it was pushed */
        if (page->pushed > 0)
          {
             cells = _page_entry_get(page, page->dropped + page->pushed - 1,
                                     &w);
             if (cells)
               {
                  termpty_backlog_external_set(view->ty, 1, cells, w);
                  page->last_w = w;
               }
          }
        return EINA_TRUE;
     }
   return EINA_FALSE;
}

/* A page that gave entries back may have taken others since, at the same
 * offsets or with other widths, however many entries it now has: the
 * entries pushed of the mapped pages whose generation changed are pointed
 * at their cells again. Returns whether any was. */
static Eina_Bool
_pages_generation_check(BacklogView *view)
{
   Eina_Bool changed = EINA_FALSE;
   unsigned int i;

   for (i = view->settled; i < view->pages_count; i++)
     {
        BacklogViewPage *page = &view->pages[i];
        uint32_t generation;

        if (!page->mapped)
          continue;
        generation = atomic_load_explicit(&page->mapped->generation,
                                          memory_order_acquire);
        if (generation == page->generation)
          continue;
        page->generation = generation;
        _page_entries_repoint(view, page);
        changed = EINA_TRUE;
     }
   return changed;
}

/* Unmaps a sealed page, keeping its widths: its entries read as blank
 * until it is mapped again. */
static void
_page_release(BacklogView *view, BacklogViewPage *page)
{
   const TermSrvBacklogPage *mapped = page->mapped;
   uint32_t *widths, n, k;

   /* the entries must have somewhere to point once it is unmapped */
   if (!_blank_cells_get())
     return;
   n = atomic_load_explicit(&mapped->num_entries, memory_order_acquire);
   /* the entries already pushed keep their widths, whatever the header
    * says now */
   n = MIN(MAX(n, page->dropped + page->pushed), page->entries_per_page);
   widths = malloc(MAX(n, 1) * sizeof(uint32_t));
   if (!widths)
     return;
   for (k = 0; k < n; k++)
     _page_entry_get(page, k, &widths[k]);
   page->widths = widths;
   page->num_widths = n;
   page->mapped = NULL;
   _page_entries_repoint(view, page);
   if (page->map_size)
     munmap((void *)mapped, page->map_size);
   view->src.page_release(view->data, page->id);
}

/* The sealed pages, oldest first, whose entries are known and were all
 * pushed or let go of are left alone by the syncs that follow, until the
 * pages change: only the head grows or gives entries back. */
static void
_pages_settle(BacklogView *view)
{
   while (view->settled + 1 < view->pages_count)
     {
        const BacklogViewPage *page = &view->pages[view->settled];
        Eina_Bool known;
        uint32_t entries = _page_entries_get(page, &known);

        if (!known || (page->dropped + page->pushed != entries))
          return;
        view->settled++;
     }
}

static Eina_Bool
_sync(BacklogView *view)
{
   Termpty *ty = view->ty;
   uint32_t newer;
   unsigned int i;
   Eina_Bool changed;

   changed = _pages_generation_check(view);
   changed |= _pages_retract(view);
   newer = 0;
   for (i = view->settled; i < view->pages_count; i++)
     newer += view->pages[i].pushed;
   for (i = view->settled; i < view->pages_count; i++)
     {
        BacklogViewPage *page = &view->pages[i];
        Eina_Bool known;
        uint32_t entries = _page_entries_get(page, &known);

        newer -= page->pushed;
        if (!known)
          break;
        if (page->pushed > 0)
          {
             uint32_t w;
             Termcell *cells = _page_entry_get(page, page->dropped +
                                               page->pushed - 1, &w);

             if (cells && (w != page->last_w))
               {
                  termpty_backlog_external_set(ty, newer + 1, cells, w);
                  page->last_w = w;
                  changed = EINA_TRUE;
               }
          }
        while (page->dropped + page->pushed < entries)
          {
             uint32_t w;
             Termcell *cells = _page_entry_get(page, page->dropped +
                                               page->pushed, &w);
             Eina_Bool slid = EINA_FALSE;

             if (!cells)
               return changed;
             /* the ring holds backsize - 1 entries. A remote source only
              * went past it while its eviction is not known yet: the oldest
              * page makes room. The store of a local one keeps more than
              * the ring, and the ring keeps the newest entries. */
             if (view->pushed_total + 1 >= ty->backsize)
               {
                  if (view->store)
                    slid = _entry_slide(view);
                  if (!slid)
                    {
                       if (i == 0)
                         return changed;
                       _page_forget_oldest(view);
                       i--;
                       page = &view->pages[i];
                       changed = EINA_TRUE;
                       continue;
                    }
               }
             if (slid)
               _entry_slid_blank(ty);
             termpty_backlog_push(ty, cells, w, page->id);
             page->pushed++;
             page->last_w = w;
             view->pushed_total++;
             changed = EINA_TRUE;
          }
     }
   _pages_settle(view);
   return changed;
}

static void _output_record(BacklogView *view);
static void _bottom_follow(BacklogView *view);

Eina_Bool
backlog_view_sync(BacklogView *view)
{
   const BacklogViewPage *head;
   uint32_t head_id = 0, head_entries = 0;
   Eina_Bool changed;

   EINA_SAFETY_ON_NULL_RETURN_VAL(view, EINA_FALSE);
   if (view->pages_count)
     {
        head = &view->pages[view->pages_count - 1];
        head_id = head->id;
        head_entries = head->dropped + head->pushed;
     }
   changed = _sync(view) || view->changed;
   view->changed = EINA_FALSE;
   /* a local view hears of output from backlog_view_local_saved() */
   if (!view->store && view->pages_count)
     {
        head = &view->pages[view->pages_count - 1];
        if ((head->id == head_id) &&
            (head->dropped + head->pushed > head_entries))
          _output_record(view);
     }
   _bottom_follow(view);
   return changed;
}

static Eina_Bool
_page_is_head(const BacklogView *view, const BacklogViewPage *page)
{
   return page == &view->pages[view->pages_count - 1];
}

/* The page at the top of the viewport */
static int
_anchor_index(const BacklogView *view)
{
   if (!view->viewport_scrolled || view->anchor_id >= view->pages_next_id)
     return (int)view->pages_count - 1;
   if (view->anchor_id < view->pages[0].id)
     return 0;
   return (int)(view->anchor_id - view->pages[0].id);
}

static Eina_Bool
_window_head_only(const BacklogView *view)
{
   return view->ty->backlog_head_only || !view->viewport_scrolled;
}

static Eina_Bool
_view_active(const BacklogView *view)
{
   return view->focused || view->quiet_timer;
}

/* At the bottom, an active view keeps the head, and the page before it
 * while the head holds fewer entries than the screen has rows: an entry
 * covers a row at least, so a screen of rows above the bottom is in those
 * two pages. tymuxd's own view renders no screen, so it keeps only the
 * head. A quiet view keeps nothing, for the store to compress the head. */
static Eina_Bool
_bottom_keeps(const BacklogView *view, const BacklogViewPage *page)
{
   const BacklogViewPage *head = &view->pages[view->pages_count - 1];
   Eina_Bool known;

   if (!_view_active(view))
     return EINA_FALSE;
   if (page == head)
     return EINA_TRUE;
   return !view->ty->backlog_head_only && (page + 1 == head) &&
      (_page_entries_get(head, &known) < (uint32_t)MAX(view->ty->h, 0));
}

static Eina_Bool
_page_kept(const BacklogView *view, const BacklogViewPage *page)
{
   if (_window_head_only(view))
     return _bottom_keeps(view, page);
   if (_page_is_head(view, page))
     return EINA_TRUE;
   return backlog_window_keeps((int)(page - view->pages), _anchor_index(view));
}

/* Lets go of the head of a local view, its newest entry pointing at a copy
 * of its cells rather than at the blank: the resize that wraps it again
 * reads it, and what the store gives for it lives only until the store
 * runs again. */
static void
_local_head_release(BacklogView *view, BacklogViewPage *head)
{
   const Termcell *cells;
   Termcell *tail = NULL;
   uint32_t w = 0;
   Eina_Bool known;

   if (head->pushed)
     {
        /* the newest entry of the ring must be the newest of the head */
        if (head->dropped + head->pushed != _page_entries_get(head, &known))
          return;
        cells = backlog_store_head_tail_get(view->store, &w);
        if (!cells)
          return;
        tail = malloc(MAX(w, 1) * sizeof(Termcell));
        if (!tail)
          return;
        memcpy(tail, cells, w * sizeof(Termcell));
     }
   _page_release(view, head);
   if (head->mapped)
     {
        free(tail);
        return;
     }
   _tail_drop(view, head);
   if (!tail)
     return;
   view->tail = tail;
   view->tail_page_id = head->id;
   termpty_backlog_external_set(view->ty, 1, tail, w);
}

static void
_page_let_go(BacklogView *view, BacklogViewPage *page)
{
   if (view->store && _page_is_head(view, page))
     _local_head_release(view, page);
   else
     _page_release(view, page);
}

static Eina_Bool
_release_idler_cb(void *data)
{
   BacklogView *view = data;
   unsigned int i;

   /* the sync of a stale view would schedule this pass again */
   backlog_view_local_follow(view);
   view->release_idler = NULL;
   if (!view->pages_count)
     return ECORE_CALLBACK_CANCEL;
   for (i = 0; i < view->pages_count; i++)
     {
        BacklogViewPage *page = &view->pages[i];

        if (page->mapped && !_page_kept(view, page))
          _page_let_go(view, page);
     }
   view->released = EINA_TRUE;
   view->release_anchor_id = view->pages[_anchor_index(view)].id;
   return ECORE_CALLBACK_CANCEL;
}

static void
_release_pass_schedule(BacklogView *view)
{
   if (!view->release_idler && !view->source_lost)
     view->release_idler = ecore_idler_add(_release_idler_cb, view);
}

static Eina_Bool
_page_wanted(const BacklogViewPage *page)
{
   return !page->mapped && !page->failed;
}

/* One page request at a time: the head first, then the pages of the window
 * around the viewport, closest first. */
static void
_pages_request_next(BacklogView *view)
{
   BacklogViewPage *page = NULL, *head;
   int anchor, i, d;
   uint32_t id;

   if (view->page_pending || view->source_lost || !view->pages_count)
     return;
   anchor = _anchor_index(view);
   head = &view->pages[view->pages_count - 1];
   if (_page_wanted(head) && _page_kept(view, head))
     page = head;
   else if (_window_head_only(view) && (head > view->pages) &&
            _page_wanted(head - 1) && _page_kept(view, head - 1))
     page = head - 1;
   for (d = 0; d <= BACKLOG_KEEP_BEHIND && !page &&
        !_window_head_only(view); d++)
     {
        i = anchor - d;
        if (i >= 0 && _page_wanted(&view->pages[i]))
          page = &view->pages[i];
        i = anchor + d;
        if (!page && d <= BACKLOG_KEEP_AHEAD &&
            i < (int)view->pages_count && _page_wanted(&view->pages[i]))
          page = &view->pages[i];
     }
   if (!page)
     return;
   /* the source may answer before it returns */
   id = page->id;
   view->page_pending = EINA_TRUE;
   view->page_pending_id = id;
   if (!view->src.page_request(view->data, id) &&
       view->page_pending && (view->page_pending_id == id))
     view->page_pending = EINA_FALSE;
}

/* Releases the pages the viewport left, once it moved far enough, and asks
 * for those it reached. */
static void
_window_update(BacklogView *view)
{
   int release_index = -1;

   if (!view->pages_count)
     return;
   if (view->released && view->release_anchor_id >= view->pages[0].id)
     release_index = (int)(view->release_anchor_id - view->pages[0].id);
   if (_window_head_only(view) ||
       backlog_window_needs_pass(_anchor_index(view), release_index))
     _release_pass_schedule(view);
   _pages_request_next(view);
}

/* Output keeps the view active until a whole period of the timer saw
 * none. */
static Eina_Bool
_quiet_timer_cb(void *data)
{
   BacklogView *view = data;

   if (view->output_seen)
     {
        view->output_seen = EINA_FALSE;
        return ECORE_CALLBACK_RENEW;
     }
   view->quiet_timer = NULL;
   _window_update(view);
   return ECORE_CALLBACK_CANCEL;
}

static void
_quiet_timer_start(BacklogView *view)
{
   view->output_seen = EINA_FALSE;
   view->quiet_timer = ecore_timer_add(VIEW_QUIET_SECONDS, _quiet_timer_cb,
                                       view);
}

static void
_output_record(BacklogView *view)
{
   view->output_seen = EINA_TRUE;
   if (!view->quiet_timer)
     _quiet_timer_start(view);
}

/* At the bottom, what an active view keeps changes as the head fills up,
 * and when the view becomes active. */
static void
_bottom_follow(BacklogView *view)
{
   unsigned int i;

   if (!view->pages_count || !_window_head_only(view))
     return;
   for (i = (view->pages_count > 1) ? view->pages_count - 2 : 0;
        i < view->pages_count; i++)
     {
        if (view->pages[i].mapped && !_page_kept(view, &view->pages[i]))
          {
             _release_pass_schedule(view);
             break;
          }
     }
   _pages_request_next(view);
}

/* A head that was let go of kept the widths it had then: it may have taken
 * more entries before it was sealed, which are asked for again. Its newest
 * entry no longer has to be read right. */
static void
_head_sealed(BacklogView *view, BacklogViewPage *page)
{
   if (page->mapped || !page->widths)
     return;
   if (page->pushed && view->tail && (view->tail_page_id == page->id))
     {
        int y = _pages_pushed_after(view, page) + 1;

        termpty_backlog_external_set(view->ty, y, _blank_cells,
                                     BACKLOG_ROW_GET(view->ty, y)->w);
     }
   _tail_drop(view, page);
   free(page->widths);
   page->widths = NULL;
   page->num_widths = 0;
}

/* Lets the pages whose widths did not come be asked for again, and the
 * pages that could not be mapped too if failed_too */
static void
_pages_retry_allow(BacklogView *view, Eina_Bool failed_too)
{
   unsigned int i;

   for (i = 0; i < view->pages_count; i++)
     {
        if (failed_too)
          view->pages[i].failed = EINA_FALSE;
        view->pages[i].map_asked = EINA_FALSE;
     }
}

static void
_pages_map_asked_set(BacklogView *view, uint32_t first, uint32_t count,
                     Eina_Bool asked)
{
   unsigned int i;

   for (i = 0; i < view->pages_count; i++)
     {
        if (view->pages[i].id - first < count)
          view->pages[i].map_asked = asked;
     }
}

/* Asks for the widths of the sealed pages that have none, are not mapped
 * and were not asked for already, one map request at a time. */
static void
_pages_map_request(BacklogView *view)
{
   uint32_t first, count;
   int lo = -1, hi = -1, i;

   if (view->map_pending || view->source_lost)
     return;
   for (i = 0; i + 1 < (int)view->pages_count; i++)
     {
        if (view->pages[i].mapped || view->pages[i].widths ||
            view->pages[i].map_asked)
          continue;
        if (lo < 0)
          lo = i;
        hi = i;
     }
   if (lo < 0)
     return;
   first = view->pages[lo].id;
   count = (uint32_t)(hi - lo + 1);
   /* the source may answer before it returns */
   view->map_pending = EINA_TRUE;
   view->map_first = first;
   view->map_count = count;
   _pages_map_asked_set(view, first, count, EINA_TRUE);
   if (!view->src.map_request(view->data, first, count))
     {
        view->map_pending = EINA_FALSE;
        _pages_map_asked_set(view, first, count, EINA_FALSE);
     }
}

/* Drops the heads the source took back, the pages from id end on. The page
 * before is the head again: it is followed through its mapping, as its
 * entries may go down. Returns whether entries left the pty's backlog. */
static Eina_Bool
_pages_newest_drop(BacklogView *view, uint64_t end)
{
   BacklogViewPage *head;
   Eina_Bool changed = EINA_FALSE;

   if (!view->pages_count || view->pages[view->pages_count - 1].id < end)
     return EINA_FALSE;
   while (view->pages_count && view->pages[view->pages_count - 1].id >= end)
     {
        changed |= view->pages[view->pages_count - 1].pushed > 0;
        _page_forget_newest(view);
     }
   view->pages_next_id = end;
   if (!view->pages_count)
     return changed;
   head = &view->pages[view->pages_count - 1];
   if (!head->mapped)
     {
        free(head->widths);
        head->widths = NULL;
        head->num_widths = 0;
     }
   return changed;
}

/* Returns whether entries left the pty's backlog. */
static Eina_Bool
_pages_range_set(BacklogView *view, uint32_t first_id, uint32_t count)
{
   /* every page holds an entry at least: more pages than the ring holds
    * entries cannot all be shown */
   uint32_t pages_max = MAX(view->ty->backsize, 1);
   Eina_Bool changed = EINA_FALSE;
   uint32_t old_first = view->pages_count ? view->pages[0].id : 0;
   uint32_t old_count = view->pages_count;
   uint32_t old_next_id = view->pages_next_id;

   if (count > pages_max)
     {
        first_id += count - pages_max;
        count = pages_max;
     }
   while (view->pages_count && view->pages[0].id < first_id)
     {
        changed |= view->pages[0].pushed > 0;
        _page_forget_oldest(view);
     }
   changed |= _pages_newest_drop(view, (uint64_t)first_id + count);
   /* an evicted or dropped page gets no answer */
   if (view->page_pending && (view->page_pending_id < first_id ||
                              view->page_pending_id - first_id >= count))
     view->page_pending = EINA_FALSE;
   if (view->pages_next_id < first_id)
     view->pages_next_id = first_id;
   if (view->pages_count && (view->pages_next_id - first_id < count))
     _head_sealed(view, &view->pages[view->pages_count - 1]);
   while (view->pages_next_id - first_id < count)
     {
        BacklogViewPage *page;

        if (view->pages_count == view->pages_cap)
          {
             unsigned int cap = view->pages_cap ? view->pages_cap * 2 : 16;
             BacklogViewPage *pages = realloc(view->pages,
                                              cap * sizeof(*pages));

             if (!pages)
               break;
             view->pages = pages;
             view->pages_cap = cap;
          }
        page = &view->pages[view->pages_count++];
        memset(page, 0, sizeof(*page));
        page->id = view->pages_next_id++;
     }
   /* a page that could not be mapped is not asked for at every range */
   _pages_retry_allow(view, (old_count != view->pages_count) ||
                      (view->pages_count && old_first != view->pages[0].id));
   /* a new head: there was output */
   if (old_count && (view->pages_next_id > old_next_id))
     _output_record(view);
   _pages_map_request(view);
   _window_update(view);
   return changed;
}

void
backlog_view_range_set(BacklogView *view, uint32_t first_id, uint32_t count)
{
   EINA_SAFETY_ON_NULL_RETURN(view);
   view->changed |= _pages_range_set(view, first_id, count);
}

/* Whether the geometry read once from a page header lets every entry be
 * read within a mapping of size bytes, 0 meaning a whole page. */
static Eina_Bool
_page_geometry_valid(uint32_t header_size, uint32_t entries_per_page,
                     size_t size)
{
   if (entries_per_page < TERMSRV_BACKLOG_ENTRIES_MIN ||
       entries_per_page > TERMSRV_BACKLOG_ENTRIES_MAX)
     return EINA_FALSE;
   if (header_size <
       termsrv_backlog_header_size(entries_per_page,
                                   TERMSRV_BACKLOG_HEADER_ALIGN))
     return EINA_FALSE;
   return !size || termsrv_backlog_page_size(header_size) <= size;
}

void
backlog_view_page_set(BacklogView *view, uint32_t page_id,
                      const TermSrvBacklogPage *mapped, size_t size)
{
   BacklogViewPage *page;
   uint32_t header_size, entries_per_page;

   EINA_SAFETY_ON_NULL_RETURN(view);
   if (view->page_pending && view->page_pending_id == page_id)
     view->page_pending = EINA_FALSE;
   page = backlog_view_page_find(view, page_id);
   if (!mapped)
     {
        if (page)
          page->failed = EINA_TRUE;
        _pages_request_next(view);
        return;
     }
   if (page && page->mapped)
     {
        if (size)
          munmap((void *)mapped, size);
        _pages_request_next(view);
        return;
     }
   header_size = mapped->header_size;
   entries_per_page = mapped->entries_per_page;
   if (!page || !_page_geometry_valid(header_size, entries_per_page, size) ||
       page->dropped + page->pushed > entries_per_page ||
       page->num_widths > entries_per_page)
     {
        if (page)
          {
             /* the widths known before may be more than this page holds */
             ERR("backlog_view: page %u of %u entries refused", page_id,
                 entries_per_page);
             page->failed = EINA_TRUE;
          }
        if (size)
          munmap((void *)mapped, size);
        view->src.page_release(view->data, page_id);
        _pages_request_next(view);
        return;
     }
   page->mapped = mapped;
   page->map_size = size;
   page->mapped_size = size;
   if (!size && view->store)
     page->mapped_size = backlog_store_page_map_size(view->store, page_id);
   page->header_size = header_size;
   page->entries_per_page = entries_per_page;
   page->generation = atomic_load_explicit(&mapped->generation,
                                           memory_order_acquire);
   page->ready_from = view->store ?
      backlog_store_page_ready_from(view->store, page_id) : 0;
   free(page->widths);
   page->widths = NULL;
   page->num_widths = 0;
   view->settled = MIN(view->settled, (unsigned int)(page - view->pages));
   _page_entries_repoint(view, page);
   _tail_drop(view, page);
   view->changed = EINA_TRUE;
   /* A local view syncs where its pty reads the ring, which may be the one
    * mapping the page, in the middle of a walk over the ring. */
   if (!view->store)
     _sync(view);
   _pages_request_next(view);
   /* the sync may have dropped older pages */
   page = backlog_view_page_find(view, page_id);
   if (page && !_page_kept(view, page))
     _release_pass_schedule(view);
}

void
backlog_view_map_set(BacklogView *view, const void *payload, uint32_t size)
{
   TermSrvMsgBacklogMapReq echo = { 0, 0 };
   uint32_t off = sizeof(echo), id, num, k;
   const uint32_t *widths;
   Eina_Bool was_pending, echo_ok, echoed = EINA_FALSE, stored = EINA_FALSE;
   unsigned int i;

   EINA_SAFETY_ON_NULL_RETURN(view);
   was_pending = view->map_pending;
   view->map_pending = EINA_FALSE;
   view->settled = 0;
   if (size >= sizeof(echo))
     memcpy(&echo, payload, sizeof(echo));
   echo_ok = was_pending && echo.first_page_id == view->map_first &&
      echo.count >= 1 && echo.count <= view->map_count;
   while (termsrv_backlog_map_page_next(payload, size, &off, &id, &num,
                                        &widths) > 0)
     {
        BacklogViewPage *page = backlog_view_page_find(view, id);

        if (id - echo.first_page_id < echo.count)
          echoed = EINA_TRUE;
        /* the head is followed through its mapping */
        if (!page || page->mapped || page->widths ||
            _page_is_head(view, page))
          continue;
        page->widths = malloc(MAX(num, 1) * sizeof(uint32_t));
        if (!page->widths)
          break;
        for (k = 0; k < num; k++)
          page->widths[k] = MIN(widths[k], TERMSRV_BACKLOG_ENTRY_MAX_CELLS);
        page->num_widths = num;
        stored = EINA_TRUE;
     }
   /* A reply that stopped short of the range asked for is followed by a
    * request for the rest, as long as it covered a page of it, stored or
    * not: the pages it left out otherwise wait for the next range or
    * viewport move. Each such request starts after the previous echo, so
    * they are bounded by the page count. A reply that does not echo the
    * range asked for only counts if it stored something. */
   if (echo_ok && echoed)
     {
        uint32_t from = echo.first_page_id + echo.count;
        uint32_t span = view->map_first + view->map_count - from;

        for (i = 0; i < view->pages_count; i++)
          {
             if (view->pages[i].id - from < span)
               view->pages[i].map_asked = EINA_FALSE;
          }
     }
   else if (stored)
     {
        for (i = 0; i < view->pages_count; i++)
          {
             if (view->pages[i].id - echo.first_page_id >= echo.count)
               view->pages[i].map_asked = EINA_FALSE;
          }
     }
   _pages_map_request(view);
}

void
backlog_view_viewport_set(BacklogView *view, int scroll)
{
   Termpty *ty;
   uint32_t anchor_id;
   Eina_Bool scrolled = scroll > 0;

   EINA_SAFETY_ON_NULL_RETURN(view);
   ty = view->ty;
   if (!view->pages_count)
     {
        view->viewport_scrolled = scrolled;
        return;
     }
   anchor_id = view->pages[view->pages_count - 1].id;
   if (scrolled)
     {
        const BacklogViewPage *page;
        ssize_t w;
        uint32_t newer = 0;

        /* moves the beacon to the entry at the top of the viewport */
        termpty_cellrow_get(ty, -scroll, &w);
        for (page = view->pages + view->pages_count - 1; page > view->pages;
             page--)
          {
             newer += page->pushed;
             if ((uint32_t)ty->backlog_beacon.backlog_y <= newer)
               break;
          }
        anchor_id = page->id;
     }
   if ((scrolled != view->viewport_scrolled) || (anchor_id != view->anchor_id))
     _pages_retry_allow(view, EINA_TRUE);
   view->viewport_scrolled = scrolled;
   view->anchor_id = anchor_id;
   _window_update(view);
}

void
backlog_view_source_lost(BacklogView *view)
{
   EINA_SAFETY_ON_NULL_RETURN(view);
   view->source_lost = EINA_TRUE;
   if (view->release_idler)
     {
        ecore_idler_del(view->release_idler);
        view->release_idler = NULL;
     }
}

/* An in-process store answers at once, but for a compressed page, which is
 * rebuilt on a thread first. */
static void
_local_page_map(BacklogView *view, uint32_t page_id)
{
   BacklogStore *bs = view->store;
   const TermSrvBacklogPage *page = NULL;

   /* a hold on an evicted page would not count, but its release would */
   if (backlog_store_page_exists(bs, page_id))
     {
        backlog_store_hold(bs, page_id);
        page = backlog_store_page_get(bs, page_id);
        if (!page)
          backlog_store_release(bs, page_id);
     }
   backlog_view_page_set(view, page_id, page, 0);
}

static Eina_Bool
_local_page_request(void *data, uint32_t page_id)
{
   BacklogView *view = data;

   if (!backlog_store_page_ready(view->store, page_id) &&
       backlog_store_page_prefetch(view->store, page_id))
     return EINA_TRUE;
   _local_page_map(view, page_id);
   return EINA_TRUE;
}

/* A page that was read meanwhile is not waited for any more. The entries
 * of a head mapped while it was restored can now point at their cells. */
static void
_local_page_prefetched(void *data, uint32_t page_id)
{
   BacklogView *view = data;
   BacklogViewPage *page = backlog_view_page_find(view, page_id);

   termpty_backlog_maintain_wake();
   if (page && page->mapped && page->ready_from)
     {
        page->ready_from = 0;
        _page_entries_repoint(view, page);
        view->changed = EINA_TRUE;
     }
   if (!view->page_pending || (view->page_pending_id != page_id))
     return;
   if (page && page->mapped)
     {
        view->page_pending = EINA_FALSE;
        _pages_request_next(view);
     }
   else
     _local_page_map(view, page_id);
}

/* The page now lives elsewhere: its entries point at it again before
 * anything reads them */
static void
_local_page_moved(void *data, uint32_t page_id)
{
   BacklogView *view = data;
   BacklogViewPage *page = backlog_view_page_find(view, page_id);
   const TermSrvBacklogPage *mapped;

   if (!page || !page->mapped)
     return;
   mapped = backlog_store_page_get(view->store, page_id);
   if (!mapped)
     {
        ERR("backlog_view: page %u moved out of reach", page_id);
        return;
     }
   page->mapped = mapped;
   page->mapped_size = backlog_store_page_map_size(view->store, page_id);
   _page_entries_repoint(view, page);
   view->changed = EINA_TRUE;
}

static void
_local_page_release(void *data, uint32_t page_id)
{
   BacklogView *view = data;

   backlog_store_release(view->store, page_id);
   termpty_backlog_maintain_wake();
}

static Eina_Bool
_local_map_request(void *data, uint32_t first, uint32_t count)
{
   BacklogView *view = data;
   uint32_t epp = backlog_store_geometry(view->store)->entries_per_page;
   uint64_t size = sizeof(TermSrvMsgBacklogMapReq) +
      (uint64_t)count * (2 + epp) * sizeof(uint32_t);
   uint32_t len;
   void *buf;

   size = MIN(size, (uint64_t)UINT32_MAX);
   buf = malloc(size);
   if (!buf)
     return EINA_FALSE;
   len = backlog_store_map_write(view->store, first, count, buf, size);
   backlog_view_map_set(view, buf, len);
   free(buf);
   return EINA_TRUE;
}

static const BacklogViewSource _local_source =
{
   _local_page_request,
   _local_page_release,
   _local_map_request
};

BacklogView *
backlog_view_local_new(Termpty *ty, BacklogStore *bs)
{
   BacklogView *view;

   EINA_SAFETY_ON_NULL_RETURN_VAL(bs, NULL);
   view = backlog_view_new(ty, &_local_source, NULL);
   if (!view)
     return NULL;
   view->data = view;
   view->store = bs;
   /* the store may call _local_page_prefetched() from within one of its
    * own calls (append, page_get, newest_get), when a restore thread
    * cannot start: the callback reenters the store through
    * _pages_request_next(), which the page state checks keep safe */
   backlog_store_prefetch_cb_set(bs, _local_page_prefetched, view);
   backlog_store_moved_cb_set(bs, _local_page_moved, view);
   return view;
}

Eina_Bool
backlog_view_local_sync(BacklogView *view)
{
   uint32_t first_id, count;
   BacklogViewPage *head;

   EINA_SAFETY_ON_NULL_RETURN_VAL(view, EINA_FALSE);
   EINA_SAFETY_ON_NULL_RETURN_VAL(view->store, EINA_FALSE);
   view->stale = EINA_FALSE;
   first_id = backlog_store_first_id(view->store);
   count = backlog_store_count(view->store);
   if ((first_id != view->store_first_id) || (count != view->store_count))
     {
        view->store_first_id = first_id;
        view->store_count = count;
        backlog_view_range_set(view, first_id, count);
        /* a page sealed, or one went */
        termpty_backlog_maintain_wake();
     }
   /* The head's entries go in with their cells while the view keeps it,
    * even while a rebuild keeps the view waiting or a thread restores it:
    * the newest row must be read right, to wrap it again on a resize. A
    * head let go of keeps its widths, and its newest entry a copy. */
   if (view->pages_count)
     {
        head = &view->pages[view->pages_count - 1];
        if (!head->mapped && (!head->widths || _page_kept(view, head)))
          _local_page_map(view, head->id);
     }
   return backlog_view_sync(view);
}

void
backlog_view_local_saved(BacklogView *view)
{
   EINA_SAFETY_ON_NULL_RETURN(view);
   view->stale = EINA_TRUE;
   /* called for every line: the clock is only read by the timer */
   view->output_seen = EINA_TRUE;
   if (EINA_UNLIKELY(!view->quiet_timer))
     _quiet_timer_start(view);
}

Eina_Bool
backlog_view_entry_map(BacklogView *view, const Termsave *ts)
{
   BacklogViewPage *page;
   uint32_t page_id = ts->page_id;

   EINA_SAFETY_ON_NULL_RETURN_VAL(view, EINA_FALSE);
   if (!view->store || !ts->cells || (ts->cells != _blank_cells))
     return EINA_TRUE;
   page = backlog_view_page_find(view, page_id);
   if (!page)
     return EINA_FALSE;
   /* A walk over the whole scrollback maps one page after the other: the
    * last one mapped for a read, beyond the window, is let go of first. Its
    * memory stays until the main loop runs again, for the reader that may
    * still be looking at it. */
   if (view->read_page && (view->read_page_id != page_id))
     {
        BacklogViewPage *read = backlog_view_page_find(view,
                                                       view->read_page_id);

        view->read_page = EINA_FALSE;
        if (read && read->mapped && !_page_kept(view, read))
          _page_let_go(view, read);
     }
   if (!page->mapped)
     _local_page_map(view, page_id);
   page = backlog_view_page_find(view, page_id);
   if (!page || !page->mapped)
     return EINA_FALSE;
   if (!_page_kept(view, page))
     {
        view->read_page = EINA_TRUE;
        view->read_page_id = page_id;
        _release_pass_schedule(view);
     }
   return EINA_TRUE;
}

void
backlog_view_focus_set(BacklogView *view, Eina_Bool focus)
{
   EINA_SAFETY_ON_NULL_RETURN(view);
   if (view->focused == !!focus)
     return;
   view->focused = !!focus;
   backlog_view_local_follow(view);
   _window_update(view);
}

Eina_Bool
backlog_view_active_get(const BacklogView *view)
{
   EINA_SAFETY_ON_NULL_RETURN_VAL(view, EINA_FALSE);
   return _view_active(view);
}

#if defined(BINARY_TYTEST)
void
backlog_view_test_quiet_seconds_set(double seconds)
{
   _test_quiet_seconds = seconds;
}
#endif

BacklogView *
backlog_view_new(Termpty *ty, const BacklogViewSource *src, void *data)
{
   BacklogView *view;

   EINA_SAFETY_ON_NULL_RETURN_VAL(ty, NULL);
   EINA_SAFETY_ON_NULL_RETURN_VAL(src, NULL);
   view = calloc(1, sizeof(*view));
   if (!view)
     return NULL;
   view->ty = ty;
   view->src = *src;
   view->data = data;
   return view;
}

void
backlog_view_free(BacklogView *view)
{
   if (!view)
     return;
   if (view->release_idler)
     ecore_idler_del(view->release_idler);
   if (view->quiet_timer)
     ecore_timer_del(view->quiet_timer);
   if (view->store)
     {
        backlog_store_prefetch_cb_set(view->store, NULL, NULL);
        backlog_store_moved_cb_set(view->store, NULL, NULL);
     }
   while (view->pages_count)
     _page_forget_oldest(view);
   if (view->ty->backlog_view == view)
     view->ty->backlog_view = NULL;
   free(view->tail);
   free(view->pages);
   free(view);
}

#if defined(BINARY_TYTEST)

#include <assert.h>
#include "termptyops.h"
#include "unit_tests.h"

#define _TEST_ENTRIES_PER_PAGE 128u

/* What the view asked of its source, counted since the test last looked */
typedef struct
{
   Eina_Bool connected;
   int       page_requests;
   uint32_t  page_request_id;
   int       releases;
   uint32_t  release_id;
   int       map_requests;
   uint32_t  map_first;
   uint32_t  map_count;
} Test_Source;

static Eina_Bool
_test_page_request(void *data, uint32_t page_id)
{
   Test_Source *src = data;

   if (!src->connected)
     return EINA_FALSE;
   src->page_requests++;
   src->page_request_id = page_id;
   return EINA_TRUE;
}

static void
_test_page_release(void *data, uint32_t page_id)
{
   Test_Source *src = data;

   if (!src->connected)
     return;
   src->releases++;
   src->release_id = page_id;
}

static Eina_Bool
_test_map_request(void *data, uint32_t first, uint32_t count)
{
   Test_Source *src = data;

   if (!src->connected)
     return EINA_FALSE;
   src->map_requests++;
   src->map_first = first;
   src->map_count = count;
   return EINA_TRUE;
}

static const BacklogViewSource _test_source =
{
   _test_page_request,
   _test_page_release,
   _test_map_request
};

/* How many times counter went up since the last call */
static int
_test_sent(int *counter)
{
   int n = *counter;

   *counter = 0;
   return n;
}

/* A pty without a store, as the shadow pty of a tymux client is, with a
 * ring of backsize slots. */
static Termpty *
_test_pty_new(int w, int h, size_t backsize)
{
   Termpty *ty = calloc(1, sizeof(Termpty));

   assert(ty);
   /* the view keeps its activity on a timer */
   ecore_init();
   ty->w = w;
   ty->h = h;
   ty->fd = -1;
   ty->slavefd = -1;
   ty->pid = -1;
   ty->screen = calloc(1, sizeof(Termcell) * w * h);
   ty->screen2 = calloc(1, sizeof(Termcell) * w * h);
   ty->hl.bitmap = calloc(1, HL_LINKS_MAX / 8);
   ty->hl.links = calloc(HL_LINKS_MAX, sizeof(Term_Link));
   assert(ty->screen && ty->screen2 && ty->hl.bitmap && ty->hl.links);
   ty->hl.bitmap[0] = 1;
   ty->hl.size = HL_LINKS_MAX;
   termpty_resize_tabs(ty, 0, w);
   termpty_reset_state(ty);
   ty->backlog_external_only = 1;
   termpty_backlog_size_set(ty, backsize);
   return ty;
}

static BacklogView *
_test_view_new(Termpty *ty, Test_Source *src)
{
   BacklogView *view;

   memset(src, 0, sizeof(*src));
   view = backlog_view_new(ty, &_test_source, src);
   assert(view);
   return view;
}

/* Gives page the mapping that _test_page_new() made, for the view to
 * unmap. */
static void
_test_page_attach(BacklogViewPage *page, TermSrvBacklogPage *mapped)
{
   page->mapped = mapped;
   page->map_size = termsrv_backlog_page_size(mapped->header_size);
   page->mapped_size = page->map_size;
   page->header_size = mapped->header_size;
   page->entries_per_page = mapped->entries_per_page;
}

/* A page image as a store would publish it, n entries of widths[] cells,
 * entry k starting with the codepoint first + k. Anonymous memory rather
 * than heap, as the view unmaps a page it drops. */
static TermSrvBacklogPage *
_test_page_new(uint32_t id, uint32_t n, const uint32_t *widths,
               Eina_Unicode first)
{
   uint32_t header_size =
      termsrv_backlog_header_size(_TEST_ENTRIES_PER_PAGE, 4096);
   TermSrvBacklogPage *page;
   Termcell *cells;
   uint32_t k, off = 0;

   page = mmap(NULL, termsrv_backlog_page_size(header_size),
               PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
   assert(page != MAP_FAILED);
   cells = (Termcell *)((char *)page + header_size);
   page->magic = TERMSRV_BACKLOG_MAGIC;
   page->version = TERMSRV_BACKLOG_VERSION;
   page->page_id = id;
   page->header_size = header_size;
   page->entries_per_page = _TEST_ENTRIES_PER_PAGE;
   for (k = 0; k < n; k++)
     {
        termsrv_backlog_entry_off(page)[k] = off;
        if (widths[k] > 0)
          cells[off].codepoint = first + k;
        atomic_store(&termsrv_backlog_entry_w(page,
                                              _TEST_ENTRIES_PER_PAGE)[k],
                     widths[k]);
        off += widths[k];
     }
   atomic_store(&page->num_entries, n);
   return page;
}

/* A map reply, then the sync that follows it */
static void
_test_map_set(BacklogView *view, const void *payload, uint32_t size)
{
   backlog_view_map_set(view, payload, size);
   backlog_view_sync(view);
}

static void
_test_view_free(BacklogView *view, Termpty *ty)
{
   backlog_view_free(view);
   termpty_free(ty);
   ecore_shutdown();
}

/* Test: backlog_view_sync() pushes the entries of the pages whose widths
 * are known, in page order, follows the newest entry as it grows, and the
 * entries of an evicted page leave with it. */
int
tytest_backlog_view_sync(void)
{
   const uint32_t first_w[] = { 5, 5, 5 }, head_w[] = { 3 };
   _Atomic uint32_t sealed_w[] = { 10, 0 };
   TermSrvMsgBacklogMapReq echo = { 1, 1 };
   unsigned char map[256];
   uint32_t off = sizeof(echo);
   Termpty *ty = _test_pty_new(10, 2, 32);
   Test_Source src;
   BacklogView *view = _test_view_new(ty, &src);
   int scroll;

   _pages_range_set(view, 0, 1);
   _test_page_attach(&view->pages[0], _test_page_new(0, 3, first_w, 'a'));
   assert(backlog_view_sync(view));
   assert(termpty_backlog_length(ty) == 3);
   assert(BACKLOG_ROW_GET(ty, 1)->cells[0].codepoint == 'c');
   assert(BACKLOG_ROW_GET(ty, 3)->cells[0].codepoint == 'a');
   assert(!backlog_view_sync(view));

   /* the newest entry grows from 5 to 25 cells, 3 rows of 10 */
   atomic_store(&termsrv_backlog_entry_w((TermSrvBacklogPage *)
                                         view->pages[0].mapped,
                                         _TEST_ENTRIES_PER_PAGE)[2], 25);
   assert(backlog_view_sync(view));
   assert(termpty_backlog_length(ty) == 5);
   assert(BACKLOG_ROW_GET(ty, 1)->w == 25);

   /* page 1 sealed before it was mapped, page 2 is the new head: nothing
    * of the head goes in before the widths of page 1 are known */
   _pages_range_set(view, 0, 3);
   _test_page_attach(&view->pages[2], _test_page_new(2, 1, head_w, 'z'));
   assert(!backlog_view_sync(view));
   assert(termpty_backlog_length(ty) == 5);

   memcpy(map, &echo, sizeof(echo));
   assert(termsrv_backlog_map_page_append(map, sizeof(map), &off, 1, 2,
                                          sealed_w) == 0);
   _test_map_set(view, map, off);
   assert(view->pushed_total == 3 + 2 + 1);
   assert(termpty_backlog_length(ty) == 5 + 1 + 1 + 1);
   assert(BACKLOG_ROW_GET(ty, 1)->cells[0].codepoint == 'z');
   assert(BACKLOG_ROW_GET(ty, 2)->w == 0);
   assert(BACKLOG_ROW_GET(ty, 3)->w == 10);
   /* page 1 is not mapped: it reads as blank */
   assert(BACKLOG_ROW_GET(ty, 3)->cells[9].codepoint == 0);
   assert(BACKLOG_ROW_GET(ty, 4)->cells[0].codepoint == 'c');
   assert(BACKLOG_ROW_GET(ty, 6)->cells[0].codepoint == 'a');

   /* page 0 is evicted, under a terminal scrolled back to it */
   scroll = termpty_backlog_length(ty);
   _pages_range_set(view, 1, 2);
   assert(view->pages_count == 2);
   assert(view->pushed_total == 3);
   assert(termpty_backlog_length(ty) == 3);
   assert(BACKLOG_ROW_GET(ty, 1)->cells[0].codepoint == 'z');
   assert(BACKLOG_ROW_GET(ty, 4)->cells == NULL);
   termpty_backscroll_adjust(ty, &scroll);
   assert(scroll == 3);

   _test_view_free(view, ty);
   return 0;
}

/* Test: when the pages of the source hold more entries than the ring,
 * before the eviction reaches the view, the oldest page is dropped to make
 * room. */
int
tytest_backlog_view_ring_full(void)
{
   const uint32_t w[] = { 1, 1, 1 };
   /* 5 entries fit */
   Termpty *ty = _test_pty_new(10, 2, 6);
   Test_Source src;
   BacklogView *view = _test_view_new(ty, &src);

   _pages_range_set(view, 7, 2);
   _test_page_attach(&view->pages[0], _test_page_new(7, 3, w, 'a'));
   _test_page_attach(&view->pages[1], _test_page_new(8, 3, w, 'd'));
   assert(backlog_view_sync(view));
   assert(view->pages_count == 1);
   assert(view->pages[0].id == 8);
   assert(view->pushed_total == 3);
   assert(termpty_backlog_length(ty) == 3);
   assert(BACKLOG_ROW_GET(ty, 1)->cells[0].codepoint == 'f');
   assert(BACKLOG_ROW_GET(ty, 3)->cells[0].codepoint == 'd');

   /* and the next page pushes page 8 out in turn */
   _pages_range_set(view, 8, 2);
   _test_page_attach(&view->pages[1], _test_page_new(9, 3, w, 'g'));
   assert(backlog_view_sync(view));
   assert(view->pages[0].id == 9);
   assert(view->pages[0].pushed == 3);

   _test_view_free(view, ty);
   return 0;
}

/* Test: a map reply that stores nothing, because the page it was asked for
 * got mapped meanwhile, still leads to asking for a page that sealed while
 * it was on its way. */
int
tytest_backlog_view_map_again(void)
{
   const uint32_t w[] = { 1 };
   TermSrvMsgBacklogMapReq echo = { 0, 1 };
   _Atomic uint32_t widths[] = { 1 };
   unsigned char map[64];
   uint32_t off = sizeof(echo);
   Termpty *ty = _test_pty_new(10, 2, 32);
   Test_Source src;
   BacklogView *view = _test_view_new(ty, &src);

   /* an active view, for the head to be asked for */
   backlog_view_focus_set(view, EINA_TRUE);
   src.connected = EINA_TRUE;
   /* page 0 is the head, asked for */
   _pages_range_set(view, 0, 1);
   assert(view->page_pending && view->page_pending_id == 0);
   /* it seals: its widths are asked for */
   _pages_range_set(view, 0, 2);
   assert(_test_sent(&src.map_requests) == 1);
   assert(src.map_first == 0 && src.map_count == 1);
   /* page 1 seals while that map request is out */
   _pages_range_set(view, 0, 3);
   assert(_test_sent(&src.map_requests) == 0);
   /* page 0 arrives before the map reply */
   _test_page_attach(&view->pages[0], _test_page_new(0, 1, w, 'a'));
   view->page_pending = EINA_FALSE;

   memcpy(map, &echo, sizeof(echo));
   assert(termsrv_backlog_map_page_append(map, sizeof(map), &off, 0, 1,
                                          widths) == 0);
   _test_map_set(view, map, off);
   assert(_test_sent(&src.map_requests) == 1);
   assert(src.map_first == 1 && src.map_count == 1);

   _test_view_free(view, ty);
   return 0;
}

/* Test: a map reply that stopped short and stored nothing, as every page
 * it covered was mapped already, is still followed by a request for the
 * pages it left out. */
int
tytest_backlog_view_map_short(void)
{
   const uint32_t w[] = { 1 };
   TermSrvMsgBacklogMapReq echo = { 0, 4 };
   _Atomic uint32_t widths[] = { 1 };
   unsigned char map[128];
   uint32_t off = sizeof(echo), id;
   Termpty *ty = _test_pty_new(10, 2, 32);
   Test_Source src;
   BacklogView *view = _test_view_new(ty, &src);

   src.connected = EINA_TRUE;
   _pages_range_set(view, 0, 11);
   assert(_test_sent(&src.map_requests) == 1);
   assert(src.map_first == 0 && src.map_count == 10);
   for (id = 0; id < 4; id++)
     _test_page_attach(&view->pages[id], _test_page_new(id, 1, w, 'a'));

   memcpy(map, &echo, sizeof(echo));
   for (id = 0; id < 4; id++)
     assert(termsrv_backlog_map_page_append(map, sizeof(map), &off, id, 1,
                                            widths) == 0);
   _test_map_set(view, map, off);
   assert(_test_sent(&src.map_requests) == 1);
   assert(src.map_first == 4 && src.map_count == 6);

   _test_view_free(view, ty);
   return 0;
}

/* Test: an entry that lies beyond the bytes the page is mapped to, as a
 * header written by another process may, reads as empty instead of past the
 * mapping. The pages after it are protected, so a read there faults. */
int
tytest_backlog_view_entry_beyond_mapping(void)
{
   const uint32_t w[] = { 1, 1 };
   Termpty *ty = _test_pty_new(10, 2, 32);
   Test_Source src;
   BacklogView *view = _test_view_new(ty, &src);
   TermSrvBacklogPage *mapped = _test_page_new(0, 2, w, 'a');
   BacklogViewPage *page;
   uint32_t cells_mapped;
   int err;

   _pages_range_set(view, 0, 1);
   page = &view->pages[0];
   _test_page_attach(page, mapped);
   page->mapped_size = mapped->header_size + 4096;
   err = mprotect((char *)mapped + page->mapped_size,
                  page->map_size - page->mapped_size, PROT_NONE);
   assert(!err);
   cells_mapped = 4096 / sizeof(Termcell);
   termsrv_backlog_entry_off(mapped)[1] = cells_mapped;

   assert(backlog_view_sync(view));
   assert(termpty_backlog_length(ty) == 2);
   assert(BACKLOG_ROW_GET(ty, 2)->cells[0].codepoint == 'a');
   assert(BACKLOG_ROW_GET(ty, 1)->w == 0);

   _test_view_free(view, ty);
   return 0;
}

/* Test: the head of a local view grows as an entry outgrows its mapping, in
 * place or moving: the view learns the new size, and reads the entry that
 * lies past the old one. */
int
tytest_backlog_view_local_grow(void)
{
   enum { BIG = 100000 };
   Termcell small[10];
   Termcell *big = calloc(BIG, sizeof(Termcell));
   Termpty *ty = _test_pty_new(10, 2, 32);
   BacklogStore *bs = backlog_store_new("view-grow", BACKLOG_STORE_ANON, 2000);
   BacklogView *view;
   BacklogViewPage *page;
   Termcell *cells;
   size_t old_size;
   uint32_t w;

   assert(big && bs);
   memset(small, 0, sizeof(small));
   big[BIG - 1].codepoint = 'x';
   assert(backlog_store_append(bs, small, 10, BACKLOG_STORE_NEW, EINA_FALSE,
                               NULL));
   view = backlog_view_local_new(ty, bs);
   assert(view);
   /* an active view, that maps the head it is told of */
   backlog_view_focus_set(view, EINA_TRUE);
   _pages_range_set(view, 0, 1);
   page = &view->pages[0];
   assert(page->mapped);
   old_size = backlog_store_page_map_size(bs, 0);
   assert(page->mapped_size == old_size);

   assert(backlog_store_append(bs, big, BIG, BACKLOG_STORE_NEW, EINA_FALSE,
                               NULL));
   assert(backlog_store_page_map_size(bs, 0) > old_size);
   assert(page->mapped_size == backlog_store_page_map_size(bs, 0));
   assert(page->mapped == backlog_store_page_get(bs, 0));
   assert((BIG + 10) * sizeof(Termcell) > old_size - page->header_size);
   cells = _page_entry_get(page, 1, &w);
   assert(w == BIG && cells[BIG - 1].codepoint == 'x');

   _test_view_free(view, ty);
   backlog_store_free(bs);
   free(big);
   return 0;
}

/* Test: a map reply that does not echo the range asked for, or one that
 * keeps echoing the same start, does not make the view ask again and again:
 * only an echo that advances does. */
int
tytest_backlog_view_map_echo(void)
{
   const uint32_t w[] = { 1 };
   _Atomic uint32_t widths[] = { 1 };
   const TermSrvMsgBacklogMapReq echos[] = { { 0, 4 }, { 0, 0 }, { 20, 3 } };
   unsigned char map[128];
   uint32_t off, id;
   unsigned int e;
   Termpty *ty = _test_pty_new(10, 2, 32);
   Test_Source src;
   BacklogView *view = _test_view_new(ty, &src);

   src.connected = EINA_TRUE;
   _pages_range_set(view, 0, 11);
   assert(_test_sent(&src.map_requests) == 1);
   for (id = 0; id < 4; id++)
     _test_page_attach(&view->pages[id], _test_page_new(id, 1, w, 'a'));

   /* the first echo advances: the rest is asked for */
   for (e = 0; e < 3; e++)
     {
        off = sizeof(echos[e]);
        memcpy(map, &echos[e], sizeof(echos[e]));
        for (id = 0; id < 4; id++)
          assert(termsrv_backlog_map_page_append(map, sizeof(map), &off, id,
                                                 1, widths) == 0);
        _test_map_set(view, map, off);
        if (e == 0)
          {
             assert(_test_sent(&src.map_requests) == 1);
             assert(src.map_first == 4 && src.map_count == 6);
          }
        else
          assert(_test_sent(&src.map_requests) == 0);
        /* the same start again: nothing new */
        assert(view->pages[5].map_asked);
     }
   /* a reply echoing the start again, while the rest is out, is not an
    * advance, however often it comes */
   for (e = 0; e < 3; e++)
     {
        off = sizeof(echos[0]);
        memcpy(map, &echos[0], sizeof(echos[0]));
        assert(termsrv_backlog_map_page_append(map, sizeof(map), &off, 0, 1,
                                               widths) == 0);
        _test_map_set(view, map, off);
        assert(_test_sent(&src.map_requests) == 0);
     }

   _test_view_free(view, ty);
   return 0;
}

/* Test: a map reply that brings nothing, an empty or a malformed one, is
 * not followed by another map request before the next range. */
int
tytest_backlog_view_map_empty(void)
{
   TermSrvMsgBacklogMapReq echo = { 0, 0 };
   unsigned char bad[sizeof(echo) + 4] = { 0 };
   Termpty *ty = _test_pty_new(10, 2, 32);
   Test_Source src;
   BacklogView *view = _test_view_new(ty, &src);

   src.connected = EINA_TRUE;
   _pages_range_set(view, 0, 3);
   assert(_test_sent(&src.map_requests) == 1);
   assert(src.map_first == 0 && src.map_count == 2);

   _test_map_set(view, &echo, sizeof(echo));
   assert(!view->map_pending);
   assert(_test_sent(&src.map_requests) == 0);

   _pages_range_set(view, 0, 3);
   assert(_test_sent(&src.map_requests) == 1);
   assert(src.map_first == 0 && src.map_count == 2);

   _test_map_set(view, bad, sizeof(bad));
   assert(_test_sent(&src.map_requests) == 0);

   _test_view_free(view, ty);
   return 0;
}

/* Test: a page request for a page that got evicted never gets an answer:
 * the range that shows the eviction frees the view to ask for the next. */
int
tytest_backlog_view_pending_evicted(void)
{
   Termpty *ty = _test_pty_new(10, 2, 32);
   Test_Source src;
   BacklogView *view = _test_view_new(ty, &src);

   /* an active view, for the head to be asked for */
   backlog_view_focus_set(view, EINA_TRUE);
   src.connected = EINA_TRUE;
   _pages_range_set(view, 5, 1);
   assert(_test_sent(&src.page_requests) == 1);
   assert(src.page_request_id == 5);
   _pages_range_set(view, 6, 1);
   assert(_test_sent(&src.page_requests) == 1);
   assert(src.page_request_id == 6);
   assert(view->page_pending && view->page_pending_id == 6);

   _test_view_free(view, ty);
   return 0;
}

/* Test: a refused page request, for a page the source could not export,
 * ends the wait for it and marks the page: the next page is asked for, and
 * the failed ones only again once the range of pages changes, not at every
 * range. */
int
tytest_backlog_view_page_refused(void)
{
   Termpty *ty = _test_pty_new(10, 2, 32);
   Test_Source src;
   BacklogView *view = _test_view_new(ty, &src);

   src.connected = EINA_TRUE;
   /* scrolled back, for the pages behind the head to be wanted */
   view->viewport_scrolled = EINA_TRUE;
   _pages_range_set(view, 0, 2);
   assert(_test_sent(&src.page_requests) == 1);
   assert(src.page_request_id == 1);

   backlog_view_page_set(view, 1, NULL, 0);
   assert(view->pages[1].failed && !view->pages[1].mapped);
   assert(_test_sent(&src.page_requests) == 1);
   assert(src.page_request_id == 0);
   assert(view->page_pending && view->page_pending_id == 0);

   backlog_view_page_set(view, 0, NULL, 0);
   assert(view->pages[0].failed);
   assert(!view->page_pending);
   assert(_test_sent(&src.page_requests) == 0);

   /* the same pages again: nothing is asked for */
   _pages_range_set(view, 0, 2);
   assert(view->pages[0].failed && view->pages[1].failed);
   assert(_test_sent(&src.page_requests) == 0);

   /* another page appeared: they are asked for again, the head first */
   _pages_range_set(view, 0, 3);
   assert(!view->pages[0].failed);
   assert(_test_sent(&src.page_requests) == 1);
   assert(src.page_request_id == 2);

   _test_view_free(view, ty);
   return 0;
}

/* Test: map widths of the head are not taken: the head grows, and is
 * followed through its mapping. */
int
tytest_backlog_view_map_head(void)
{
   TermSrvMsgBacklogMapReq echo = { 0, 1 };
   _Atomic uint32_t widths[] = { 4, 4 };
   unsigned char map[64];
   uint32_t off = sizeof(echo);
   Termpty *ty = _test_pty_new(10, 2, 32);
   Test_Source src;
   BacklogView *view = _test_view_new(ty, &src);

   _pages_range_set(view, 0, 1);
   memcpy(map, &echo, sizeof(echo));
   assert(termsrv_backlog_map_page_append(map, sizeof(map), &off, 0, 2,
                                          widths) == 0);
   _test_map_set(view, map, off);
   assert(view->pages[0].widths == NULL);
   assert(view->pushed_total == 0);
   assert(termpty_backlog_length(ty) == 0);

   _test_view_free(view, ty);
   return 0;
}

/* Test: releasing a page points its entries at the shared blank cells,
 * with their widths kept, and tells the source. */
int
tytest_backlog_view_release(void)
{
   const uint32_t sealed_w[] = { 12, 3 }, head_w[] = { 2 };
   Termpty *ty = _test_pty_new(10, 2, 32);
   Test_Source src;
   BacklogView *view = _test_view_new(ty, &src);

   src.connected = EINA_TRUE;
   _pages_range_set(view, 0, 2);
   view->page_pending = EINA_FALSE;
   view->map_pending = EINA_FALSE;
   _test_page_attach(&view->pages[0], _test_page_new(0, 2, sealed_w, 'a'));
   _test_page_attach(&view->pages[1], _test_page_new(1, 1, head_w, 'z'));
   assert(backlog_view_sync(view));
   assert(BACKLOG_ROW_GET(ty, 3)->cells[0].codepoint == 'a');
   _test_sent(&src.releases);

   _page_release(view, &view->pages[0]);
   assert(view->pages[0].mapped == NULL);
   assert(view->pages[0].num_widths == 2);
   assert(BACKLOG_ROW_GET(ty, 3)->cells == _blank_cells);
   assert(BACKLOG_ROW_GET(ty, 3)->w == 12);
   assert(BACKLOG_ROW_GET(ty, 2)->cells == _blank_cells);
   assert(BACKLOG_ROW_GET(ty, 2)->w == 3);
   assert(BACKLOG_ROW_GET(ty, 1)->cells[0].codepoint == 'z');
   assert(termpty_backlog_length(ty) == 2 + 1 + 1);
   assert(_test_sent(&src.releases) == 1);
   assert(src.release_id == 0);

   _test_view_free(view, ty);
   return 0;
}

/* Test: the anchor is the page of the entry at the top of the viewport,
 * the head at the bottom, and the pages around it are asked for. */
int
tytest_backlog_view_anchor(void)
{
   const uint32_t w[] = { 1, 1 };
   Termpty *ty = _test_pty_new(10, 2, 32);
   Test_Source src;
   BacklogView *view = _test_view_new(ty, &src);
   unsigned int i;

   _pages_range_set(view, 0, 6);
   for (i = 0; i < 6; i++)
     _test_page_attach(&view->pages[i], _test_page_new(i, 2, w, 'a' + 2 * i));
   assert(backlog_view_sync(view));
   assert(termpty_backlog_length(ty) == 12);

   backlog_view_viewport_set(view, 0);
   assert(_anchor_index(view) == 5);
   backlog_view_viewport_set(view, 12);
   assert(view->anchor_id == 0);
   /* rows 1-2 are page 5, rows 3-4 page 4 */
   backlog_view_viewport_set(view, 3);
   assert(view->anchor_id == 4);
   backlog_view_viewport_set(view, 6);
   assert(view->anchor_id == 3);

   /* unmapped, page 2 is closest behind the anchor, then 1 */
   _page_release(view, &view->pages[1]);
   _page_release(view, &view->pages[2]);
   src.connected = EINA_TRUE;
   backlog_view_viewport_set(view, 6);
   assert(_test_sent(&src.page_requests) == 1);
   assert(src.page_request_id == 2);

   _test_view_free(view, ty);
   return 0;
}

/* Test: a head that gives entries back, or narrows its newest one, is
 * followed by dropping or trimming the newest entries of the pty, and
 * entries stored again in their place are read anew.
 * A head that goes away takes its entries along and is released, and the
 * page before, the head again, is followed through its mapping rather than
 * the widths known for it. */
int
tytest_backlog_view_head_shrink(void)
{
   const uint32_t sealed_w[] = { 4, 4, 4 }, head_w[] = { 1, 2, 25, 4, 5 };
   TermSrvBacklogPage *head;
   _Atomic uint32_t *head_ew;
   Termcell *head_cells;
   Termpty *ty = _test_pty_new(10, 2, 32);
   Test_Source src;
   BacklogView *view = _test_view_new(ty, &src);

   src.connected = EINA_TRUE;
   _pages_range_set(view, 0, 2);
   view->page_pending = EINA_FALSE;
   view->map_pending = EINA_FALSE;
   view->pages[0].widths = malloc(sizeof(sealed_w));
   assert(view->pages[0].widths);
   memcpy(view->pages[0].widths, sealed_w, sizeof(sealed_w));
   view->pages[0].num_widths = 3;
   head = _test_page_new(1, 5, head_w, 'k');
   head_ew = termsrv_backlog_entry_w(head, _TEST_ENTRIES_PER_PAGE);
   _test_page_attach(&view->pages[1], head);
   assert(backlog_view_sync(view));
   assert(view->pushed_total == 8);
   assert(termpty_backlog_length(ty) == 3 + 1 + 1 + 3 + 1 + 1);

   /* the source takes 2 entries back */
   atomic_store(&head->num_entries, 3);
   atomic_store(&head_ew[3], 0);
   atomic_store(&head_ew[4], 0);
   assert(backlog_view_sync(view));
   assert(view->pages[1].pushed == 3);
   assert(view->pushed_total == 6);
   assert(termpty_backlog_length(ty) == 3 + 1 + 1 + 3);
   assert(BACKLOG_ROW_GET(ty, 1)->cells[0].codepoint == 'k' + 2);
   assert(BACKLOG_ROW_GET(ty, 1)->w == 25);
   assert(BACKLOG_ROW_GET(ty, 3)->cells[0].codepoint == 'k');
   assert(BACKLOG_ROW_GET(ty, 4)->w == 4);
   assert(!backlog_view_sync(view));

   /* then its newest entry narrows */
   atomic_store(&head_ew[2], 7);
   assert(backlog_view_sync(view));
   assert(BACKLOG_ROW_GET(ty, 1)->w == 7);
   assert(termpty_backlog_length(ty) == 3 + 1 + 1 + 1);

   /* 2 entries taken back and 2 others stored between two syncs: as many
    * entries, the newest as wide, but other offsets and widths */
   head_cells = (Termcell *)((char *)head + head->header_size);
   termsrv_backlog_entry_off(head)[1] = 1;
   atomic_store(&head_ew[1], 3);
   head_cells[1].codepoint = 'X';
   termsrv_backlog_entry_off(head)[2] = 4;
   atomic_store(&head_ew[2], 7);
   head_cells[4].codepoint = 'Y';
   atomic_fetch_add(&head->generation, 2);
   assert(backlog_view_sync(view));
   assert(view->pages[1].pushed == 3);
   assert(BACKLOG_ROW_GET(ty, 1)->cells[0].codepoint == 'Y');
   assert(BACKLOG_ROW_GET(ty, 1)->w == 7);
   assert(BACKLOG_ROW_GET(ty, 2)->cells[0].codepoint == 'X');
   assert(BACKLOG_ROW_GET(ty, 2)->w == 3);
   assert(BACKLOG_ROW_GET(ty, 3)->cells[0].codepoint == 'k');
   assert(!backlog_view_sync(view));

   /* the head goes, page 0 is the head again */
   _test_sent(&src.releases);
   view->page_pending = EINA_TRUE;
   view->page_pending_id = 1;
   assert(_pages_range_set(view, 0, 1));
   assert(view->pages_count == 1);
   assert(view->pages_next_id == 1);
   assert(view->pushed_total == 3);
   assert(termpty_backlog_length(ty) == 3);
   assert(BACKLOG_ROW_GET(ty, 1)->w == 4);
   assert(BACKLOG_ROW_GET(ty, 4)->cells == NULL);
   assert(_test_sent(&src.releases) == 1);
   assert(src.release_id == 1);
   assert(!view->pages[0].widths);
   assert(view->page_pending && view->page_pending_id == 0);
   assert(!backlog_view_sync(view));

   /* its mapping comes, with an entry taken back meanwhile */
   _test_page_attach(&view->pages[0], _test_page_new(0, 2, sealed_w, 'a'));
   _page_entries_repoint(view, &view->pages[0]);
   assert(backlog_view_sync(view));
   assert(view->pages[0].pushed == 2);
   assert(view->pushed_total == 2);
   assert(termpty_backlog_length(ty) == 2);
   assert(BACKLOG_ROW_GET(ty, 1)->cells[0].codepoint == 'b');
   assert(BACKLOG_ROW_GET(ty, 2)->cells[0].codepoint == 'a');
   assert(BACKLOG_ROW_GET(ty, 3)->cells == NULL);

   _test_view_free(view, ty);
   return 0;
}

/* Test: a head that gives back more entries than the ring still holds
 * leaves the count of the entries held right: none, then those pushed
 * again. */
int
tytest_backlog_view_retract_short(void)
{
   const uint32_t w[] = { 1, 1, 1, 1, 1 };
   Termpty *ty = _test_pty_new(10, 2, 32);
   Test_Source src;
   BacklogView *view = _test_view_new(ty, &src);
   TermSrvBacklogPage *head;

   _pages_range_set(view, 0, 1);
   head = _test_page_new(0, 5, w, 'a');
   _test_page_attach(&view->pages[0], head);
   assert(backlog_view_sync(view));
   assert(view->pushed_total == 5);

   /* the ring lost the 3 oldest, then the head goes down to 2 */
   termpty_backlog_external_drop_oldest(ty, 3);
   atomic_store(&head->num_entries, 2);
   assert(backlog_view_sync(view));
   assert(view->pages[0].pushed == 2);
   assert(view->pushed_total == 2);
   assert(termpty_backlog_length(ty) == 2);
   assert(BACKLOG_ROW_GET(ty, 1)->cells[0].codepoint == 'b');
   assert(BACKLOG_ROW_GET(ty, 2)->cells[0].codepoint == 'a');

   _test_view_free(view, ty);
   return 0;
}

static Eina_Bool
_test_loop_quit_cb(void *data EINA_UNUSED)
{
   ecore_main_loop_quit();
   return ECORE_CALLBACK_CANCEL;
}

/* Runs the main loop, idlers and timers included, for a while */
static void
_test_loop_run(double seconds)
{
   ecore_timer_add(seconds, _test_loop_quit_cb, NULL);
   ecore_main_loop_begin();
}

static void
_test_page_give(BacklogView *view, TermSrvBacklogPage *page)
{
   backlog_view_page_set(view, page->page_id, page,
                         termsrv_backlog_page_size(page->header_size));
}

/* Test: at the bottom, an active view of a remote source asks for the page
 * before the head while the head does not fill the screen, and lets go of
 * it once it does; quiet, it lets go of the head too. A new head makes it
 * active: the new head is asked for, then the page before it. */
int
tytest_backlog_view_remote_short_head(void)
{
   const uint32_t sealed_w[] = { 3, 3 }, head_w[] = { 2, 2, 2, 2 };
   TermSrvBacklogPage *head;
   Termpty *ty = _test_pty_new(10, 4, 32);
   Test_Source src;
   BacklogView *view = _test_view_new(ty, &src);
   uint32_t k;
   int i;

   backlog_view_test_quiet_seconds_set(0.05);
   src.connected = EINA_TRUE;
   backlog_view_focus_set(view, EINA_TRUE);
   _pages_range_set(view, 0, 2);
   assert(_test_sent(&src.page_requests) == 1);
   assert(src.page_request_id == 1);
   head = _test_page_new(1, 1, head_w, 'w');
   _test_page_give(view, head);
   assert(_test_sent(&src.page_requests) == 1);
   assert(src.page_request_id == 0);
   _test_page_give(view, _test_page_new(0, 2, sealed_w, 'a'));
   backlog_view_sync(view);
   assert(termpty_backlog_length(ty) == 2 + 1);

   /* the head fills the 4 rows of the screen */
   for (k = 1; k < 4; k++)
     {
        termsrv_backlog_entry_off(head)[k] = 2 * k;
        atomic_store(&termsrv_backlog_entry_w(head,
                                              _TEST_ENTRIES_PER_PAGE)[k], 2);
     }
   atomic_store(&head->num_entries, 4);
   assert(backlog_view_sync(view));
   _test_sent(&src.releases);
   _test_loop_run(0.01);
   assert(!view->pages[0].mapped && view->pages[1].mapped);
   assert(_test_sent(&src.releases) == 1);
   assert(src.release_id == 0);

   backlog_view_focus_set(view, EINA_FALSE);
   for (i = 0; (i < 1000) && backlog_view_active_get(view); i++)
     _test_loop_run(0.01);
   _test_loop_run(0.01);
   assert(!view->pages[1].mapped);
   assert(_test_sent(&src.releases) == 1);
   assert(src.release_id == 1);
   assert(BACKLOG_ROW_GET(ty, 1)->cells == _blank_cells);
   assert(BACKLOG_ROW_GET(ty, 1)->w == 2);

   _pages_range_set(view, 0, 3);
   assert(backlog_view_active_get(view));
   assert(_test_sent(&src.page_requests) == 1);
   assert(src.page_request_id == 2);
   _test_page_give(view, _test_page_new(2, 1, head_w, 'z'));
   assert(_test_sent(&src.page_requests) == 1);
   assert(src.page_request_id == 1);
   _test_page_give(view, _test_page_new(1, 4, head_w, 'w'));
   backlog_view_sync(view);
   assert(termpty_backlog_length(ty) == 2 + 4 + 1);
   assert(BACKLOG_ROW_GET(ty, 1)->cells[0].codepoint == 'z');
   assert(BACKLOG_ROW_GET(ty, 2)->cells[0].codepoint == 'w' + 3);

   _test_view_free(view, ty);
   backlog_view_test_quiet_seconds_set(BACKLOG_QUIET_SECONDS);
   return 0;
}

#endif /* BINARY_TYTEST */
