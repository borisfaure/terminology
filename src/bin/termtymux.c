#include "private.h"

#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stddef.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include "termtymux.h"
#include "termptyops.h"
#include "backlog.h"
#include "backlog_window.h"

/* ── pure helpers, unit tested at the bottom of this file ───────────── */

Eina_Bool
termtymux_frame_apply(Termpty *ty, const TermSrvFrame *frame,
                      const TermSrvCell *cells)
{
   EINA_SAFETY_ON_NULL_RETURN_VAL(ty, EINA_FALSE);
   EINA_SAFETY_ON_NULL_RETURN_VAL(frame, EINA_FALSE);
   EINA_SAFETY_ON_NULL_RETURN_VAL(cells, EINA_FALSE);

   if (frame->cols == 0 || frame->rows == 0 ||
       frame->cols > TERMSRV_MAX_COLS || frame->rows > TERMSRV_MAX_ROWS)
     return EINA_FALSE;

   if ((int)frame->cols != ty->w || (int)frame->rows != ty->h)
     {
        size_t old_sz = (size_t)(ty->w * ty->h) * sizeof(Termcell);
        size_t new_sz = (size_t)(frame->cols * frame->rows) * sizeof(Termcell);

        /* Both buffers always hold at least ty->w * ty->h cells: a shrink
         * leaves them alone, and a grow resizes screen then screen2 before
         * ty->w and ty->h change, so a failed realloc leaves them valid for
         * the old size. */
        if (new_sz > old_sz)
          {
             Termcell *s1, *s2;

             s1 = realloc(ty->screen, new_sz);
             if (!s1) return EINA_FALSE;
             ty->screen = s1;

             s2 = realloc(ty->screen2, new_sz);
             if (!s2) return EINA_FALSE;
             ty->screen2 = s2;
          }

        ty->w = (int)frame->cols;
        ty->h = (int)frame->rows;
        termpty_resize_tabs(ty, 0, ty->w);
     }

   memcpy(ty->screen, cells,
         (size_t)(frame->cols * frame->rows) * sizeof(Termcell));
   ty->cursor_state.cx = (int)frame->cursor_x;
   ty->cursor_state.cy = (int)frame->cursor_y;
   ty->termstate.hide_cursor = frame->cursor_visible ? 0 : 1;
   /* the daemon always writes cells in display order */
   ty->circular_offset = 0;

   return EINA_TRUE;
}

int
termtymux_frame_read(const TermSrvShmHeader *shm, TermSrvFrame *frame,
                     TermSrvCell **cells, size_t *capacity)
{
   for (;;)
     {
        TermSrvCell *grown;
        int res = termsrv_shm_read(shm, frame, *cells, *capacity);

        if (res <= 0) return res;
        grown = realloc(*cells, (size_t)frame->cols * frame->rows *
                        sizeof(TermSrvCell));
        if (!grown) return -1;
        *cells = grown;
        *capacity = (size_t)frame->cols * frame->rows;
     }
}

void
termtymux_modes_apply(Termpty *ty, const TermSrvMsgNotify *notify)
{
   EINA_SAFETY_ON_NULL_RETURN(ty);
   EINA_SAFETY_ON_NULL_RETURN(notify);

   ty->termstate.appcursor = notify->appcursor ? 1 : 0;
   ty->termstate.alt_kp = notify->appkeypad ? 1 : 0;
   ty->mouse_mode = notify->mouse_mode;
   ty->mouse_ext = notify->mouse_ext;
   ty->bracketed_paste = notify->bracketed_paste ? 1 : 0;
   ty->focus_reporting = notify->focus_reporting ? 1 : 0;
}

Eina_Bool
termtymux_input_chunks_send(const char *input, int len,
                            Eina_Bool (*send_cb) (void *data, const char *buf, int len),
                            void *data)
{
   int off;

   EINA_SAFETY_ON_NULL_RETURN_VAL(send_cb, EINA_FALSE);
   if (len <= 0) return EINA_TRUE;
   EINA_SAFETY_ON_NULL_RETURN_VAL(input, EINA_FALSE);

   for (off = 0; off < len; off += TERMSRV_MAX_MSG_PAYLOAD)
     {
        int chunk = len - off;

        if (chunk > (int)TERMSRV_MAX_MSG_PAYLOAD)
          chunk = TERMSRV_MAX_MSG_PAYLOAD;
        if (!send_cb(data, input + off, chunk))
          return EINA_FALSE;
     }
   return EINA_TRUE;
}

/* ── shadow Termpty: no child process, fd == -1, pid == -1 ─────────── */

static Termpty *
_shadow_pty_new(int cols, int rows, Config *config)
{
   Termpty *ty;

   if (cols <= 0) cols = 80;
   if (rows <= 0) rows = 24;

   ty = calloc(1, sizeof(Termpty));
   if (!ty) return NULL;

   ty->config = config;
   ty->w = cols;
   ty->h = rows;
   ty->fd = -1;
   ty->slavefd = -1;
   ty->pid = -1;

   ty->screen = calloc(1, sizeof(Termcell) * ty->w * ty->h);
   ty->screen2 = calloc(1, sizeof(Termcell) * ty->w * ty->h);
   ty->hl.bitmap = calloc(1, HL_LINKS_MAX / 8);
   /* Cells copied from the daemon's frame carry a link_id from ITS hl
    * table, which this shadow pty has no matching entries for (the wire
    * protocol does not transfer hyperlink targets - out of scope for this
    * slice). Give hl.links the full range so any such index is a zeroed,
    * inert Term_Link instead of an out-of-bounds read. */
   ty->hl.links = calloc(HL_LINKS_MAX, sizeof(Term_Link));
   if (!ty->screen || !ty->screen2 || !ty->hl.bitmap || !ty->hl.links)
     {
        free(ty->screen);
        free(ty->screen2);
        free(ty->hl.bitmap);
        free(ty->hl.links);
        free(ty);
        return NULL;
     }
   ty->hl.bitmap[0] = 1;
   ty->hl.size = HL_LINKS_MAX;

   termpty_resize_tabs(ty, 0, cols);
   termpty_reset_state(ty);
   ty->circular_offset = 0;

   /* One entry per entry of the daemon's backlog pages, so scrolling,
    * selection, search and the miniview work exactly as on a locally
    * spawned terminal. The daemon keeps up to a page more than its
    * scrollback before it evicts the oldest one, and the size of its pages
    * is only known from the first one that arrives: the ring is sized for
    * the largest page. The ring keeps one slot free, so it takes one more
    * to hold a whole page when the scrollback is 0. Without a config
    * (unit tests building a bare shadow pty) it is left at 0, to be sized
    * once by the test. */
   ty->backlog_external_only = 1;
   if (config)
     termpty_backlog_size_set(ty, config->scrollback +
                              TERMSRV_BACKLOG_ENTRIES_MAX + 1);

   return ty;
}

/* ── backlog pages ──────────────────────────────────────────────────── */

#define PAGE_CELLS_MAX \
   ((size_t)TERMSRV_BACKLOG_PAGE_SEAL_CELLS + TERMSRV_BACKLOG_ENTRY_MAX_CELLS)

static Termcell *_blank_cells = NULL;

/* What the entries of the pages that are not mapped point at: one
 * read-only anonymous mapping, which takes no memory however wide the
 * entries, shared by every client of the process. It is never unmapped:
 * clients come and go, and counting them would only give back address
 * space. */
static Termcell *
_blank_cells_get(void)
{
   void *cells;

   if (_blank_cells)
     return _blank_cells;
   cells = mmap(NULL, TERMSRV_BACKLOG_ENTRY_MAX_CELLS * sizeof(Termcell),
                PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
   if (cells == MAP_FAILED)
     {
        ERR("termtymux: mmap blank cells: %s", strerror(errno));
        return NULL;
     }
   _blank_cells = cells;
   return _blank_cells;
}

/* How many entries page has, and whether that is known: from its mapping,
 * or from its widths. */
static uint32_t
_page_entries_get(const TermTymuxPage *page, Eina_Bool *known)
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
_page_entry_off_get(const TermTymuxPage *page)
{
   return (const uint32_t *)(page->mapped + 1);
}

static const _Atomic uint32_t *
_page_entry_w_get(const TermTymuxPage *page)
{
   return (const _Atomic uint32_t *)(_page_entry_off_get(page) +
                                     page->entries_per_page);
}

/* The cells and width of entry k of page. An entry that would not fit in
 * the page is read as empty. Returns NULL if there are no cells to point
 * at. */
static Termcell *
_page_entry_get(const TermTymuxPage *page, uint32_t k, uint32_t *w)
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
       ((size_t)off + *w > PAGE_CELLS_MAX))
     {
        off = 0;
        *w = 0;
     }
   return (Termcell *)((char *)mapped + page->header_size) + off;
}

static TermTymuxPage *
_page_find(TermTymux *ts, uint32_t id)
{
   if (!ts->pages_count || id < ts->pages[0].id ||
       id - ts->pages[0].id >= ts->pages_count)
     return NULL;
   return &ts->pages[id - ts->pages[0].id];
}

/* The entries of the pages newer than page that the shadow pty holds */
static uint32_t
_pages_pushed_after(const TermTymux *ts, const TermTymuxPage *page)
{
   const TermTymuxPage *newer;
   uint32_t n = 0;

   for (newer = page + 1; newer < ts->pages + ts->pages_count; newer++)
     n += newer->pushed;
   return n;
}

/* Points the entries the shadow pty holds for page at its cells again, as
 * they are after mapping or releasing it. */
static void
_page_entries_repoint(TermTymux *ts, TermTymuxPage *page)
{
   uint32_t newer = _pages_pushed_after(ts, page), k;

   for (k = 0; k < page->pushed; k++)
     {
        uint32_t w;
        Termcell *cells = _page_entry_get(page, k, &w);

        if (!cells)
          return;
        termpty_backlog_external_set(ts->shadow_pty,
                                     newer + page->pushed - k, cells, w);
        page->last_w = w;
     }
}

static Eina_Bool
_page_id_send(TermTymux *ts, TermSrvMsgType type, uint32_t id)
{
   TermSrvMsgBacklogPageId msg = { id };

   if (ts->sock_fd < 0)
     return EINA_FALSE;
   if (termsrv_msg_send(ts->sock_fd, type, &msg, sizeof(msg)) < 0)
     {
        ERR("termtymux: send page %u message %d: %s", id, type,
            strerror(errno));
        return EINA_FALSE;
     }
   return EINA_TRUE;
}

static void
_page_unmap(TermTymux *ts, TermTymuxPage *page, Eina_Bool release)
{
   ts->pushed_total -= page->pushed;
   if (page->mapped)
     {
        munmap(page->mapped, termsrv_backlog_page_size(page->header_size));
        if (release)
          _page_id_send(ts, TSRV_MSG_BACKLOG_PAGE_RELEASE, page->id);
     }
   free(page->widths);
}

/* Drops the oldest page and its entries. The daemon is told when it still
 * holds the page for us, not when it evicted it. */
static void
_page_forget_oldest(TermTymux *ts, Eina_Bool release)
{
   TermTymuxPage *page = &ts->pages[0];

   if (page->pushed)
     termpty_backlog_external_drop_oldest(ts->shadow_pty, page->pushed);
   _page_unmap(ts, page, release);
   ts->pages_count--;
   memmove(ts->pages, ts->pages + 1, ts->pages_count * sizeof(*ts->pages));
}

/* Drops the head, that the daemon took back, and its entries. The daemon
 * still counts our hold on it. */
static void
_page_forget_newest(TermTymux *ts)
{
   TermTymuxPage *page = &ts->pages[ts->pages_count - 1];

   if (page->pushed)
     termpty_backlog_external_drop_newest(ts->shadow_pty, page->pushed);
   _page_unmap(ts, page, EINA_TRUE);
   ts->pages_count--;
}

/* The head gives back its newest entries when the daemon's screen is
 * resized. Drops what the shadow pty holds past the entries a page has
 * now, along with the entries of the pages after it, to be pushed again in
 * order. Returns whether entries were dropped. */
static Eina_Bool
_pages_retract(TermTymux *ts)
{
   unsigned int i, j;

   for (i = 0; i < ts->pages_count; i++)
     {
        TermTymuxPage *page = &ts->pages[i];
        Eina_Bool known;
        uint32_t entries = _page_entries_get(page, &known), w;
        size_t drop;
        Termcell *cells;

        if (!known || entries >= page->pushed)
          continue;
        drop = page->pushed - entries + _pages_pushed_after(ts, page);
        ts->pushed_total -=
           termpty_backlog_external_drop_newest(ts->shadow_pty, drop);
        page->pushed = entries;
        for (j = i + 1; j < ts->pages_count; j++)
          ts->pages[j].pushed = 0;
        /* it may have grown again since it was pushed */
        if (entries > 0)
          {
             cells = _page_entry_get(page, entries - 1, &w);
             if (cells)
               {
                  termpty_backlog_external_set(ts->shadow_pty, 1, cells, w);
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
_pages_generation_check(TermTymux *ts)
{
   Eina_Bool changed = EINA_FALSE;
   unsigned int i;

   for (i = 0; i < ts->pages_count; i++)
     {
        TermTymuxPage *page = &ts->pages[i];
        uint32_t generation;

        if (!page->mapped)
          continue;
        generation = atomic_load_explicit(&page->mapped->generation,
                                          memory_order_acquire);
        if (generation == page->generation)
          continue;
        page->generation = generation;
        _page_entries_repoint(ts, page);
        changed = EINA_TRUE;
     }
   return changed;
}

/* Unmaps a sealed page, keeping its widths: its entries read as blank
 * until it is mapped again. */
static void
_page_release(TermTymux *ts, TermTymuxPage *page)
{
   TermSrvBacklogPage *mapped = page->mapped;
   uint32_t *widths, n, k;

   /* the entries must have somewhere to point once it is unmapped */
   if (!_blank_cells_get())
     return;
   n = atomic_load_explicit(&mapped->num_entries, memory_order_acquire);
   /* the entries already pushed keep their widths, whatever the header
    * says now */
   n = MIN(MAX(n, page->pushed), page->entries_per_page);
   widths = malloc(MAX(n, 1) * sizeof(uint32_t));
   if (!widths)
     return;
   for (k = 0; k < n; k++)
     _page_entry_get(page, k, &widths[k]);
   page->widths = widths;
   page->num_widths = n;
   page->mapped = NULL;
   _page_entries_repoint(ts, page);
   munmap(mapped, termsrv_backlog_page_size(page->header_size));
   _page_id_send(ts, TSRV_MSG_BACKLOG_PAGE_RELEASE, page->id);
}

Eina_Bool
termtymux_backlog_sync(TermTymux *ts)
{
   Termpty *ty;
   uint32_t newer;
   unsigned int i;
   Eina_Bool changed;

   EINA_SAFETY_ON_NULL_RETURN_VAL(ts, EINA_FALSE);
   ty = ts->shadow_pty;
   changed = _pages_generation_check(ts);
   changed |= _pages_retract(ts);
   newer = ts->pushed_total;
   for (i = 0; i < ts->pages_count; i++)
     {
        TermTymuxPage *page = &ts->pages[i];
        Eina_Bool known;
        uint32_t entries = _page_entries_get(page, &known);

        newer -= page->pushed;
        if (!known)
          break;
        if (page->pushed > 0)
          {
             uint32_t w;
             Termcell *cells = _page_entry_get(page, page->pushed - 1, &w);

             if (cells && (w != page->last_w))
               {
                  termpty_backlog_external_set(ty, newer + 1, cells, w);
                  page->last_w = w;
                  changed = EINA_TRUE;
               }
          }
        while (page->pushed < entries)
          {
             uint32_t w;
             Termcell *cells = _page_entry_get(page, page->pushed, &w);

             if (!cells)
               return changed;
             /* the ring holds backsize - 1 entries: the daemon only went
              * past it while we have not seen its eviction yet */
             if (ts->pushed_total + 1 >= ty->backsize)
               {
                  if (i == 0)
                    return changed;
                  _page_forget_oldest(ts, EINA_TRUE);
                  i--;
                  page = &ts->pages[i];
                  changed = EINA_TRUE;
                  continue;
               }
             termpty_backlog_external_push(ty, cells, w);
             page->pushed++;
             page->last_w = w;
             ts->pushed_total++;
             changed = EINA_TRUE;
          }
     }
   return changed;
}

static Eina_Bool
_page_is_head(const TermTymux *ts, const TermTymuxPage *page)
{
   return page == &ts->pages[ts->pages_count - 1];
}

/* The page at the top of the viewport */
static int
_anchor_index(const TermTymux *ts)
{
   if (!ts->viewport_scrolled || ts->anchor_id >= ts->pages_next_id)
     return (int)ts->pages_count - 1;
   if (ts->anchor_id < ts->pages[0].id)
     return 0;
   return (int)(ts->anchor_id - ts->pages[0].id);
}

static Eina_Bool
_page_kept(const TermTymux *ts, const TermTymuxPage *page)
{
   if (_page_is_head(ts, page))
     return EINA_TRUE;
   return backlog_window_keeps((int)(page - ts->pages), _anchor_index(ts));
}

static Eina_Bool
_release_idler_cb(void *data)
{
   TermTymux *ts = data;
   unsigned int i;

   ts->release_idler = NULL;
   if (!ts->pages_count)
     return ECORE_CALLBACK_CANCEL;
   for (i = 0; i + 1 < ts->pages_count; i++)
     {
        TermTymuxPage *page = &ts->pages[i];

        if (page->mapped && !_page_kept(ts, page))
          _page_release(ts, page);
     }
   ts->released = EINA_TRUE;
   ts->release_anchor_id = ts->pages[_anchor_index(ts)].id;
   return ECORE_CALLBACK_CANCEL;
}

static void
_release_pass_schedule(TermTymux *ts)
{
   if (!ts->release_idler && ts->sock_fd >= 0)
     ts->release_idler = ecore_idler_add(_release_idler_cb, ts);
}

static Eina_Bool
_page_wanted(const TermTymuxPage *page)
{
   return !page->mapped && !page->failed;
}

/* One PAGE_REQ at a time: the head first, then the pages of the window
 * around the viewport, closest first. */
static void
_pages_request_next(TermTymux *ts)
{
   TermTymuxPage *page = NULL;
   int anchor, i, d;

   if (ts->page_pending || ts->sock_fd < 0 || !ts->pages_count)
     return;
   anchor = _anchor_index(ts);
   if (_page_wanted(&ts->pages[ts->pages_count - 1]))
     page = &ts->pages[ts->pages_count - 1];
   for (d = 0; d <= BACKLOG_KEEP_BEHIND && !page; d++)
     {
        i = anchor - d;
        if (i >= 0 && _page_wanted(&ts->pages[i]))
          page = &ts->pages[i];
        i = anchor + d;
        if (!page && d <= BACKLOG_KEEP_AHEAD &&
            i < (int)ts->pages_count && _page_wanted(&ts->pages[i]))
          page = &ts->pages[i];
     }
   if (!page || !_page_id_send(ts, TSRV_MSG_BACKLOG_PAGE_REQ, page->id))
     return;
   ts->page_pending = EINA_TRUE;
   ts->page_pending_id = page->id;
}

/* Releases the pages the viewport left, once it moved far enough, and asks
 * for those it reached. */
static void
_window_update(TermTymux *ts)
{
   int release_index = -1;

   if (!ts->pages_count)
     return;
   if (ts->released && ts->release_anchor_id >= ts->pages[0].id)
     release_index = (int)(ts->release_anchor_id - ts->pages[0].id);
   if (backlog_window_needs_pass(_anchor_index(ts), release_index))
     _release_pass_schedule(ts);
   _pages_request_next(ts);
}

/* Lets the pages whose widths did not come be asked for again, and the
 * pages that could not be mapped too if failed_too */
static void
_pages_retry_allow(TermTymux *ts, Eina_Bool failed_too)
{
   unsigned int i;

   for (i = 0; i < ts->pages_count; i++)
     {
        if (failed_too)
          ts->pages[i].failed = EINA_FALSE;
        ts->pages[i].map_asked = EINA_FALSE;
     }
}

/* Asks for the widths of the sealed pages that have none, are not mapped
 * and were not asked for already, one MAP_REQ at a time. */
static void
_pages_map_request(TermTymux *ts)
{
   TermSrvMsgBacklogMapReq req;
   int lo = -1, hi = -1, i;

   if (ts->map_pending || ts->sock_fd < 0)
     return;
   for (i = 0; i + 1 < (int)ts->pages_count; i++)
     {
        if (ts->pages[i].mapped || ts->pages[i].widths ||
            ts->pages[i].map_asked)
          continue;
        if (lo < 0)
          lo = i;
        hi = i;
     }
   if (lo < 0)
     return;
   req.first_page_id = ts->pages[lo].id;
   req.count = (uint32_t)(hi - lo + 1);
   if (termsrv_msg_send(ts->sock_fd, TSRV_MSG_BACKLOG_MAP_REQ,
                        &req, sizeof(req)) < 0)
     {
        ERR("termtymux: send MAP_REQ: %s", strerror(errno));
        return;
     }
   ts->map_pending = EINA_TRUE;
   for (i = lo; i <= hi; i++)
     ts->pages[i].map_asked = EINA_TRUE;
}

/* Drops the heads the daemon took back, the pages from id end on. The page
 * before is the head again: it is followed through its mapping, as its
 * entries may go down. Returns whether entries left the shadow pty's
 * backlog. */
static Eina_Bool
_pages_newest_drop(TermTymux *ts, uint64_t end)
{
   TermTymuxPage *head;
   Eina_Bool changed = EINA_FALSE;

   if (!ts->pages_count || ts->pages[ts->pages_count - 1].id < end)
     return EINA_FALSE;
   while (ts->pages_count && ts->pages[ts->pages_count - 1].id >= end)
     {
        changed |= ts->pages[ts->pages_count - 1].pushed > 0;
        _page_forget_newest(ts);
     }
   ts->pages_next_id = end;
   if (!ts->pages_count)
     return changed;
   head = &ts->pages[ts->pages_count - 1];
   if (!head->mapped)
     {
        free(head->widths);
        head->widths = NULL;
        head->num_widths = 0;
     }
   return changed;
}

/* The daemon holds the pages [first_id, first_id + count), the last one
 * being the head. Returns whether entries left the shadow pty's backlog. */
static Eina_Bool
_pages_range_set(TermTymux *ts, uint32_t first_id, uint32_t count)
{
   /* every page holds an entry at least: more pages than the ring holds
    * entries cannot all be shown */
   uint32_t pages_max = MAX(ts->shadow_pty->backsize, 1);
   uint32_t evicted = first_id;
   Eina_Bool changed = EINA_FALSE;
   uint32_t old_first = ts->pages_count ? ts->pages[0].id : 0;
   uint32_t old_count = ts->pages_count;

   if (count > pages_max)
     {
        first_id += count - pages_max;
        count = pages_max;
     }
   while (ts->pages_count && ts->pages[0].id < first_id)
     {
        changed |= ts->pages[0].pushed > 0;
        _page_forget_oldest(ts, ts->pages[0].id >= evicted);
     }
   changed |= _pages_newest_drop(ts, (uint64_t)first_id + count);
   /* an evicted or dropped page gets no reply */
   if (ts->page_pending && (ts->page_pending_id < first_id ||
                            ts->page_pending_id - first_id >= count))
     ts->page_pending = EINA_FALSE;
   if (ts->pages_next_id < first_id)
     ts->pages_next_id = first_id;
   while (ts->pages_next_id - first_id < count)
     {
        TermTymuxPage *page;

        if (ts->pages_count == ts->pages_cap)
          {
             unsigned int cap = ts->pages_cap ? ts->pages_cap * 2 : 16;
             TermTymuxPage *pages = realloc(ts->pages, cap * sizeof(*pages));

             if (!pages)
               break;
             ts->pages = pages;
             ts->pages_cap = cap;
          }
        page = &ts->pages[ts->pages_count++];
        memset(page, 0, sizeof(*page));
        page->id = ts->pages_next_id++;
     }
   /* a page that could not be mapped is not asked for at every NOTIFY */
   _pages_retry_allow(ts, (old_count != ts->pages_count) ||
                      (ts->pages_count && old_first != ts->pages[0].id));
   _pages_map_request(ts);
   _window_update(ts);
   return changed;
}

static void
_pages_clear(TermTymux *ts)
{
   if (ts->release_idler)
     {
        ecore_idler_del(ts->release_idler);
        ts->release_idler = NULL;
     }
   while (ts->pages_count)
     _page_forget_oldest(ts, EINA_FALSE);
   free(ts->pages);
   ts->pages = NULL;
   ts->pages_cap = 0;
}

#define PAGE_HEADER_SIZE_MAX (1u << 20)
#define PAGE_HEADER_ALIGN    4096u

/* Whether hdr, read from the first bytes of a memfd of file_size bytes, is
 * the header of backlog page id that the cells can be trusted to follow. */
static Eina_Bool
_page_header_valid(const TermSrvBacklogPage *hdr, uint32_t id,
                   uint64_t file_size)
{
   if (hdr->magic != TERMSRV_BACKLOG_MAGIC ||
       hdr->version != TERMSRV_BACKLOG_VERSION ||
       hdr->page_id != id)
     return EINA_FALSE;
   if (hdr->entries_per_page < TERMSRV_BACKLOG_ENTRIES_MIN ||
       hdr->entries_per_page > TERMSRV_BACKLOG_ENTRIES_MAX)
     return EINA_FALSE;
   if (hdr->header_size % PAGE_HEADER_ALIGN ||
       hdr->header_size > PAGE_HEADER_SIZE_MAX ||
       hdr->header_size < termsrv_backlog_header_size(hdr->entries_per_page,
                                                       PAGE_HEADER_ALIGN))
     return EINA_FALSE;
   return file_size == termsrv_backlog_page_size(hdr->header_size);
}

/* Maps the memfd of page id, NULL if it is not a backlog page. The
 * geometry of the page is returned in *header_size and *entries_per_page. */
static TermSrvBacklogPage *
_page_map(uint32_t id, int fd, uint32_t *header_size,
          uint32_t *entries_per_page)
{
   TermSrvBacklogPage *mapped, hdr;
   struct stat st;

   if (fstat(fd, &st) < 0 ||
       pread(fd, &hdr, sizeof(hdr), 0) != (ssize_t)sizeof(hdr) ||
       !_page_header_valid(&hdr, id, st.st_size))
     {
        ERR("termtymux: page %u is not a backlog page", id);
        return NULL;
     }
   mapped = mmap(NULL, st.st_size, PROT_READ, MAP_SHARED, fd, 0);
   if (mapped == MAP_FAILED)
     {
        ERR("termtymux: mmap page %u: %s", id, strerror(errno));
        return NULL;
     }
   *header_size = hdr.header_size;
   *entries_per_page = hdr.entries_per_page;
   return mapped;
}

static void
_page_received(TermTymux *ts, const void *payload, uint32_t size, int fd)
{
   TermSrvBacklogPage *mapped = NULL;
   TermTymuxPage *page;
   uint32_t id, header_size = 0, entries_per_page = 0;

   if (size != sizeof(TermSrvMsgBacklogPageId))
     {
        if (fd >= 0) close(fd);
        return;
     }
   id = ((const TermSrvMsgBacklogPageId *)payload)->page_id;
   if (ts->page_pending && ts->page_pending_id == id)
     ts->page_pending = EINA_FALSE;
   page = _page_find(ts, id);
   if (fd < 0)
     {
        /* the daemon could not export the page */
        if (page)
          page->failed = EINA_TRUE;
        _pages_request_next(ts);
        return;
     }
   if (page && page->mapped)
     {
        close(fd);
        _pages_request_next(ts);
        return;
     }
   if (page)
     mapped = _page_map(id, fd, &header_size, &entries_per_page);
   close(fd);
   /* the widths the daemon sent before may be more than this page holds */
   if (mapped && (page->pushed > entries_per_page ||
                  page->num_widths > entries_per_page))
     {
        ERR("termtymux: page %u holds %u entries, the map had more", id,
            entries_per_page);
        munmap(mapped, termsrv_backlog_page_size(header_size));
        mapped = NULL;
     }
   if (!mapped)
     {
        /* not asked again before the next NOTIFY or viewport move */
        if (page)
          page->failed = EINA_TRUE;
        _page_id_send(ts, TSRV_MSG_BACKLOG_PAGE_RELEASE, id);
        _pages_request_next(ts);
        return;
     }
   page->mapped = mapped;
   page->header_size = header_size;
   page->entries_per_page = entries_per_page;
   page->generation = atomic_load_explicit(&mapped->generation,
                                           memory_order_acquire);
   free(page->widths);
   page->widths = NULL;
   page->num_widths = 0;
   _page_entries_repoint(ts, page);
   termtymux_backlog_sync(ts);
   _pages_request_next(ts);
   if (!_page_kept(ts, page))
     _release_pass_schedule(ts);
   if (ts->shadow_pty->cb.change.func)
     ts->shadow_pty->cb.change.func(ts->shadow_pty->cb.change.data);
}

static void
_map_received(TermTymux *ts, const void *payload, uint32_t size)
{
   TermSrvMsgBacklogMapReq echo = { 0, 0 };
   uint32_t off = sizeof(echo), id, num, k;
   const uint32_t *widths;
   Eina_Bool stored = EINA_FALSE;
   unsigned int i;

   ts->map_pending = EINA_FALSE;
   if (size >= sizeof(echo))
     memcpy(&echo, payload, sizeof(echo));
   while (termsrv_backlog_map_page_next(payload, size, &off, &id, &num,
                                        &widths) > 0)
     {
        TermTymuxPage *page = _page_find(ts, id);

        /* the head is followed through its mapping */
        if (!page || page->mapped || page->widths || _page_is_head(ts, page))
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
    * request for the rest, as long as it brought something: pages it did
    * not cover otherwise wait for the next NOTIFY or viewport move. Pages
    * that sealed while it was on its way were never asked for. */
   if (stored)
     {
        for (i = 0; i < ts->pages_count; i++)
          {
             if (ts->pages[i].id - echo.first_page_id >= echo.count)
               ts->pages[i].map_asked = EINA_FALSE;
          }
     }
   _pages_map_request(ts);
   if (termtymux_backlog_sync(ts) && ts->shadow_pty->cb.change.func)
     ts->shadow_pty->cb.change.func(ts->shadow_pty->cb.change.data);
}

void
termtymux_viewport_set(TermTymux *ts, int scroll)
{
   Termpty *ty;
   uint32_t anchor_id;
   Eina_Bool scrolled = scroll > 0;

   EINA_SAFETY_ON_NULL_RETURN(ts);
   ty = ts->shadow_pty;
   if (!ts->pages_count)
     {
        ts->viewport_scrolled = scrolled;
        return;
     }
   anchor_id = ts->pages[ts->pages_count - 1].id;
   if (scrolled)
     {
        const TermTymuxPage *page;
        ssize_t w;
        uint32_t newer = 0;

        /* moves the beacon to the entry at the top of the viewport */
        termpty_cellrow_get(ty, -scroll, &w);
        for (page = ts->pages + ts->pages_count - 1; page > ts->pages; page--)
          {
             newer += page->pushed;
             if ((uint32_t)ty->backlog_beacon.backlog_y <= newer)
               break;
          }
        anchor_id = page->id;
     }
   if ((scrolled != ts->viewport_scrolled) || (anchor_id != ts->anchor_id))
     _pages_retry_allow(ts, EINA_TRUE);
   ts->viewport_scrolled = scrolled;
   ts->anchor_id = anchor_id;
   _window_update(ts);
}

/* ── wire protocol client ───────────────────────────────────────────── */

static Eina_Bool
_write_chunk_send(void *data, const char *buf, int len)
{
   TermTymux *ts = data;

   if (termsrv_msg_send(ts->sock_fd, TSRV_MSG_INPUT, buf, (uint32_t)len) < 0)
     return EINA_FALSE;
   return EINA_TRUE;
}

typedef enum
{
   TERMTYMUX_INPUT_FORWARD, /* write the bytes to the session */
   TERMTYMUX_INPUT_DROP,    /* another client hijacked the session */
   TERMTYMUX_INPUT_DETACH   /* the chord completed */
} TermTymuxInputAction;

/* The decision between forwarding, dropping and detaching, as a pure
 * function of whether the chord just completed and whether the session is
 * currently hijacked by another client (ts->paused), so it can be unit
 * tested without a socket or a Termpty. The chord always wins over a
 * pause: Ctrl+b d must detach a hijacked native terminal exactly as it
 * does tymux.c's proxy (_input_handle() there runs the same filter before
 * checking ->paused); only ordinary forwarded input is dropped while
 * paused. */
static TermTymuxInputAction
_input_action_get(Eina_Bool paused, Eina_Bool chord_done)
{
   if (chord_done) return TERMTYMUX_INPUT_DETACH;
   if (paused) return TERMTYMUX_INPUT_DROP;
   return TERMTYMUX_INPUT_FORWARD;
}

/* The core of _write_hook(), pure other than mutating *chord and appending
 * to out: decides what to forward for one termpty_write() of input/len and
 * whether the detach chord completed, independent of ts->paused
 * (_input_action_get() layers that on top) and of any socket or Termpty,
 * so it is directly unit testable. out is an Eina_Binbuf the caller resets
 * before the call.
 *
 * paste_active input is never run through termsrv_chord_filter(): a held
 * Ctrl+b was actually typed and still has to reach the application, but
 * nothing in a paste can complete "Ctrl+b d" (see termpty.h paste_active),
 * so it is flushed on its own, ahead of the paste, with
 * termsrv_chord_flush() instead - never left pending across it, and never
 * scanning the pasted bytes themselves. Returns EINA_TRUE (the chord
 * completed) only for non-paste input; paste never detaches. */
static Eina_Bool
_input_filter(TermSrvChord *chord, Eina_Bool paste_active,
             const char *input, int len, Eina_Binbuf *out)
{
   if (paste_active)
     {
        termsrv_chord_flush(chord, out);
        if (len > 0) eina_binbuf_append_length(out, (const unsigned char *)input,
                                               (size_t)len);
        return EINA_FALSE;
     }
   return termsrv_chord_filter(chord, input, len, out);
}

static Eina_Bool
_write_hook(void *data, Termpty *ty, const char *input, int len)
{
   TermTymux *ts = data;
   Eina_Bool chord_done;

   eina_binbuf_reset(ts->chord_out);

   /* ty->paste_active is set by termio.c around a paste or drop, the only
    * other source of a termpty_write() on this pty. */
   chord_done = _input_filter(&ts->chord, ty->paste_active, input, len,
                              ts->chord_out);

   switch (_input_action_get(ts->paused, chord_done))
     {
      case TERMTYMUX_INPUT_DETACH:
         /* Matches tymux.c's _detach(): whatever preceded the chord within
          * this same call is not forwarded either. The daemon drops this
          * client once it sees DETACH (termd_tymux.c
          * _client_msg_handle()) instead of answering, so the detach is
          * only complete once the socket closes: _cb_fd() then sees EOF
          * and fires cb.exited with end_reason left at its default,
          * TERMTYMUX_END_DETACHED. */
         if (termsrv_msg_send(ts->sock_fd, TSRV_MSG_DETACH, NULL, 0) < 0)
           {
              /* Same reasoning as the FORWARD case below: the non-blocking
               * send failed, so the stream is out of step. Hang up so the
               * fd handler sees EOF and fires cb.exited rather than leaving
               * the user stuck in a session with no way to detach. */
              WRN("termtymux: send DETACH: %s", strerror(errno));
              shutdown(ts->sock_fd, SHUT_RDWR);
           }
         break;
      case TERMTYMUX_INPUT_DROP:
         /* termio shows the pause overlay (cb_pause, wired in termio.c);
          * the frames the daemon still sends keep being shown underneath
          * it. */
         break;
      case TERMTYMUX_INPUT_FORWARD:
         if (!termtymux_input_chunks_send(
                (const char *)eina_binbuf_string_get(ts->chord_out),
                (int)eina_binbuf_length_get(ts->chord_out),
                _write_chunk_send, ts))
           {
              /* The socket is non-blocking and the send failed, possibly
               * after writing part of the message, so the stream is out of
               * step (see termsrv_msg_send()). Hang up instead of dropping
               * the input: the fd handler then reads the end of file and
               * fires cb.exited, and the terminal detaches. */
              WRN("termtymux: send INPUT: %s", strerror(errno));
              shutdown(ts->sock_fd, SHUT_RDWR);
           }
         break;
     }
   return EINA_TRUE;
}

/* Returns EINA_TRUE for TSRV_MSG_EXIT: the caller must stop reading (no
 * more messages are coming) and call _fire_exited(), which may free ts.
 * fd, the descriptor that came with the message or -1, is taken over. */
static Eina_Bool
_msg_handle(TermTymux *ts, int type, void *payload, uint32_t size, int fd)
{
   Termpty *ty = ts->shadow_pty;

   switch (type)
     {
      case TSRV_MSG_NOTIFY:
        {
           const TermSrvMsgNotify *notify = payload;
           TermSrvFrame frame;
           Eina_Bool changed = EINA_FALSE;

           if (size < offsetof(TermSrvMsgNotify, reserved))
             break;
           if (size >= sizeof(TermSrvMsgNotify))
             {
                changed = _pages_range_set(ts, notify->first_page_id,
                                           notify->page_count);
                changed |= termtymux_backlog_sync(ts);
             }
           if ((termtymux_frame_read(ts->shm, &frame, &ts->frame_cells,
                                     &ts->frame_cells_cap) == 0) &&
               termtymux_frame_apply(ty, &frame, ts->frame_cells))
             {
                termtymux_modes_apply(ty, notify);
                changed = EINA_TRUE;
             }
           if (changed && ty->cb.change.func)
             ty->cb.change.func(ty->cb.change.data);
        }
        break;
      case TSRV_MSG_TITLE:
        {
           const char *title = payload;
           uint32_t len = size;

           /* payload may not be nul-terminated within size bytes */
           if (len > 0 && title[len - 1] == '\0') len--;
           eina_stringshare_replace_length(&ty->prop.title, title, len);
           eina_stringshare_replace_length(&ty->prop.user_title, title, len);
           if (ty->cb.set_title.func)
             ty->cb.set_title.func(ty->cb.set_title.data);
        }
        break;
      case TSRV_MSG_BACKLOG_PAGE:
        _page_received(ts, payload, size, fd);
        fd = -1;
        break;
      case TSRV_MSG_BACKLOG_MAP:
        _map_received(ts, payload, size);
        break;
      case TSRV_MSG_BELL:
        if (ty->cb.bell.func) ty->cb.bell.func(ty->cb.bell.data);
        break;
      case TSRV_MSG_EXIT:
        ty->pid = -1;
        ts->end_reason = TERMTYMUX_END_EXITED;
        if (size == sizeof(TermSrvMsgExit))
          ty->exit_code = ((TermSrvMsgExit *)payload)->exit_code;
        if (fd >= 0) close(fd);
        return EINA_TRUE;
      case TSRV_MSG_PAUSE:
        ts->paused = EINA_TRUE;
        if (ts->cb_pause.func) ts->cb_pause.func(ts->cb_pause.data, EINA_TRUE);
        break;
      case TSRV_MSG_RESUME:
        ts->paused = EINA_FALSE;
        /* the client that took over may have left the session at another
         * size: give ours back, as the inline proxy does on RESUME */
        termtymux_resize(ts, ty->w, ty->h);
        if (ts->cb_pause.func) ts->cb_pause.func(ts->cb_pause.data, EINA_FALSE);
        break;
      default:
        break;
     }
   if (fd >= 0) close(fd);
   return EINA_FALSE;
}

/* Tears ts down as far as it can safely go before calling cb.exited.func():
 * that callback routes to termio's usual child-exit handling, which may
 * delete the termio object and so free ts and its shadow pty synchronously
 * (termtymux_free() also sends DETACH and frees ts->shadow_pty). Nothing
 * may touch ts or its shadow pty after this call returns. */
static void
_fire_exited(TermTymux *ts)
{
   Termpty *ty = ts->shadow_pty;
   void (*func) (void *data) = ty->cb.exited.func;
   void *cb_data = ty->cb.exited.data;

   if (ts->handler)
     {
        ecore_main_fd_handler_del(ts->handler);
        ts->handler = NULL;
     }
   /* nothing is sent to the daemon any more, page releases included */
   if (ts->release_idler)
     {
        ecore_idler_del(ts->release_idler);
        ts->release_idler = NULL;
     }
   if (ts->sock_fd >= 0)
     {
        close(ts->sock_fd);
        ts->sock_fd = -1;
     }
   if (func) func(cb_data);
}

static Eina_Bool
_cb_fd(void *data, Ecore_Fd_Handler *handler EINA_UNUSED)
{
   TermTymux *ts = data;
   void *payload;
   uint32_t size;
   int type, fd;

   if (termsrv_reader_fill(&ts->reader, ts->sock_fd) < 0)
     {
        ts->shadow_pty->pid = -1;
        _fire_exited(ts);
        return ECORE_CALLBACK_CANCEL;
     }
   while ((type = termsrv_reader_next_fd(&ts->reader, &payload, &size,
                                         &fd)) > 0)
     {
        Eina_Bool exited = _msg_handle(ts, type, payload, size, fd);

        free(payload);
        if (exited)
          {
             _fire_exited(ts);
             return ECORE_CALLBACK_CANCEL;
          }
     }
   if (type < 0 || ts->reader.eof)
     {
        ts->shadow_pty->pid = -1;
        _fire_exited(ts);
        return ECORE_CALLBACK_CANCEL;
     }
   return ECORE_CALLBACK_RENEW;
}

TermTymux *
termtymux_new(const char *name, int cols, int rows, Config *config,
             TermSrvAttachMode mode, Termpty **ty_out)
{
   TermTymux *ts;
   Termpty *ty;
   TermSrvMsgAttached attached;
   uint8_t mode_byte = mode;
   void *shm;
   int sock, shm_fd, flags;

   EINA_SAFETY_ON_NULL_RETURN_VAL(name, NULL);
   EINA_SAFETY_ON_NULL_RETURN_VAL(ty_out, NULL);
   *ty_out = NULL;

   sock = termsrv_connect(name);
   if (sock < 0)
     {
        if (termsrv_daemon_spawn(name) < 0)
          {
             ERR("termtymux: could not start tymuxd for '%s'", name);
             return NULL;
          }
        sock = termsrv_connect(name);
        if (sock < 0)
          {
             ERR("termtymux: could not connect to tymuxd for '%s'", name);
             return NULL;
          }
     }

   if (termsrv_msg_send(sock, TSRV_MSG_ATTACH, &mode_byte, 1) < 0)
     {
        ERR("termtymux: send ATTACH: %s", strerror(errno));
        close(sock);
        return NULL;
     }

   if (termsrv_recv_attached(sock, &shm_fd, &attached) < 0)
     {
        ERR("termtymux: no valid ATTACHED from tymuxd for '%s'", name);
        close(sock);
        return NULL;
     }

   shm = mmap(NULL, TERMSRV_SHM_TOTAL_SIZE, PROT_READ, MAP_SHARED, shm_fd, 0);
   close(shm_fd);
   if (shm == MAP_FAILED)
     {
        ERR("termtymux: mmap: %s", strerror(errno));
        close(sock);
        return NULL;
     }
   if (((TermSrvShmHeader *)shm)->magic != TERMSRV_SHM_MAGIC ||
       ((TermSrvShmHeader *)shm)->version != TERMSRV_SHM_VERSION)
     {
        ERR("termtymux: tymuxd for '%s' speaks another protocol version",
            name);
        munmap(shm, TERMSRV_SHM_TOTAL_SIZE);
        close(sock);
        return NULL;
     }

   ty = _shadow_pty_new(attached.cols ? (int)attached.cols : cols,
                        attached.rows ? (int)attached.rows : rows, config);
   if (!ty)
     {
        munmap(shm, TERMSRV_SHM_TOTAL_SIZE);
        close(sock);
        return NULL;
     }

   ts = calloc(1, sizeof(TermTymux));
   if (!ts)
     {
        termpty_free(ty);
        munmap(shm, TERMSRV_SHM_TOTAL_SIZE);
        close(sock);
        return NULL;
     }
   ts->chord_out = eina_binbuf_new();
   if (!ts->chord_out)
     {
        free(ts);
        termpty_free(ty);
        munmap(shm, TERMSRV_SHM_TOTAL_SIZE);
        close(sock);
        return NULL;
     }
   ts->sock_fd = sock;
   ts->shm = shm;
   ts->shadow_pty = ty;
   ts->shell_pid = (attached.shell_pid > 0) ? (pid_t)attached.shell_pid : -1;

   termpty_write_hook_set(ty, _write_hook, ts);

   flags = fcntl(sock, F_GETFL, 0);
   if (flags < 0 || fcntl(sock, F_SETFL, flags | O_NONBLOCK) < 0)
     WRN("termtymux: could not set O_NONBLOCK: %s", strerror(errno));

   ts->handler = ecore_main_fd_handler_add(sock, ECORE_FD_READ | ECORE_FD_ERROR,
                                           _cb_fd, ts, NULL, NULL);
   if (!ts->handler)
     {
        eina_binbuf_free(ts->chord_out);
        free(ts);
        termpty_free(ty);
        munmap(shm, TERMSRV_SHM_TOTAL_SIZE);
        close(sock);
        return NULL;
     }

   ts->name = eina_stringshare_add(name);
   _pages_range_set(ts, attached.first_page_id, attached.page_count);

   *ty_out = ty;
   return ts;
}

void
termtymux_free(TermTymux *ts)
{
   if (!ts) return;

   if (ts->handler)
     {
        ecore_main_fd_handler_del(ts->handler);
        ts->handler = NULL;
     }
   if (ts->sock_fd >= 0)
     {
        termsrv_msg_send(ts->sock_fd, TSRV_MSG_DETACH, NULL, 0);
        close(ts->sock_fd);
     }
   if (ts->shm) munmap(ts->shm, TERMSRV_SHM_TOTAL_SIZE);
   _pages_clear(ts);
   termsrv_reader_clear(&ts->reader);
   free(ts->frame_cells);
   eina_binbuf_free(ts->chord_out);
   eina_stringshare_del(ts->name);
   if (ts->shadow_pty) termpty_free(ts->shadow_pty);
   free(ts);
}

pid_t
termtymux_shell_pid_get(const TermTymux *ts)
{
   if (!ts) return -1;
   return ts->shell_pid;
}

Eina_Bool
termtymux_paused_get(const TermTymux *ts)
{
   if (!ts) return EINA_FALSE;
   return ts->paused;
}

TermTymuxEndReason
termtymux_end_reason_get(const TermTymux *ts)
{
   if (!ts) return TERMTYMUX_END_DETACHED;
   return ts->end_reason;
}

const char *
termtymux_name_get(const TermTymux *ts)
{
   if (!ts) return NULL;
   return ts->name;
}

Eina_Stringshare *
termtymux_title_compose(const char *tymux_name, const char *title)
{
   if (!tymux_name || !*tymux_name) return NULL;

   if (title && *title)
     return eina_stringshare_printf("[%s] %s", tymux_name, title);
   return eina_stringshare_printf("[%s]", tymux_name);
}

/* arg is everything after "at" in ty->cur_cmd, which is also where the
 * pre-existing 'at[on/true/yes/off/false/no]' temporary-alpha command
 * (win.c _cb_command(), values "on"/"true"/"yes"/"off"/"false"/"no")
 * lives: none of those values contain ';', so requiring one right after
 * the optional 'n'/'s'/'r' variant letters is what tells the two apart. Do
 * not relax this without checking that set of alpha values first. */
Eina_Bool
termtymux_attach_escape_parse(const char *arg, const char **name,
                              TermSrvAttachMode *mode, Eina_Bool *new_tab)
{
   TermSrvAttachMode m = TSRV_ATTACH_HIJACK;
   Eina_Bool nt = EINA_FALSE;

   EINA_SAFETY_ON_NULL_RETURN_VAL(arg, EINA_FALSE);
   EINA_SAFETY_ON_NULL_RETURN_VAL(name, EINA_FALSE);
   EINA_SAFETY_ON_NULL_RETURN_VAL(mode, EINA_FALSE);
   EINA_SAFETY_ON_NULL_RETURN_VAL(new_tab, EINA_FALSE);

   if (*arg == 'n') { nt = EINA_TRUE; arg++; }

   if (*arg == 's') { m = TSRV_ATTACH_SHARED; arg++; }
   else if (*arg == 'r') { m = TSRV_ATTACH_READONLY; arg++; }

   if (*arg != ';') return EINA_FALSE;
   arg++;
   if (termsrv_name_check(arg) < 0) return EINA_FALSE;

   *name = arg;
   *mode = m;
   *new_tab = nt;
   return EINA_TRUE;
}

void
termtymux_resize(TermTymux *ts, int cols, int rows)
{
   TermSrvMsgResize resize;

   EINA_SAFETY_ON_NULL_RETURN(ts);
   if (ts->sock_fd < 0) return;

   resize.cols = (uint32_t)cols;
   resize.rows = (uint32_t)rows;
   if (termsrv_msg_send(ts->sock_fd, TSRV_MSG_RESIZE,
                        &resize, sizeof(resize)) < 0)
     {
        /* same as in the write hook: the failed send may have written part
         * of the message, so hang up rather than leave the stream out of
         * step */
        ERR("termtymux: send RESIZE: %s", strerror(errno));
        shutdown(ts->sock_fd, SHUT_RDWR);
     }
}

#if defined(BINARY_TYTEST)

#include <assert.h>

static Termpty *
_tt_test_pty_new(int w, int h)
{
   return _shadow_pty_new(w, h, NULL);
}

/* Test: _input_action_get() detaches whenever the chord completed,
 * regardless of ->paused, and only drops ordinary input while paused. */
int
tytest_termtymux_input_action_get(void)
{
   assert(_input_action_get(EINA_FALSE, EINA_FALSE) == TERMTYMUX_INPUT_FORWARD);
   assert(_input_action_get(EINA_TRUE, EINA_FALSE) == TERMTYMUX_INPUT_DROP);
   assert(_input_action_get(EINA_FALSE, EINA_TRUE) == TERMTYMUX_INPUT_DETACH);
   assert(_input_action_get(EINA_TRUE, EINA_TRUE) == TERMTYMUX_INPUT_DETACH);

   return 0;
}

/* Longer than any single key press, so the test covers writes of any
 * length rather than only typed keys. */
#define _CHORD_TEST_LONG_MAX 64

/* Test: _input_filter() resolves a Ctrl+b held from an earlier call
 * whatever comes next: a long typed write, which it precedes or completes
 * the chord with, or a paste, ahead of which it is forwarded. It is never
 * lost nor left pending. */
int
tytest_termtymux_input_filter_long(void)
{
   TermSrvChord chord;
   Eina_Binbuf *out = eina_binbuf_new();
   char big_in[_CHORD_TEST_LONG_MAX + 20];
   int i;

   assert(out);
   for (i = 0; i < (int)sizeof(big_in); i++) big_in[i] = 'a' + (i % 26);

   /* pending Ctrl+b, then a long typed write not starting with 'd': the
    * held byte is released ahead of the whole write, state cleared */
   memset(&chord, 0, sizeof(chord));
   eina_binbuf_reset(out);
   assert(_input_filter(&chord, EINA_FALSE, "\x02", 1, out) == EINA_FALSE);
   assert(eina_binbuf_length_get(out) == 0 && chord.prefix_pending);
   assert(_input_filter(&chord, EINA_FALSE, big_in, (int)sizeof(big_in),
                        out) == EINA_FALSE);
   assert(eina_binbuf_length_get(out) == (size_t)sizeof(big_in) + 1);
   assert(((const unsigned char *)eina_binbuf_string_get(out))[0] ==
          TERMSRV_CHORD_PREFIX);
   assert(!memcmp((const char *)eina_binbuf_string_get(out) + 1,
                  big_in, sizeof(big_in)));
   assert(!chord.prefix_pending);

   /* pending Ctrl+b, then a long typed write starting with 'd': detaches,
    * consistent with a short write doing the same */
   memset(&chord, 0, sizeof(chord));
   eina_binbuf_reset(out);
   assert(_input_filter(&chord, EINA_FALSE, "\x02", 1, out) == EINA_FALSE);
   assert(eina_binbuf_length_get(out) == 0 && chord.prefix_pending);
   big_in[0] = 'd';
   eina_binbuf_reset(out);
   assert(_input_filter(&chord, EINA_FALSE, big_in, (int)sizeof(big_in),
                        out) == EINA_TRUE);
   assert(eina_binbuf_length_get(out) == 0);
   assert(!chord.prefix_pending);

   /* pending Ctrl+b, then a paste: the held byte is forwarded ahead of the
    * paste (never scanned as part of it), state cleared, so a later 'd'
    * does not spuriously detach */
   memset(&chord, 0, sizeof(chord));
   eina_binbuf_reset(out);
   assert(_input_filter(&chord, EINA_FALSE, "\x02", 1, out) == EINA_FALSE);
   assert(eina_binbuf_length_get(out) == 0 && chord.prefix_pending);
   big_in[0] = 'a';
   assert(_input_filter(&chord, EINA_TRUE, big_in, (int)sizeof(big_in),
                        out) == EINA_FALSE);
   assert(eina_binbuf_length_get(out) == (size_t)sizeof(big_in) + 1);
   assert(((const unsigned char *)eina_binbuf_string_get(out))[0] ==
          TERMSRV_CHORD_PREFIX);
   assert(!memcmp((const char *)eina_binbuf_string_get(out) + 1,
                  big_in, sizeof(big_in)));
   assert(!chord.prefix_pending);
   eina_binbuf_reset(out);
   assert(_input_filter(&chord, EINA_FALSE, "d", 1, out) == EINA_FALSE);
   assert(eina_binbuf_length_get(out) == 1 &&
          ((const char *)eina_binbuf_string_get(out))[0] == 'd');

   eina_binbuf_free(out);
   return 0;
}

/* Test: termtymux_frame_apply() copies cells and cursor for a frame with
 * the same size as the shadow pty. */
int
tytest_termtymux_frame_apply_same_size(void)
{
   Termpty *ty = _tt_test_pty_new(4, 2);
   TermSrvCell cells[8];
   TermSrvFrame frame = { .cols = 4, .rows = 2,
                          .cursor_x = 2, .cursor_y = 1,
                          .cursor_visible = 1 };
   int i;

   assert(ty);
   memset(cells, 0, sizeof(cells));
   for (i = 0; i < 8; i++) cells[i].codepoint = 'a' + i;

   assert(termtymux_frame_apply(ty, &frame, cells));
   assert(ty->w == 4 && ty->h == 2);
   for (i = 0; i < 8; i++)
     assert(ty->screen[i].codepoint == (Eina_Unicode)('a' + i));
   assert(ty->cursor_state.cx == 2 && ty->cursor_state.cy == 1);
   assert(ty->termstate.hide_cursor == 0);
   assert(ty->circular_offset == 0);

   termpty_free(ty);
   return 0;
}

/* Test: a frame with different dimensions resizes the shadow pty's
 * buffers, and a hidden cursor sets hide_cursor. */
int
tytest_termtymux_frame_apply_resize(void)
{
   Termpty *ty = _tt_test_pty_new(4, 2);
   TermSrvCell cells[6];
   TermSrvFrame frame = { .cols = 3, .rows = 2, .cursor_visible = 0 };

   assert(ty);
   memset(cells, 0, sizeof(cells));
   cells[0].codepoint = 'Z';

   assert(termtymux_frame_apply(ty, &frame, cells));
   assert(ty->w == 3 && ty->h == 2);
   assert(ty->screen[0].codepoint == 'Z');
   assert(ty->termstate.hide_cursor == 1);

   termpty_free(ty);
   return 0;
}

/* Test: a shrink keeps the buffers, and growing back keeps the cells of
 * every frame. */
int
tytest_termtymux_frame_apply_shrink_grow(void)
{
   Termpty *ty = _tt_test_pty_new(4, 4);
   TermSrvCell cells[16];
   TermSrvFrame small = { .cols = 2, .rows = 2, .cursor_visible = 1 };
   TermSrvFrame big = { .cols = 4, .rows = 4, .cursor_visible = 1 };
   Termcell *screen, *screen2;
   int i;

   assert(ty);
   memset(cells, 0, sizeof(cells));
   for (i = 0; i < 16; i++) cells[i].codepoint = 'a' + i;

   screen = ty->screen;
   screen2 = ty->screen2;
   assert(termtymux_frame_apply(ty, &small, cells));
   assert(ty->w == 2 && ty->h == 2);
   assert(ty->screen == screen && ty->screen2 == screen2);
   for (i = 0; i < 4; i++)
     assert(ty->screen[i].codepoint == (Eina_Unicode)('a' + i));

   assert(termtymux_frame_apply(ty, &big, cells));
   assert(ty->w == 4 && ty->h == 4);
   for (i = 0; i < 16; i++)
     assert(ty->screen[i].codepoint == (Eina_Unicode)('a' + i));

   termpty_free(ty);
   return 0;
}

/* Test: termtymux_frame_read() grows the buffer to the frame, starting from
 * none, and keeps it when the frame fits. */
int
tytest_termtymux_frame_read_grow(void)
{
   TermSrvShmHeader *shm = calloc(1, TERMSRV_SHM_TOTAL_SIZE);
   TermSrvCell *cells = NULL;
   size_t capacity = 0;
   TermSrvFrame frame;

   assert(shm);
   termsrv_shm_write_begin(shm);
   shm->cols = 3;
   shm->rows = 2;
   TERMSRV_SHM_CELLS(shm)[5].codepoint = 'a';
   termsrv_shm_write_end(shm);

   assert(termtymux_frame_read(shm, &frame, &cells, &capacity) == 0);
   assert(capacity == 6 && cells);
   assert(cells[5].codepoint == 'a');

   termsrv_shm_write_begin(shm);
   shm->cols = 2;
   shm->rows = 2;
   TERMSRV_SHM_CELLS(shm)[3].codepoint = 'b';
   termsrv_shm_write_end(shm);
   assert(termtymux_frame_read(shm, &frame, &cells, &capacity) == 0);
   assert(capacity == 6 && cells[3].codepoint == 'b');

   termsrv_shm_write_begin(shm);
   shm->cols = TERMSRV_MAX_COLS;
   shm->rows = TERMSRV_MAX_ROWS;
   TERMSRV_SHM_CELLS(shm)[TERMSRV_MAX_COLS * TERMSRV_MAX_ROWS - 1].codepoint
      = 'c';
   termsrv_shm_write_end(shm);
   assert(termtymux_frame_read(shm, &frame, &cells, &capacity) == 0);
   assert(capacity == (size_t)TERMSRV_MAX_COLS * TERMSRV_MAX_ROWS);
   assert(cells[capacity - 1].codepoint == 'c');

   termsrv_shm_write_begin(shm);
   shm->cols = 0;
   termsrv_shm_write_end(shm);
   assert(termtymux_frame_read(shm, &frame, &cells, &capacity) < 0);

   free(cells);
   free(shm);
   return 0;
}

/* Test: invalid dimensions are rejected without touching ty. */
int
tytest_termtymux_frame_apply_invalid(void)
{
   Termpty *ty = _tt_test_pty_new(4, 2);
   TermSrvCell cells[8];
   TermSrvFrame frame_zero = { .cols = 0, .rows = 2 };
   TermSrvFrame frame_huge = { .cols = TERMSRV_MAX_COLS + 1, .rows = 2 };

   assert(ty);
   memset(cells, 0, sizeof(cells));

   assert(!termtymux_frame_apply(ty, &frame_zero, cells));
   assert(ty->w == 4 && ty->h == 2);
   assert(!termtymux_frame_apply(ty, &frame_huge, cells));
   assert(ty->w == 4 && ty->h == 2);
   /* NULL arguments are intentionally not exercised here: they hit
    * EINA_SAFETY_ON_NULL_RETURN_VAL(), whose logging needs eina_init(),
    * which `tytest <name>` (as opposed to `tytest all`) does not call. */

   termpty_free(ty);
   return 0;
}

/* Test: termtymux_modes_apply() mirrors every mode NOTIFY carries. */
int
tytest_termtymux_modes_apply(void)
{
   Termpty *ty = _tt_test_pty_new(4, 2);
   TermSrvMsgNotify notify = { .appcursor = 1, .appkeypad = 1,
                               .mouse_mode = MOUSE_NORMAL_ALL_MOVE,
                               .mouse_ext = MOUSE_EXT_SGR,
                               .bracketed_paste = 1, .focus_reporting = 1 };

   assert(ty);
   termtymux_modes_apply(ty, &notify);
   assert(ty->termstate.appcursor == 1);
   assert(ty->termstate.alt_kp == 1);
   assert(ty->mouse_mode == MOUSE_NORMAL_ALL_MOVE);
   assert(ty->mouse_ext == MOUSE_EXT_SGR);
   assert(ty->bracketed_paste == 1);
   assert(ty->focus_reporting == 1);

   memset(&notify, 0, sizeof(notify));
   termtymux_modes_apply(ty, &notify);
   assert(ty->termstate.appcursor == 0);
   assert(ty->bracketed_paste == 0);

   termpty_free(ty);
   return 0;
}

struct _tt_chunk_record
{
   int   count;
   int   lens[8];
   char  bytes[TERMSRV_MAX_MSG_PAYLOAD * 3];
   int   total;
   Eina_Bool refuse_after_first;
};

static Eina_Bool
_tt_chunk_cb(void *data, const char *buf, int len)
{
   struct _tt_chunk_record *rec = data;

   if (rec->refuse_after_first && rec->count >= 1)
     return EINA_FALSE;
   rec->lens[rec->count++] = len;
   memcpy(rec->bytes + rec->total, buf, len);
   rec->total += len;
   return EINA_TRUE;
}

/* Test: input at or under TERMSRV_MAX_MSG_PAYLOAD is sent as one chunk;
 * larger input is split into TERMSRV_MAX_MSG_PAYLOAD-sized pieces, in
 * order, with nothing dropped or duplicated. */
int
tytest_termtymux_input_chunks_send(void)
{
   struct _tt_chunk_record rec;
   char *big;
   int big_len = TERMSRV_MAX_MSG_PAYLOAD + 10;
   int i;

   memset(&rec, 0, sizeof(rec));
   assert(termtymux_input_chunks_send("hi", 2, _tt_chunk_cb, &rec));
   assert(rec.count == 1 && rec.lens[0] == 2);
   assert(!memcmp(rec.bytes, "hi", 2));

   memset(&rec, 0, sizeof(rec));
   assert(termtymux_input_chunks_send("", 0, _tt_chunk_cb, &rec));
   assert(rec.count == 0);

   big = malloc(big_len);
   assert(big);
   for (i = 0; i < big_len; i++) big[i] = (char)(i & 0x7f);

   memset(&rec, 0, sizeof(rec));
   assert(termtymux_input_chunks_send(big, big_len, _tt_chunk_cb, &rec));
   assert(rec.count == 2);
   assert(rec.lens[0] == TERMSRV_MAX_MSG_PAYLOAD);
   assert(rec.lens[1] == 10);
   assert(rec.total == big_len);
   assert(!memcmp(rec.bytes, big, big_len));

   memset(&rec, 0, sizeof(rec));
   rec.refuse_after_first = EINA_TRUE;
   assert(!termtymux_input_chunks_send(big, big_len, _tt_chunk_cb, &rec));
   assert(rec.count == 1);

   free(big);
   return 0;
}

/* Test: the "at"/"ats"/"atr" hand-off escape argument, and its "atn"/
 * "atns"/"atnr" new-tab variants, parse to the right name, mode and
 * new_tab flag, and malformed or invalid variants are rejected. */
int
tytest_termtymux_attach_escape_parse(void)
{
   const char *name;
   TermSrvAttachMode mode;
   Eina_Bool new_tab;

   assert(termtymux_attach_escape_parse(";work", &name, &mode, &new_tab));
   assert(!strcmp(name, "work"));
   assert(mode == TSRV_ATTACH_HIJACK);
   assert(!new_tab);

   assert(termtymux_attach_escape_parse("s;work", &name, &mode, &new_tab));
   assert(!strcmp(name, "work"));
   assert(mode == TSRV_ATTACH_SHARED);
   assert(!new_tab);

   assert(termtymux_attach_escape_parse("r;work", &name, &mode, &new_tab));
   assert(!strcmp(name, "work"));
   assert(mode == TSRV_ATTACH_READONLY);
   assert(!new_tab);

   /* new-tab variants */
   assert(termtymux_attach_escape_parse("n;work", &name, &mode, &new_tab));
   assert(!strcmp(name, "work"));
   assert(mode == TSRV_ATTACH_HIJACK);
   assert(new_tab);

   assert(termtymux_attach_escape_parse("ns;work", &name, &mode, &new_tab));
   assert(!strcmp(name, "work"));
   assert(mode == TSRV_ATTACH_SHARED);
   assert(new_tab);

   assert(termtymux_attach_escape_parse("nr;work", &name, &mode, &new_tab));
   assert(!strcmp(name, "work"));
   assert(mode == TSRV_ATTACH_READONLY);
   assert(new_tab);

   /* missing ';' */
   assert(!termtymux_attach_escape_parse("work", &name, &mode, &new_tab));
   assert(!termtymux_attach_escape_parse("nwork", &name, &mode, &new_tab));
   /* empty name */
   assert(!termtymux_attach_escape_parse(";", &name, &mode, &new_tab));
   assert(!termtymux_attach_escape_parse("n;", &name, &mode, &new_tab));
   /* unknown variant letter */
   assert(!termtymux_attach_escape_parse("x;work", &name, &mode, &new_tab));
   assert(!termtymux_attach_escape_parse("nx;work", &name, &mode, &new_tab));
   /* invalid name (path traversal) */
   assert(!termtymux_attach_escape_parse(";../x", &name, &mode, &new_tab));
   assert(!termtymux_attach_escape_parse("n;../x", &name, &mode, &new_tab));

   /* the pre-existing 'at[on/true/yes/off/false/no]' alpha command (see
    * win.c _cb_command()) must never be taken for a hand-off: none of its
    * values contain ';' */
   assert(!termtymux_attach_escape_parse("on", &name, &mode, &new_tab));
   assert(!termtymux_attach_escape_parse("true", &name, &mode, &new_tab));
   assert(!termtymux_attach_escape_parse("yes", &name, &mode, &new_tab));
   assert(!termtymux_attach_escape_parse("off", &name, &mode, &new_tab));
   assert(!termtymux_attach_escape_parse("false", &name, &mode, &new_tab));
   assert(!termtymux_attach_escape_parse("no", &name, &mode, &new_tab));
   /* a bare numeric alpha value, e.g. from a future extension */
   assert(!termtymux_attach_escape_parse("128", &name, &mode, &new_tab));

   return 0;
}

#define _TT_ENTRIES_PER_PAGE 128u

/* Gives page the mapping that _tt_page_new() made. */
static void
_tt_page_attach(TermTymuxPage *page, TermSrvBacklogPage *mapped)
{
   page->mapped = mapped;
   page->header_size = mapped->header_size;
   page->entries_per_page = mapped->entries_per_page;
}

/* A page image as the daemon would publish it, n entries of widths[] cells,
 * entry k starting with the codepoint first + k. Anonymous memory rather
 * than heap, as the client unmaps a page it drops. */
static TermSrvBacklogPage *
_tt_page_sized_new(uint32_t id, uint32_t n, const uint32_t *widths,
                   Eina_Unicode first, uint32_t entries_per_page)
{
   TermSrvBacklogPage *page;
   Termcell *cells;
   uint32_t k, off = 0;
   uint32_t header_size = termsrv_backlog_header_size(entries_per_page, 4096);

   page = mmap(NULL, termsrv_backlog_page_size(header_size),
               PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
   assert(page != MAP_FAILED);
   cells = (Termcell *)((char *)page + header_size);
   page->magic = TERMSRV_BACKLOG_MAGIC;
   page->version = TERMSRV_BACKLOG_VERSION;
   page->page_id = id;
   page->header_size = header_size;
   page->entries_per_page = entries_per_page;
   for (k = 0; k < n; k++)
     {
        termsrv_backlog_entry_off(page)[k] = off;
        if (widths[k] > 0)
          cells[off].codepoint = first + k;
        atomic_store(&termsrv_backlog_entry_w(page, entries_per_page)[k],
                      widths[k]);
        off += widths[k];
     }
   atomic_store(&page->num_entries, n);
   return page;
}

static TermSrvBacklogPage *
_tt_page_new(uint32_t id, uint32_t n, const uint32_t *widths,
             Eina_Unicode first)
{
   return _tt_page_sized_new(id, n, widths, first, _TT_ENTRIES_PER_PAGE);
}

static void
_tt_tymux_init(TermTymux *ts, Termpty *ty, size_t backsize)
{
   memset(ts, 0, sizeof(*ts));
   ts->sock_fd = -1;
   ts->shadow_pty = ty;
   termpty_backlog_size_set(ty, backsize);
}

/* ts talks to *peer, a socket the test reads what ts sends from */
static void
_tt_tymux_connect(TermTymux *ts, int *peer)
{
   int sv[2];

   assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) == 0);
   assert(fcntl(sv[1], F_SETFL, O_NONBLOCK) == 0);
   ts->sock_fd = sv[0];
   *peer = sv[1];
}

/* How many messages of type ts sent since the last call, the payload of the
 * last one copied to last (of size bytes) if not NULL. */
static int
_tt_sent(int peer, int type, void *last, size_t size)
{
   TermSrvReader reader = { 0 };
   void *payload;
   uint32_t got;
   int t, n = 0;

   assert(termsrv_reader_fill(&reader, peer) == 0 || reader.eof);
   while ((t = termsrv_reader_next(&reader, &payload, &got)) > 0)
     {
        if (t == type)
          {
             n++;
             if (last)
               {
                  assert(got == size);
                  memcpy(last, payload, size);
               }
          }
        free(payload);
     }
   termsrv_reader_clear(&reader);
   return n;
}

static void
_tt_tymux_disconnect(TermTymux *ts, int peer)
{
   close(ts->sock_fd);
   ts->sock_fd = -1;
   close(peer);
}

/* Test: termtymux_backlog_sync() pushes the entries of the pages whose
 * widths are known, in page order, follows the newest entry as it grows,
 * and the entries of an evicted page leave with it. */
int
tytest_termtymux_backlog_sync(void)
{
   const uint32_t first_w[] = { 5, 5, 5 }, head_w[] = { 3 };
   _Atomic uint32_t sealed_w[] = { 10, 0 };
   TermSrvMsgBacklogMapReq echo = { 1, 1 };
   unsigned char map[256];
   uint32_t off = sizeof(echo);
   Termpty *ty = _tt_test_pty_new(10, 2);
   TermTymux ts;

   assert(ty);
   _tt_tymux_init(&ts, ty, 32);

   _pages_range_set(&ts, 0, 1);
   _tt_page_attach(&ts.pages[0], _tt_page_new(0, 3, first_w, 'a'));
   assert(termtymux_backlog_sync(&ts));
   assert(termpty_backlog_length(ty) == 3);
   assert(BACKLOG_ROW_GET(ty, 1)->cells[0].codepoint == 'c');
   assert(BACKLOG_ROW_GET(ty, 3)->cells[0].codepoint == 'a');
   assert(!termtymux_backlog_sync(&ts));

   /* the newest entry grows from 5 to 25 cells, 3 rows of 10 */
   atomic_store(&termsrv_backlog_entry_w(ts.pages[0].mapped,
                                         _TT_ENTRIES_PER_PAGE)[2], 25);
   assert(termtymux_backlog_sync(&ts));
   assert(termpty_backlog_length(ty) == 5);
   assert(BACKLOG_ROW_GET(ty, 1)->w == 25);

   /* page 1 sealed before it was mapped, page 2 is the new head: nothing
    * of the head goes in before the widths of page 1 are known */
   _pages_range_set(&ts, 0, 3);
   _tt_page_attach(&ts.pages[2], _tt_page_new(2, 1, head_w, 'z'));
   assert(!termtymux_backlog_sync(&ts));
   assert(termpty_backlog_length(ty) == 5);

   memcpy(map, &echo, sizeof(echo));
   assert(termsrv_backlog_map_page_append(map, sizeof(map), &off, 1, 2,
                                          sealed_w) == 0);
   _map_received(&ts, map, off);
   assert(ts.pushed_total == 3 + 2 + 1);
   assert(termpty_backlog_length(ty) == 5 + 1 + 1 + 1);
   assert(BACKLOG_ROW_GET(ty, 1)->cells[0].codepoint == 'z');
   assert(BACKLOG_ROW_GET(ty, 2)->w == 0);
   assert(BACKLOG_ROW_GET(ty, 3)->w == 10);
   /* page 1 is not mapped: it reads as blank */
   assert(BACKLOG_ROW_GET(ty, 3)->cells[9].codepoint == 0);
   assert(BACKLOG_ROW_GET(ty, 4)->cells[0].codepoint == 'c');
   assert(BACKLOG_ROW_GET(ty, 6)->cells[0].codepoint == 'a');

   /* page 0 is evicted */
   _pages_range_set(&ts, 1, 2);
   assert(ts.pages_count == 2);
   assert(ts.pushed_total == 3);
   assert(termpty_backlog_length(ty) == 3);
   assert(BACKLOG_ROW_GET(ty, 1)->cells[0].codepoint == 'z');
   assert(BACKLOG_ROW_GET(ty, 4)->cells == NULL);

   _pages_clear(&ts);
   termpty_free(ty);
   return 0;
}

/* Test: when the daemon's pages hold more entries than the ring, before
 * the eviction reaches us, the oldest page is dropped to make room. */
int
tytest_termtymux_backlog_ring_full(void)
{
   const uint32_t w[] = { 1, 1, 1 };
   Termpty *ty = _tt_test_pty_new(10, 2);
   TermTymux ts;

   assert(ty);
   /* 5 entries fit */
   _tt_tymux_init(&ts, ty, 6);
   _pages_range_set(&ts, 7, 2);
   _tt_page_attach(&ts.pages[0], _tt_page_new(7, 3, w, 'a'));
   _tt_page_attach(&ts.pages[1], _tt_page_new(8, 3, w, 'd'));
   assert(termtymux_backlog_sync(&ts));
   assert(ts.pages_count == 1);
   assert(ts.pages[0].id == 8);
   assert(ts.pushed_total == 3);
   assert(termpty_backlog_length(ty) == 3);
   assert(BACKLOG_ROW_GET(ty, 1)->cells[0].codepoint == 'f');
   assert(BACKLOG_ROW_GET(ty, 3)->cells[0].codepoint == 'd');

   /* and the next page pushes page 8 out in turn */
   _pages_range_set(&ts, 8, 2);
   _tt_page_attach(&ts.pages[1], _tt_page_new(9, 3, w, 'g'));
   assert(termtymux_backlog_sync(&ts));
   assert(ts.pages[0].id == 9);
   assert(ts.pages[0].pushed == 3);

   _pages_clear(&ts);
   termpty_free(ty);
   return 0;
}

/* Test: a shadow pty's backlog keeps its size and its entries: resizing
 * the screen neither pulls the newest entry back nor saves rows into it. */
int
tytest_termtymux_backlog_external_only(void)
{
   static Termcell cells[4];
   Termpty *ty = _tt_test_pty_new(4, 2);
   int x, y;

   assert(ty);
   assert(ty->backlog_external_only);
   termpty_backlog_size_set(ty, 8);
   termpty_backlog_size_set(ty, 100);
   assert(ty->backsize == 8);

   for (x = 0; x < 4; x++)
     cells[x].codepoint = 'a' + x;
   /* continued on the screen */
   cells[3].att.autowrapped = 1;
   termpty_backlog_external_push(ty, cells, 4);
   for (y = 0; y < 2; y++)
     for (x = 0; x < 4; x++)
       TERMPTY_SCREEN(ty, x, y).codepoint = 'x';
   ty->cursor_state.cy = 1;

   termpty_resize(ty, 3, 1);
   assert(BACKLOG_ROW_GET(ty, 1)->cells == cells);
   assert(BACKLOG_ROW_GET(ty, 1)->w == 4);
   assert(BACKLOG_ROW_GET(ty, 2)->cells == NULL);

   termpty_free(ty);
   return 0;
}

/* Test: when the non-blocking socket cannot take an INPUT message, the
 * write hook shuts the socket down instead of dropping the input. A failed
 * send may have written part of the message, so the stream is out of step
 * (see termsrv_msg_send()); hanging up lets the fd handler read the end of
 * file and fire cb.exited, so the terminal detaches instead of silently
 * losing keystrokes. */
int
tytest_termtymux_write_hook_shutdown(void)
{
   TermTymux *ts;
   Termpty *ty;
   int sv[2];
   char buf[65536], rbuf[4096];
   ssize_t n;

   assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
   ty = _tt_test_pty_new(80, 24);
   assert(ty);
   ts = calloc(1, sizeof(*ts));
   assert(ts);
   ts->sock_fd = sv[0];
   ts->shadow_pty = ty;
   ts->chord_out = eina_binbuf_new();
   assert(ts->chord_out);
   termpty_write_hook_set(ty, _write_hook, ts);

   /* fill the socket buffer so the next send fails with EAGAIN */
   assert(fcntl(sv[0], F_SETFL, O_NONBLOCK) == 0);
   do
     n = send(sv[0], buf, sizeof(buf), MSG_NOSIGNAL);
   while (n > 0);
   assert(n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK));

   termpty_write(ty, "x", 1);
   /* the input was consumed by the hook, not queued for a pty fd */
   assert(ty->write_buffer.len == 0);

   /* the hook shut the socket down: the peer reads what was buffered,
    * then end of file */
   assert(fcntl(sv[1], F_SETFL, O_NONBLOCK) == 0);
   do
     n = recv(sv[1], rbuf, sizeof(rbuf), 0);
   while (n > 0);
   assert(n == 0);

   close(sv[1]);
   termsrv_reader_clear(&ts->reader);
   eina_binbuf_free(ts->chord_out);
   termpty_free(ty);
   free(ts);
   return 0;
}

/* Test: on RESUME the client tells the session its size again, so a
 * hijacker that left the session at another size does not stick, as the
 * inline proxy already does. */
int
tytest_termtymux_resume_resends_size(void)
{
   TermTymux *ts;
   Termpty *ty;
   int sv[2];
   TermSrvReader reader;
   void *payload;
   uint32_t size;
   int type;

   assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
   ty = _tt_test_pty_new(80, 24);
   assert(ty);
   ts = calloc(1, sizeof(*ts));
   assert(ts);
   ts->sock_fd = sv[0];
   ts->shadow_pty = ty;
   ts->paused = EINA_TRUE;

   /* the daemon sends RESUME on the client's socket */
   assert(termsrv_msg_send(sv[1], TSRV_MSG_RESUME, NULL, 0) == 0);
   assert(_cb_fd(ts, NULL) == ECORE_CALLBACK_RENEW);
   assert(ts->paused == EINA_FALSE);

   /* and the client answered with a RESIZE of its own size */
   memset(&reader, 0, sizeof(reader));
   assert(termsrv_reader_fill(&reader, sv[1]) == 0);
   type = termsrv_reader_next(&reader, &payload, &size);
   assert(type == TSRV_MSG_RESIZE);
   assert(size == sizeof(TermSrvMsgResize));
   assert(((TermSrvMsgResize *)payload)->cols == 80);
   assert(((TermSrvMsgResize *)payload)->rows == 24);
   free(payload);
   termsrv_reader_clear(&reader);

   close(sv[1]);
   termsrv_reader_clear(&ts->reader);
   termpty_free(ty);
   free(ts);
   return 0;
}

typedef struct
{
   int calls;
   Eina_Bool paused;
} Pause_Record;

static void
_record_pause(void *data, Eina_Bool paused)
{
   Pause_Record *record = data;

   record->calls++;
   record->paused = paused;
}

/* Test: PAUSE and RESUME report each transition to the pause callback. */
int
tytest_termtymux_pause_callback(void)
{
   Termpty *ty = _tt_test_pty_new(80, 24);
   TermTymux ts = { .shadow_pty = ty, .sock_fd = -1 };
   Pause_Record record = { .paused = EINA_FALSE };

   assert(ty);
   ts.cb_pause.func = _record_pause;
   ts.cb_pause.data = &record;

   assert(_msg_handle(&ts, TSRV_MSG_PAUSE, NULL, 0, -1) == EINA_FALSE);
   assert(ts.paused == EINA_TRUE);
   assert(record.calls == 1);
   assert(record.paused == EINA_TRUE);

   assert(_msg_handle(&ts, TSRV_MSG_RESUME, NULL, 0, -1) == EINA_FALSE);
   assert(ts.paused == EINA_FALSE);
   assert(record.calls == 2);
   assert(record.paused == EINA_FALSE);

   termpty_free(ty);
   return 0;
}

/* Test: termtymux_end_reason_get() reports TERMTYMUX_END_DETACHED for a
 * NULL ts and for a ts whose session simply went away (the default), and
 * _msg_handle() switches it to TERMTYMUX_END_EXITED on TSRV_MSG_EXIT,
 * along with the pty's pid and exit code. */
int
tytest_termtymux_end_reason(void)
{
   Termpty *ty = _tt_test_pty_new(80, 24);
   TermTymux ts = { .shadow_pty = ty, .sock_fd = -1 };
   TermSrvMsgExit msg_exit = { .exit_code = 42 };

   assert(ty);

   assert(termtymux_end_reason_get(NULL) == TERMTYMUX_END_DETACHED);
   assert(termtymux_end_reason_get(&ts) == TERMTYMUX_END_DETACHED);

   assert(_msg_handle(&ts, TSRV_MSG_EXIT, &msg_exit,
                      sizeof(msg_exit), -1) == EINA_TRUE);
   assert(ts.end_reason == TERMTYMUX_END_EXITED);
   assert(termtymux_end_reason_get(&ts) == TERMTYMUX_END_EXITED);
   assert(ty->pid == -1);
   assert(ty->exit_code == 42);

   termpty_free(ty);
   return 0;
}

/* Test: when the non-blocking socket cannot take the DETACH message, the
 * write hook shuts the socket down instead of leaving the user stuck in
 * the session. Same reasoning as tytest_termtymux_write_hook_shutdown()
 * for the INPUT path: a failed send may have written part of the message,
 * so hanging up lets the fd handler read EOF and fire cb.exited. */
int
tytest_termtymux_write_hook_detach_shutdown(void)
{
   TermTymux *ts;
   Termpty *ty;
   int sv[2];
   char buf[65536], rbuf[4096];
   ssize_t n;

   assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
   ty = _tt_test_pty_new(80, 24);
   assert(ty);
   ts = calloc(1, sizeof(*ts));
   assert(ts);
   ts->sock_fd = sv[0];
   ts->shadow_pty = ty;
   ts->chord_out = eina_binbuf_new();
   assert(ts->chord_out);
   termpty_write_hook_set(ty, _write_hook, ts);

   /* fill the socket buffer so the next send fails with EAGAIN */
   assert(fcntl(sv[0], F_SETFL, O_NONBLOCK) == 0);
   do
     n = send(sv[0], buf, sizeof(buf), MSG_NOSIGNAL);
   while (n > 0);
   assert(n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK));

   /* Ctrl+b d completes the chord in a single write */
   termpty_write(ty, "\x02" "d", 2);
   /* the input was consumed by the hook, not queued for a pty fd */
   assert(ty->write_buffer.len == 0);

   /* the hook shut the socket down: the peer reads what was buffered,
    * then end of file */
   assert(fcntl(sv[1], F_SETFL, O_NONBLOCK) == 0);
   do
     n = recv(sv[1], rbuf, sizeof(rbuf), 0);
   while (n > 0);
   assert(n == 0);

   close(sv[1]);
   termsrv_reader_clear(&ts->reader);
   eina_binbuf_free(ts->chord_out);
   termpty_free(ty);
   free(ts);
   return 0;
}

/* Test: a MAP reply that stores nothing, because the page it was asked for
 * got mapped meanwhile, still leads to asking for a page that sealed while
 * it was on its way. */
int
tytest_termtymux_backlog_map_again(void)
{
   const uint32_t w[] = { 1 };
   TermSrvMsgBacklogMapReq req, echo = { 0, 1 };
   _Atomic uint32_t widths[] = { 1 };
   unsigned char map[64];
   uint32_t off = sizeof(echo);
   Termpty *ty = _tt_test_pty_new(10, 2);
   TermTymux ts;
   int peer;

   assert(ty);
   _tt_tymux_init(&ts, ty, 32);
   _tt_tymux_connect(&ts, &peer);

   /* page 0 is the head, asked for */
   _pages_range_set(&ts, 0, 1);
   assert(ts.page_pending && ts.page_pending_id == 0);
   /* it seals: its widths are asked for */
   _pages_range_set(&ts, 0, 2);
   assert(_tt_sent(peer, TSRV_MSG_BACKLOG_MAP_REQ, &req, sizeof(req)) == 1);
   assert(req.first_page_id == 0 && req.count == 1);
   /* page 1 seals while that MAP_REQ is out */
   _pages_range_set(&ts, 0, 3);
   assert(_tt_sent(peer, TSRV_MSG_BACKLOG_MAP_REQ, NULL, 0) == 0);
   /* page 0 arrives before the MAP reply */
   _tt_page_attach(&ts.pages[0], _tt_page_new(0, 1, w, 'a'));
   ts.page_pending = EINA_FALSE;

   memcpy(map, &echo, sizeof(echo));
   assert(termsrv_backlog_map_page_append(map, sizeof(map), &off, 0, 1,
                                          widths) == 0);
   _map_received(&ts, map, off);
   assert(_tt_sent(peer, TSRV_MSG_BACKLOG_MAP_REQ, &req, sizeof(req)) == 1);
   assert(req.first_page_id == 1 && req.count == 1);

   _pages_clear(&ts);
   _tt_tymux_disconnect(&ts, peer);
   termpty_free(ty);
   return 0;
}

/* Test: a MAP reply that brings nothing, an empty or a malformed one, is
 * not followed by another MAP_REQ before the next NOTIFY. */
int
tytest_termtymux_backlog_map_empty(void)
{
   TermSrvMsgBacklogMapReq req, echo = { 0, 0 };
   unsigned char bad[sizeof(echo) + 4] = { 0 };
   Termpty *ty = _tt_test_pty_new(10, 2);
   TermTymux ts;
   int peer;

   assert(ty);
   _tt_tymux_init(&ts, ty, 32);
   _tt_tymux_connect(&ts, &peer);

   _pages_range_set(&ts, 0, 3);
   assert(_tt_sent(peer, TSRV_MSG_BACKLOG_MAP_REQ, &req, sizeof(req)) == 1);
   assert(req.first_page_id == 0 && req.count == 2);

   _map_received(&ts, &echo, sizeof(echo));
   assert(!ts.map_pending);
   assert(_tt_sent(peer, TSRV_MSG_BACKLOG_MAP_REQ, NULL, 0) == 0);

   _pages_range_set(&ts, 0, 3);
   assert(_tt_sent(peer, TSRV_MSG_BACKLOG_MAP_REQ, &req, sizeof(req)) == 1);
   assert(req.first_page_id == 0 && req.count == 2);

   _map_received(&ts, bad, sizeof(bad));
   assert(_tt_sent(peer, TSRV_MSG_BACKLOG_MAP_REQ, NULL, 0) == 0);

   _pages_clear(&ts);
   _tt_tymux_disconnect(&ts, peer);
   termpty_free(ty);
   return 0;
}

/* Test: a PAGE_REQ for a page that got evicted never gets a reply: the
 * NOTIFY that shows the eviction frees the client to ask for the next. */
int
tytest_termtymux_backlog_pending_evicted(void)
{
   TermSrvMsgBacklogPageId req;
   Termpty *ty = _tt_test_pty_new(10, 2);
   TermTymux ts;
   int peer;

   assert(ty);
   _tt_tymux_init(&ts, ty, 32);
   _tt_tymux_connect(&ts, &peer);

   _pages_range_set(&ts, 5, 1);
   assert(_tt_sent(peer, TSRV_MSG_BACKLOG_PAGE_REQ, &req, sizeof(req)) == 1);
   assert(req.page_id == 5);
   _pages_range_set(&ts, 6, 1);
   assert(_tt_sent(peer, TSRV_MSG_BACKLOG_PAGE_REQ, &req, sizeof(req)) == 1);
   assert(req.page_id == 6);
   assert(ts.page_pending && ts.page_pending_id == 6);

   _pages_clear(&ts);
   _tt_tymux_disconnect(&ts, peer);
   termpty_free(ty);
   return 0;
}

/* A memfd holding a backlog page header with the given fields, of
 * file_size bytes. */
static int
_tt_page_memfd_new(uint32_t id, uint32_t header_size, uint32_t entries,
                   size_t file_size)
{
   TermSrvBacklogPage hdr = { 0 };
   int fd = memfd_create("tt-page", MFD_CLOEXEC);

   assert(fd >= 0);
   assert(ftruncate(fd, file_size) == 0);
   hdr.magic = TERMSRV_BACKLOG_MAGIC;
   hdr.version = TERMSRV_BACKLOG_VERSION;
   hdr.page_id = id;
   hdr.header_size = header_size;
   hdr.entries_per_page = entries;
   assert(pwrite(fd, &hdr, sizeof(hdr), 0) == (ssize_t)sizeof(hdr));
   return fd;
}

/* Test: the geometry of a page comes from its header, which is refused
 * unless it is consistent with itself and with the size of the memfd. */
int
tytest_termtymux_backlog_header_checks(void)
{
   const struct
   {
      uint32_t header_size, entries;
      size_t   file_size;
      Eina_Bool valid;
   } cases[] = {
      { 4096, 128, termsrv_backlog_page_size(4096), EINA_TRUE },
      { 4096, 64, termsrv_backlog_page_size(4096), EINA_TRUE },
      { 36864, 4096, termsrv_backlog_page_size(36864), EINA_TRUE },
      /* bigger than needed, still a multiple of the page */
      { 8192, 128, termsrv_backlog_page_size(8192), EINA_TRUE },
      { 4096, 63, termsrv_backlog_page_size(4096), EINA_FALSE },
      { 4096, 0, termsrv_backlog_page_size(4096), EINA_FALSE },
      { 36864, 4097, termsrv_backlog_page_size(36864), EINA_FALSE },
      { 4100, 128, termsrv_backlog_page_size(4100), EINA_FALSE },
      { 0, 128, termsrv_backlog_page_size(0), EINA_FALSE },
      /* the entries do not fit in the header */
      { 4096, 1024, termsrv_backlog_page_size(4096), EINA_FALSE },
      { (1u << 20) + 4096, 128, termsrv_backlog_page_size((1u << 20) + 4096),
        EINA_FALSE },
      /* the memfd is not the size the header says */
      { 4096, 128, termsrv_backlog_page_size(4096) - 1, EINA_FALSE },
      { 4096, 128, termsrv_backlog_page_size(4096) + 4096, EINA_FALSE },
      { 4096, 128, 4096, EINA_FALSE },
   };
   Termpty *ty = _tt_test_pty_new(10, 2);
   TermSrvMsgBacklogPageId reply = { 0 };
   TermTymux ts;
   unsigned int i;
   int peer;

   assert(ty);
   _tt_tymux_init(&ts, ty, 32);
   _tt_tymux_connect(&ts, &peer);
   for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
     {
        uint32_t header_size = 0, entries = 0;
        TermSrvBacklogPage *mapped;
        int fd = _tt_page_memfd_new(0, cases[i].header_size,
                                    cases[i].entries, cases[i].file_size);

        mapped = _page_map(0, fd, &header_size, &entries);
        assert((mapped != NULL) == cases[i].valid);
        if (mapped)
          {
             assert(header_size == cases[i].header_size);
             assert(entries == cases[i].entries);
             munmap(mapped, cases[i].file_size);
          }
        close(fd);
     }

   /* a refused page is marked, and not asked for again */
   _pages_range_set(&ts, 0, 1);
   reply.page_id = 0;
   _page_received(&ts, &reply, sizeof(reply),
                  _tt_page_memfd_new(0, 4096, 63,
                                     termsrv_backlog_page_size(4096)));
   assert(ts.pages[0].failed && !ts.pages[0].mapped);
   _tt_sent(peer, TSRV_MSG_BACKLOG_PAGE_RELEASE, NULL, 0);

   /* another page's id in the header */
   ts.pages[0].failed = EINA_FALSE;
   _page_received(&ts, &reply, sizeof(reply),
                  _tt_page_memfd_new(3, 4096, 128,
                                     termsrv_backlog_page_size(4096)));
   assert(ts.pages[0].failed && !ts.pages[0].mapped);

   /* widths for more entries than the page the daemon then exports holds */
   ts.pages[0].failed = EINA_FALSE;
   ts.pages[0].widths = calloc(100, sizeof(uint32_t));
   ts.pages[0].num_widths = 100;
   _page_received(&ts, &reply, sizeof(reply),
                  _tt_page_memfd_new(0, 4096, 64,
                                     termsrv_backlog_page_size(4096)));
   assert(ts.pages[0].failed && !ts.pages[0].mapped);
   assert(ts.pages[0].widths && ts.pages[0].num_widths == 100);

   /* as many as it holds is fine */
   ts.pages[0].failed = EINA_FALSE;
   ts.pages[0].num_widths = 64;
   _page_received(&ts, &reply, sizeof(reply),
                  _tt_page_memfd_new(0, 4096, 64,
                                     termsrv_backlog_page_size(4096)));
   assert(!ts.pages[0].failed && ts.pages[0].mapped);
   assert(ts.pages[0].entries_per_page == 64);

   _pages_clear(&ts);
   _tt_tymux_disconnect(&ts, peer);
   termpty_free(ty);
   return 0;
}

/* Test: the ring of the shadow pty holds the scrollback and a page of the
 * largest size the daemon can make, as the size of its pages is only known
 * once one arrives. */
int
tytest_termtymux_backlog_ring_size(void)
{
   uint32_t widths[TERMSRV_BACKLOG_ENTRIES_MAX], k;
   Config config = { 0 };
   Termpty *ty;
   TermTymux ts;

   config.scrollback = 100;
   ty = _shadow_pty_new(10, 2, &config);
   assert(ty);
   assert(ty->backsize == 100 + TERMSRV_BACKLOG_ENTRIES_MAX + 1);

   /* a whole page of the largest size is held, with the scrollback to spare */
   for (k = 0; k < TERMSRV_BACKLOG_ENTRIES_MAX; k++)
     widths[k] = 1;
   memset(&ts, 0, sizeof(ts));
   ts.sock_fd = -1;
   ts.shadow_pty = ty;
   _pages_range_set(&ts, 0, 1);
   _tt_page_attach(&ts.pages[0],
                   _tt_page_sized_new(0, TERMSRV_BACKLOG_ENTRIES_MAX, widths,
                                      'a', TERMSRV_BACKLOG_ENTRIES_MAX));
   assert(termtymux_backlog_sync(&ts));
   assert(ts.pages[0].pushed == TERMSRV_BACKLOG_ENTRIES_MAX);
   assert(ts.pushed_total == TERMSRV_BACKLOG_ENTRIES_MAX);

   _pages_clear(&ts);
   ty->config = NULL;
   termpty_free(ty);
   return 0;
}

/* Test: a PAGE reply without a memfd, for a page the daemon could not
 * export, ends the wait for it and marks the page: the next page is asked
 * for, and the failed ones only again once the range of pages changes, not
 * at every NOTIFY. */
int
tytest_termtymux_backlog_page_refused(void)
{
   TermSrvMsgBacklogPageId req, reply;
   Termpty *ty = _tt_test_pty_new(10, 2);
   TermTymux ts;
   int peer;

   assert(ty);
   _tt_tymux_init(&ts, ty, 32);
   _tt_tymux_connect(&ts, &peer);

   _pages_range_set(&ts, 0, 2);
   assert(_tt_sent(peer, TSRV_MSG_BACKLOG_PAGE_REQ, &req, sizeof(req)) == 1);
   assert(req.page_id == 1);

   reply.page_id = 1;
   _page_received(&ts, &reply, sizeof(reply), -1);
   assert(ts.pages[1].failed && !ts.pages[1].mapped);
   assert(_tt_sent(peer, TSRV_MSG_BACKLOG_PAGE_REQ, &req, sizeof(req)) == 1);
   assert(req.page_id == 0);
   assert(ts.page_pending && ts.page_pending_id == 0);

   reply.page_id = 0;
   _page_received(&ts, &reply, sizeof(reply), -1);
   assert(ts.pages[0].failed);
   assert(!ts.page_pending);
   assert(_tt_sent(peer, TSRV_MSG_BACKLOG_PAGE_REQ, NULL, 0) == 0);

   /* the same pages again: nothing is asked for */
   _pages_range_set(&ts, 0, 2);
   assert(ts.pages[0].failed && ts.pages[1].failed);
   assert(_tt_sent(peer, TSRV_MSG_BACKLOG_PAGE_REQ, NULL, 0) == 0);

   /* another page appeared: they are asked for again, the head first */
   _pages_range_set(&ts, 0, 3);
   assert(!ts.pages[0].failed);
   assert(_tt_sent(peer, TSRV_MSG_BACKLOG_PAGE_REQ, &req, sizeof(req)) == 1);
   assert(req.page_id == 2);

   _pages_clear(&ts);
   _tt_tymux_disconnect(&ts, peer);
   termpty_free(ty);
   return 0;
}

/* Test: MAP widths of the head are not taken: the head grows, and is
 * followed through its mapping. */
int
tytest_termtymux_backlog_map_head(void)
{
   TermSrvMsgBacklogMapReq echo = { 0, 1 };
   _Atomic uint32_t widths[] = { 4, 4 };
   unsigned char map[64];
   uint32_t off = sizeof(echo);
   Termpty *ty = _tt_test_pty_new(10, 2);
   TermTymux ts;

   assert(ty);
   _tt_tymux_init(&ts, ty, 32);
   _pages_range_set(&ts, 0, 1);
   memcpy(map, &echo, sizeof(echo));
   assert(termsrv_backlog_map_page_append(map, sizeof(map), &off, 0, 2,
                                          widths) == 0);
   _map_received(&ts, map, off);
   assert(ts.pages[0].widths == NULL);
   assert(ts.pushed_total == 0);
   assert(termpty_backlog_length(ty) == 0);

   _pages_clear(&ts);
   termpty_free(ty);
   return 0;
}

/* Test: releasing a page points its entries at the shared blank cells,
 * with their widths kept, and tells the daemon. */
int
tytest_termtymux_backlog_release(void)
{
   const uint32_t sealed_w[] = { 12, 3 }, head_w[] = { 2 };
   TermSrvMsgBacklogPageId release;
   Termpty *ty = _tt_test_pty_new(10, 2);
   TermTymux ts;
   int peer;

   assert(ty);
   _tt_tymux_init(&ts, ty, 32);
   _tt_tymux_connect(&ts, &peer);
   _pages_range_set(&ts, 0, 2);
   ts.page_pending = EINA_FALSE;
   ts.map_pending = EINA_FALSE;
   _tt_page_attach(&ts.pages[0], _tt_page_new(0, 2, sealed_w, 'a'));
   _tt_page_attach(&ts.pages[1], _tt_page_new(1, 1, head_w, 'z'));
   assert(termtymux_backlog_sync(&ts));
   assert(BACKLOG_ROW_GET(ty, 3)->cells[0].codepoint == 'a');
   (void)_tt_sent(peer, TSRV_MSG_BACKLOG_PAGE_RELEASE, NULL, 0);

   _page_release(&ts, &ts.pages[0]);
   assert(ts.pages[0].mapped == NULL);
   assert(ts.pages[0].num_widths == 2);
   assert(BACKLOG_ROW_GET(ty, 3)->cells == _blank_cells);
   assert(BACKLOG_ROW_GET(ty, 3)->w == 12);
   assert(BACKLOG_ROW_GET(ty, 2)->cells == _blank_cells);
   assert(BACKLOG_ROW_GET(ty, 2)->w == 3);
   assert(BACKLOG_ROW_GET(ty, 1)->cells[0].codepoint == 'z');
   assert(termpty_backlog_length(ty) == 2 + 1 + 1);
   assert(_tt_sent(peer, TSRV_MSG_BACKLOG_PAGE_RELEASE, &release,
                   sizeof(release)) == 1);
   assert(release.page_id == 0);

   _pages_clear(&ts);
   _tt_tymux_disconnect(&ts, peer);
   termpty_free(ty);
   return 0;
}

/* Test: the anchor is the page of the entry at the top of the viewport,
 * the head at the bottom, and the pages around it are asked for. */
int
tytest_termtymux_backlog_anchor(void)
{
   const uint32_t w[] = { 1, 1 };
   TermSrvMsgBacklogPageId req;
   Termpty *ty = _tt_test_pty_new(10, 2);
   TermTymux ts;
   unsigned int i;
   int peer;

   assert(ty);
   _tt_tymux_init(&ts, ty, 32);
   _pages_range_set(&ts, 0, 6);
   for (i = 0; i < 6; i++)
     _tt_page_attach(&ts.pages[i], _tt_page_new(i, 2, w, 'a' + 2 * i));
   assert(termtymux_backlog_sync(&ts));
   assert(termpty_backlog_length(ty) == 12);

   termtymux_viewport_set(&ts, 0);
   assert(_anchor_index(&ts) == 5);
   termtymux_viewport_set(&ts, 12);
   assert(ts.anchor_id == 0);
   /* rows 1-2 are page 5, rows 3-4 page 4 */
   termtymux_viewport_set(&ts, 3);
   assert(ts.anchor_id == 4);
   termtymux_viewport_set(&ts, 6);
   assert(ts.anchor_id == 3);

   /* unmapped, page 2 is closest behind the anchor, then 1 */
   _page_release(&ts, &ts.pages[1]);
   _page_release(&ts, &ts.pages[2]);
   _tt_tymux_connect(&ts, &peer);
   termtymux_viewport_set(&ts, 6);
   assert(_tt_sent(peer, TSRV_MSG_BACKLOG_PAGE_REQ, &req, sizeof(req)) == 1);
   assert(req.page_id == 2);

   _pages_clear(&ts);
   _tt_tymux_disconnect(&ts, peer);
   termpty_free(ty);
   return 0;
}

/* Test: a head that gives entries back, or narrows its newest one, is
 * followed by dropping or trimming the newest entries of the shadow pty,
 * and entries stored again in their place are read anew.
 * A head that goes away takes its entries along and is released, and the
 * page before, the head again, is followed through its mapping rather than
 * the widths known for it. */
int
tytest_termtymux_backlog_head_shrink(void)
{
   const uint32_t sealed_w[] = { 4, 4, 4 }, head_w[] = { 1, 2, 25, 4, 5 };
   TermSrvMsgBacklogPageId release;
   TermSrvBacklogPage *head;
   _Atomic uint32_t *head_ew;
   Termcell *head_cells;
   Termpty *ty = _tt_test_pty_new(10, 2);
   TermTymux ts;
   int peer;

   assert(ty);
   _tt_tymux_init(&ts, ty, 32);
   _tt_tymux_connect(&ts, &peer);
   _pages_range_set(&ts, 0, 2);
   ts.page_pending = EINA_FALSE;
   ts.map_pending = EINA_FALSE;
   ts.pages[0].widths = malloc(sizeof(sealed_w));
   assert(ts.pages[0].widths);
   memcpy(ts.pages[0].widths, sealed_w, sizeof(sealed_w));
   ts.pages[0].num_widths = 3;
   head = _tt_page_new(1, 5, head_w, 'k');
   head_ew = termsrv_backlog_entry_w(head, _TT_ENTRIES_PER_PAGE);
   _tt_page_attach(&ts.pages[1], head);
   assert(termtymux_backlog_sync(&ts));
   assert(ts.pushed_total == 8);
   assert(termpty_backlog_length(ty) == 3 + 1 + 1 + 3 + 1 + 1);

   /* the daemon takes 2 entries back */
   atomic_store(&head->num_entries, 3);
   atomic_store(&head_ew[3], 0);
   atomic_store(&head_ew[4], 0);
   assert(termtymux_backlog_sync(&ts));
   assert(ts.pages[1].pushed == 3);
   assert(ts.pushed_total == 6);
   assert(termpty_backlog_length(ty) == 3 + 1 + 1 + 3);
   assert(BACKLOG_ROW_GET(ty, 1)->cells[0].codepoint == 'k' + 2);
   assert(BACKLOG_ROW_GET(ty, 1)->w == 25);
   assert(BACKLOG_ROW_GET(ty, 3)->cells[0].codepoint == 'k');
   assert(BACKLOG_ROW_GET(ty, 4)->w == 4);
   assert(!termtymux_backlog_sync(&ts));

   /* then its newest entry narrows */
   atomic_store(&head_ew[2], 7);
   assert(termtymux_backlog_sync(&ts));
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
   assert(termtymux_backlog_sync(&ts));
   assert(ts.pages[1].pushed == 3);
   assert(BACKLOG_ROW_GET(ty, 1)->cells[0].codepoint == 'Y');
   assert(BACKLOG_ROW_GET(ty, 1)->w == 7);
   assert(BACKLOG_ROW_GET(ty, 2)->cells[0].codepoint == 'X');
   assert(BACKLOG_ROW_GET(ty, 2)->w == 3);
   assert(BACKLOG_ROW_GET(ty, 3)->cells[0].codepoint == 'k');
   assert(!termtymux_backlog_sync(&ts));

   /* the head goes, page 0 is the head again */
   (void)_tt_sent(peer, TSRV_MSG_BACKLOG_PAGE_RELEASE, NULL, 0);
   ts.page_pending = EINA_TRUE;
   ts.page_pending_id = 1;
   assert(_pages_range_set(&ts, 0, 1));
   assert(ts.pages_count == 1);
   assert(ts.pages_next_id == 1);
   assert(ts.pushed_total == 3);
   assert(termpty_backlog_length(ty) == 3);
   assert(BACKLOG_ROW_GET(ty, 1)->w == 4);
   assert(BACKLOG_ROW_GET(ty, 4)->cells == NULL);
   assert(_tt_sent(peer, TSRV_MSG_BACKLOG_PAGE_RELEASE, &release,
                   sizeof(release)) == 1);
   assert(release.page_id == 1);
   assert(!ts.pages[0].widths);
   assert(ts.page_pending && ts.page_pending_id == 0);
   assert(!termtymux_backlog_sync(&ts));

   /* its mapping comes, with an entry taken back meanwhile */
   _tt_page_attach(&ts.pages[0], _tt_page_new(0, 2, sealed_w, 'a'));
   _page_entries_repoint(&ts, &ts.pages[0]);
   assert(termtymux_backlog_sync(&ts));
   assert(ts.pages[0].pushed == 2);
   assert(ts.pushed_total == 2);
   assert(termpty_backlog_length(ty) == 2);
   assert(BACKLOG_ROW_GET(ty, 1)->cells[0].codepoint == 'b');
   assert(BACKLOG_ROW_GET(ty, 2)->cells[0].codepoint == 'a');
   assert(BACKLOG_ROW_GET(ty, 3)->cells == NULL);

   _pages_clear(&ts);
   _tt_tymux_disconnect(&ts, peer);
   termpty_free(ty);
   return 0;
}

/* Test: termtymux_title_compose() prefixes the session name in brackets,
 * drops the title when it is empty, and returns NULL (no session to show)
 * when tymux_name is NULL or empty, whatever title is. */
int
tytest_termtymux_title_compose(void)
{
   Eina_Stringshare *title;

   title = termtymux_title_compose("work", "vim");
   assert(!strcmp(title, "[work] vim"));
   eina_stringshare_del(title);

   title = termtymux_title_compose("work", NULL);
   assert(!strcmp(title, "[work]"));
   eina_stringshare_del(title);

   title = termtymux_title_compose("work", "");
   assert(!strcmp(title, "[work]"));
   eina_stringshare_del(title);

   assert(!termtymux_title_compose(NULL, "vim"));
   assert(!termtymux_title_compose("", "vim"));
   assert(!termtymux_title_compose(NULL, NULL));
   assert(!termtymux_title_compose("", ""));

   return 0;
}

#endif /* BINARY_TYTEST */
