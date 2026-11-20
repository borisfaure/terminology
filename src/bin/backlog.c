#include "private.h"
#include <Elementary.h>
#include "termpty.h"
#include "termsrv.h"
#include "backlog_store.h"
#include "backlog.h"

static Eina_List *ptys = NULL;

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
   backlog_store_free(ty->backlog_store);
   ty->backlog_store = NULL;
   free(ty->back);
   ty->back = NULL;
   ty->backsize = 0;
   ty->backpos = 0;
   _backlog_beacon_reset(ty);
}

void
termpty_clear_backlog(Termpty *ty)
{
   termpty_backlog_free(ty);
   termpty_backlog_size_set(ty, ty->backlog_scrollback);

   /* tell the hook the backlog is now empty, so a listener can drop
    * everything it forwarded from it (see termpty_backlog_hook_set()) */
   if (ty->backlog_hook.func)
     ty->backlog_hook.func(ty->backlog_hook.data, ty, NULL, 0, EINA_FALSE);
}

ssize_t
termpty_backlog_length(Termpty *ty)
{
   int backlog_y = ty->backlog_beacon.backlog_y;
   int screen_y = ty->backlog_beacon.screen_y;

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
   Termsave *ts;

   if (!ty->backlog_store || !backlog_store_pop(ty->backlog_store))
     return EINA_FALSE;
   ts = BACKLOG_ROW_GET(ty, 1);
   ts->cells = NULL;
   ts->w = 0;
   /* Once the ring is full, its free slot still holds the entry before the
    * oldest one, which going back one slot shows again: not if the store
    * evicted its page already. */
   ts = BACKLOG_ROW_GET(ty, 0);
   if (ts->cells &&
       (ts->page_id < backlog_store_first_id(ty->backlog_store)))
     {
        ts->cells = NULL;
        ts->w = 0;
     }
   ty->backpos = (ty->backpos + ty->backsize - 1) % ty->backsize;
   _backlog_beacon_reset(ty);
   return EINA_TRUE;
}

/* A ring of backsize slots, keeping the newest entries of the current one,
 * in order. */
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

void
termpty_backlog_size_set(Termpty *ty, size_t size)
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
        ty->backlog_store = backlog_store_new("termpty", BACKLOG_STORE_ANON,
                                              size);
        if (!ty->backlog_store)
          {
             ERR("cannot create a backlog of %zu lines", size);
             return;
          }
        backlog_store_link_release_cb_set(ty->backlog_store,
                                          _store_link_release, ty);
        backlog_store_block_release_cb_set(ty->backlog_store,
                                           _store_block_release, ty);
     }
   /* The ring holds max_entries lines: the store keeps at least as many,
    * so no ring entry ever points into a page it evicted. */
   geo = backlog_store_geometry(ty->backlog_store);
   if (!_ring_resize(ty, (size_t)geo->max_entries + 1))
     {
        ERR("cannot allocate a backlog of %u lines", geo->max_entries);
        termpty_backlog_free(ty);
     }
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
