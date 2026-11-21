#include "private.h"
#include <Elementary.h>
#include "termpty.h"
#include "termsrv.h"
#include "backlog_store.h"
#include "backlog_view.h"
#include "backlog.h"

#define BACKLOG_MAINTAIN_SECONDS 1.0

static Eina_List *ptys = NULL;
static Ecore_Timer *_maintain_timer = NULL;
static Eina_Bool _maintain_enabled = EINA_FALSE;

int64_t
termpty_backlog_memory_get(void)
{
   const Eina_List *l;
   const Termpty *ty;
   int64_t bytes = 0;

   EINA_LIST_FOREACH(ptys, l, ty)
     {
        if (ty->backlog_store)
          bytes += backlog_store_memory_get(ty->backlog_store);
     }
   return bytes;
}

static Eina_Bool
_maintain_cb(void *data EINA_UNUSED)
{
   double now = ecore_time_get();
   Eina_Bool pending = EINA_FALSE;
   const Eina_List *l;
   Termpty *ty;

   EINA_LIST_FOREACH(ptys, l, ty)
     {
        if (ty->backlog_store)
          pending |= backlog_store_maintain(ty->backlog_store, now);
     }
   if (pending)
     return ECORE_CALLBACK_RENEW;
   _maintain_timer = NULL;
   return ECORE_CALLBACK_CANCEL;
}

void
termpty_backlog_maintain_wake(void)
{
   if (_maintain_enabled && !_maintain_timer)
     _maintain_timer = ecore_timer_add(BACKLOG_MAINTAIN_SECONDS,
                                       _maintain_cb, NULL);
}

void
termpty_backlog_maintain_set(Eina_Bool enabled)
{
   _maintain_enabled = enabled;
   if (enabled)
     termpty_backlog_maintain_wake();
   else if (_maintain_timer)
     {
        ecore_timer_del(_maintain_timer);
        _maintain_timer = NULL;
     }
}

#if defined(BINARY_TYTEST)
Eina_Bool
termpty_backlog_maintain_armed(void)
{
   return _maintain_timer != NULL;
}
#endif

void
termpty_backlog_viewport_set(Termpty *ty, int scroll)
{
   if (!ty->backlog_view)
     return;
   backlog_view_local_follow(ty->backlog_view);
   backlog_view_viewport_set(ty->backlog_view, scroll);
}

void
termpty_backlog_focus_set(Termpty *ty, Eina_Bool focus)
{
   if (!ty)
     return;
   ty->backlog_focused = !!focus;
   if (ty->backlog_view)
     backlog_view_focus_set(ty->backlog_view, focus);
}

void
termpty_backlog_follow(Termpty *ty)
{
   backlog_view_local_follow(ty->backlog_view);
}

void
termpty_save_register(Termpty *ty)
{
   ptys = eina_list_append(ptys, ty);
}

void
termpty_save_unregister(Termpty *ty)
{
   ptys = eina_list_remove(ptys, ty);
}

static void
_backlog_beacon_reset(Termpty *ty)
{
   ty->backlog_beacon.screen_y = 0;
   ty->backlog_beacon.backlog_y = 0;
}

static void
_store_link_release(void *data, uint16_t link_id, uint16_t count)
{
   term_link_refcount_dec(data, link_id, count);
}

static void
_store_block_release(void *data, uint16_t block_id, uint16_t count)
{
   termpty_block_refs_release(data, block_id, count);
}

void
termpty_backlog_free(Termpty *ty)
{
   if (!ty)
     return;
   /* the view holds pages of the store */
   if (ty->backlog_store)
     backlog_view_free(ty->backlog_view);
   backlog_store_free(ty->backlog_store);
   ty->backlog_store = NULL;
   free(ty->back);
   ty->back = NULL;
   ty->backsize = 0;
   ty->backpos = 0;
   _backlog_beacon_reset(ty);
}

static void _backlog_size_set(Termpty *ty, size_t size, uint32_t first_id);

/* The new store goes on from the ids of the old one: to a tymux client the
 * old pages were evicted, and a late release of one of them is ignored. */
void
termpty_clear_backlog(Termpty *ty)
{
   uint32_t next_id = 0;

   if (ty->backlog_store)
     next_id = backlog_store_next_id(ty->backlog_store);
   termpty_backlog_free(ty);
   _backlog_size_set(ty, ty->backlog_scrollback, next_id);
}

ssize_t
termpty_backlog_length(Termpty *ty)
{
   int backlog_y, screen_y;

   backlog_view_local_follow(ty->backlog_view);
   backlog_y = ty->backlog_beacon.backlog_y;
   screen_y = ty->backlog_beacon.screen_y;
   if (!ty->backsize)
     return 0;

   for (backlog_y++; backlog_y < (int)ty->backsize; backlog_y++)
     {
        int nb_lines;
        const Termsave *ts;

        ts = BACKLOG_ROW_GET(ty, backlog_y);
        if (!ts->cells)
          goto end;

        nb_lines = (ts->w == 0) ? 1 : DIV_ROUND_UP(ts->w, ty->w);
        screen_y += nb_lines;
        ty->backlog_beacon.screen_y = screen_y;
        ty->backlog_beacon.backlog_y = backlog_y;
     }
end:
     return ty->backlog_beacon.screen_y;
}

void
termpty_backlog_push(Termpty *ty, Termcell *cells, ssize_t w,
                     uint32_t page_id)
{
   Termsave *ts = BACKLOG_ROW_GET(ty, 0);

   ts->cells = cells;
   ts->w = w;
   ts->page_id = page_id;
   ty->backpos++;
   if (ty->backpos >= ty->backsize)
     ty->backpos = 0;

   ty->backlog_beacon.screen_y += termpty_backlog_entry_rows(ty, w);
   ty->backlog_beacon.backlog_y++;
   if (ty->backlog_beacon.backlog_y >= (int)ty->backsize)
     _backlog_beacon_reset(ty);
}

Eina_Bool
termpty_backlog_pop(Termpty *ty)
{
   if (!ty->backlog_view || !ty->backlog_store)
     return EINA_FALSE;
   backlog_view_local_follow(ty->backlog_view);
   if (!backlog_store_pop(ty->backlog_store))
     return EINA_FALSE;
   backlog_view_local_saved(ty->backlog_view);
   backlog_view_local_sync(ty->backlog_view);
   return EINA_TRUE;
}

/* A ring of backsize slots, keeping the newest entries of the current one,
 * in order, for a pty without a store. */
static Eina_Bool
_ring_resize(Termpty *ty, size_t backsize)
{
   Termsave *old_back = ty->back;
   size_t old_size = ty->backsize, old_pos = ty->backpos;
   size_t count = 0, y;
   Termsave *back;

   back = calloc(backsize, sizeof(Termsave));
   if (!back)
     return EINA_FALSE;
   while ((count + 1 < old_size) && BACKLOG_ROW_GET(ty, count + 1)->cells)
     count++;
   count = MIN(count, backsize - 1);
   ty->back = back;
   ty->backsize = backsize;
   ty->backpos = 0;
   for (y = count; y >= 1; y--)
     {
        const Termsave *ts = &old_back[(old_size - 1 + old_pos - y) % old_size];

        termpty_backlog_push(ty, ts->cells, ts->w, ts->page_id);
     }
   free(old_back);
   _backlog_beacon_reset(ty);
   return EINA_TRUE;
}

/* A new ring of backsize slots, filled again from the store by a new view
 * with the newest entries. */
static Eina_Bool
_ring_view_new(Termpty *ty, size_t backsize)
{
   Termsave *back = calloc(backsize, sizeof(Termsave));

   if (!back)
     return EINA_FALSE;
   backlog_view_free(ty->backlog_view);
   free(ty->back);
   ty->back = back;
   ty->backsize = backsize;
   ty->backpos = 0;
   _backlog_beacon_reset(ty);
   ty->backlog_view = backlog_view_local_new(ty, ty->backlog_store);
   if (!ty->backlog_view)
     return EINA_FALSE;
   backlog_view_local_sync(ty->backlog_view);
   if (ty->backlog_focused)
     backlog_view_focus_set(ty->backlog_view, EINA_TRUE);
   return EINA_TRUE;
}

/* A new store takes its page ids from first_id on. */
static void
_backlog_size_set(Termpty *ty, size_t size, uint32_t first_id)
{
   const BacklogStoreGeometry *geo;

   if (ty->backlog_external_only)
     {
        if (ty->backsize || !size)
          return;
        ty->backlog_scrollback = size;
        if (!_ring_resize(ty, size))
          ERR("cannot allocate a backlog of %zu lines", size);
        return;
     }
   if ((size == ty->backlog_scrollback) && (ty->back || !size))
     return;
   ty->backlog_scrollback = size;
   if (size == 0)
     {
        termpty_backlog_free(ty);
        return;
     }
   size = MIN(size, (size_t)UINT32_MAX);
   if (ty->backlog_store)
     backlog_store_scrollback_set(ty->backlog_store, size);
   else
     {
        ty->backlog_store = backlog_store_new("termpty",
                                              ty->backlog_store_backing,
                                              size);
        if (!ty->backlog_store)
          {
             ERR("cannot create a backlog of %zu lines", size);
             return;
          }
        backlog_store_first_id_set(ty->backlog_store, first_id);
        backlog_store_link_release_cb_set(ty->backlog_store,
                                          _store_link_release, ty);
        backlog_store_block_release_cb_set(ty->backlog_store,
                                           _store_block_release, ty);
     }
   /* The ring holds max_entries lines: the store keeps at least as many,
    * so no ring entry ever points into a page it evicted. */
   geo = backlog_store_geometry(ty->backlog_store);
   if (!_ring_view_new(ty, (size_t)geo->max_entries + 1))
     {
        ERR("cannot allocate a backlog of %u lines", geo->max_entries);
        termpty_backlog_free(ty);
     }
}

void
termpty_backlog_size_set(Termpty *ty, size_t size)
{
   _backlog_size_set(ty, size, 0);
}

void
termpty_backlog_store_backing_set(Termpty *ty, BacklogStoreBacking backing)
{
   EINA_SAFETY_ON_TRUE_RETURN(ty->backlog_store != NULL);
   ty->backlog_store_backing = backing;
}

void
termpty_backlog_external_push(Termpty *ty, Termcell *cells, ssize_t w)
{
   EINA_SAFETY_ON_NULL_RETURN(cells);
   if (ty->backsize == 0)
     return;

   termpty_backlog_push(ty, cells, w, 0);
}

void
termpty_backlog_external_set(Termpty *ty, int backlog_y,
                             Termcell *cells, ssize_t w)
{
   Termsave *ts;
   int old_rows;

   EINA_SAFETY_ON_NULL_RETURN(cells);
   if ((backlog_y < 1) || (backlog_y >= (int)ty->backsize))
     return;

   ts = BACKLOG_ROW_GET(ty, backlog_y);
   old_rows = termpty_backlog_entry_rows(ty, ts->w);
   ts->cells = cells;
   ts->w = w;

   if (backlog_y <= ty->backlog_beacon.backlog_y)
     ty->backlog_beacon.screen_y += termpty_backlog_entry_rows(ty, w)
                                  - old_rows;
}

void
termpty_backlog_external_drop_oldest(Termpty *ty, size_t count)
{
   int backlog_y;

   for (backlog_y = (int)ty->backsize - 1; (backlog_y >= 1) && count;
        backlog_y--)
     {
        Termsave *ts = BACKLOG_ROW_GET(ty, backlog_y);

        if (!ts->cells)
          continue;
        ts->cells = NULL;
        ts->w = 0;
        count--;
        if (backlog_y <= ty->backlog_beacon.backlog_y)
          {
             ty->backlog_beacon.screen_y = 0;
             ty->backlog_beacon.backlog_y = 0;
          }
     }
}

size_t
termpty_backlog_external_drop_newest(Termpty *ty, size_t count)
{
   size_t dropped;

   for (dropped = 0; dropped < count && ty->backsize; dropped++)
     {
        Termsave *ts = BACKLOG_ROW_GET(ty, 1);

        if (!ts->cells)
          break;
        ts->cells = NULL;
        ts->w = 0;
        ty->backpos = (ty->backpos + ty->backsize - 1) % ty->backsize;
     }
   ty->backlog_beacon.screen_y = 0;
   ty->backlog_beacon.backlog_y = 0;
   return dropped;
}
