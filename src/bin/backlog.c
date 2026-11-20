#include "private.h"
#include <Elementary.h>
#include "termpty.h"
#include "backlog.h"


static int ts_comp = 0;
static int ts_uncomp = 0;
static int ts_freeops = 0;
static Eina_List *ptys = NULL;

static int64_t _mem_used = 0;

static void
_accounting_change(int64_t diff)
{
   if (diff > 0)
     {
        diff = ROUND_UP(diff, 16);
     }
   else
     {
        diff = DIV_ROUND_UP(-1 * diff, 16) * -16;
     }
   _mem_used += diff;
}

int64_t
termpty_backlog_memory_get(void)
{
   return _mem_used;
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

Termsave *
termpty_save_extract(Termsave *ts)
{
   if (!ts) return NULL;
   return ts;
}


Termsave *
termpty_save_new(Termpty *ty, Termsave *ts, int w)
{
   Termcell *cells;

   /* Keep the block this row already holds when it is big enough. A ring slot
    * settles at the longest line it has held and stops allocating. Rows stay
    * trimmed to their content, so backlog memory does not scale with
    * scrollback times columns. */
   if (ts->cells && !ts->comp && !ts->ext && (ts->cap >= (unsigned int)w))
     {
        termpty_cells_refs_release(ty, ts->cells, ts->w);
        /* Zeroing is only needed when the caller's copy does bookkeeping:
         * it stops TERMPTY_CELL_COPY from releasing again the link and
         * block references just given back. Otherwise the copy overwrites
         * every cell anyway and this would write the same bytes twice. */
        if ((w > 0) && ((ty->hl.size != 0) || (ty->block.blocks != NULL)))
          memset(ts->cells, 0, (size_t)w * sizeof(Termcell));
        ts->w = w;
        return ts;
     }

   termpty_save_free(ty, ts);

   /* One cell more than 'cap' will advertise: termpty_line_length() returns 0
    * for a blank row, and calloc(1, 0) may hand back NULL, which the check
    * below would read as an allocation failure. The spare cell is deliberately
    * left out of 'cap' and out of the accounting, so nothing can reach it. */
   cells = calloc(1, ((size_t)w + 1) * sizeof(Termcell));
   if (!cells) return NULL;
   _accounting_change((int64_t)w * sizeof(Termcell));
   ts->cells = cells;
   ts->w = w;
   ts->cap = w;
   return ts;
}

Termsave *
termpty_save_expand(Termpty *ty, Termsave *ts, Termcell *cells, size_t delta)
{
   Termcell *newcells;
   size_t need = ts->w + delta;

   if (ts->ext)
     {
        /* Cells termpty does not own are never written: grow a copy. */
        size_t cap = MAX(need, (size_t)ts->w * 2);

        newcells = malloc(cap * sizeof(Termcell));
        if (!newcells)
          return NULL;
        memcpy(newcells, ts->cells, ts->w * sizeof(Termcell));
        _accounting_change(cap * sizeof(Termcell));
        ts->cap = cap;
        ts->cells = newcells;
        ts->ext = 0;
     }
   else if (need > ts->cap)
     {
        /* grown geometrically, else each wrapped row copies the line whole */
        size_t cap = MAX(need, (size_t)ts->cap * 2);

        newcells = realloc(ts->cells, cap * sizeof(Termcell));
        if (!newcells)
          return NULL;
        _accounting_change((-1) * (int64_t)(ts->cap * sizeof(Termcell)));
        _accounting_change(cap * sizeof(Termcell));
        ts->cap = cap;
        ts->cells = newcells;
     }
   else
     {
        newcells = ts->cells;
     }

   memset(newcells + ts->w,
          0, delta * sizeof(Termcell));
   TERMPTY_CELL_COPY(ty, cells, &newcells[ts->w], (int)delta);

   ts->w += delta;
   return ts;
}

void
termpty_save_free(Termpty *ty, Termsave *ts)
{
   if (!ts) return;
   if (ts->comp) ts_comp--;
   else ts_uncomp--;
   ts_freeops++;
   if (!ts->ext)
     {
        termpty_cells_refs_release(ty, ts->cells, ts->w);
        free(ts->cells);
        _accounting_change((-1) * (int64_t)(ts->cap * sizeof(Termcell)));
     }
   ts->cells = NULL;
   ts->ext = 0;
   ts->w = 0;
   ts->cap = 0;
}

void
termpty_backlog_free(Termpty *ty)
{
   size_t i;

   if (!ty || !ty->back)
     return;

   for (i = 0; i < ty->backsize; i++)
     termpty_save_free(ty, &ty->back[i]);
   _accounting_change((-1) * (int64_t)(sizeof(Termsave) * ty->backsize));
   free(ty->back);
   ty->back = NULL;
}

void
termpty_clear_backlog(Termpty *ty)
{
   int backsize;

   ty->backlog_beacon.screen_y = 0;
   ty->backlog_beacon.backlog_y = 0;

   termpty_backlog_free(ty);
   ty->backpos = 0;
   backsize = ty->backsize;
   ty->backsize = 0;
   termpty_backlog_size_set(ty, backsize);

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
termpty_backlog_size_set(Termpty *ty, size_t size)
{
   Termsave *new_back;
   size_t i;

   if ((ty->backsize == size) ||
       (ty->backlog_external_only && ty->backsize))
     return;

   if (size == 0)
     {
        termpty_backlog_free(ty);
        goto end;
     }
   if (size > ty->backsize)
     {
        new_back = realloc(ty->back, sizeof(Termsave) * size);
        if (!new_back)
          return;
        memset(new_back + ty->backsize, 0,
               sizeof(Termsave) * (size - ty->backsize));
        ty->back = new_back;
     }
   else
     {
        new_back = calloc(1, sizeof(Termsave) * size);
        if (!new_back)
          return;
        for (i = 0; i < size; i++)
          new_back[i] = ty->back[i];
        for (i = size; i < ty->backsize; i++)
          termpty_save_free(ty, &ty->back[i]);
        free(ty->back);
        ty->back = new_back;
     }
   _accounting_change((size - ty->backsize) * (int64_t)sizeof(Termsave));
end:
   ty->backpos = 0;
   ty->backsize = size;
   /* Reset beacon */
   ty->backlog_beacon.screen_y = 0;
   ty->backlog_beacon.backlog_y = 0;
}

void
termpty_backlog_external_push(Termpty *ty, Termcell *cells, ssize_t w)
{
   Termsave *ts;

   EINA_SAFETY_ON_NULL_RETURN(cells);
   if (ty->backsize == 0)
     return;

   ts = BACKLOG_ROW_GET(ty, 0);
   termpty_save_free(ty, ts);
   ts->cells = cells;
   ts->w = w;
   ts->ext = 1;
   ty->backpos++;
   if (ty->backpos >= ty->backsize)
     ty->backpos = 0;

   ty->backlog_beacon.screen_y += termpty_backlog_entry_rows(ty, w);
   ty->backlog_beacon.backlog_y++;
   if (ty->backlog_beacon.backlog_y >= (int)ty->backsize)
     {
        ty->backlog_beacon.screen_y = 0;
        ty->backlog_beacon.backlog_y = 0;
     }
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
   termpty_save_free(ty, ts);
   ts->cells = cells;
   ts->w = w;
   ts->ext = 1;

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
        termpty_save_free(ty, ts);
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
        termpty_save_free(ty, ts);
        ty->backpos = (ty->backpos + ty->backsize - 1) % ty->backsize;
     }
   ty->backlog_beacon.screen_y = 0;
   ty->backlog_beacon.backlog_y = 0;
   return dropped;
}
