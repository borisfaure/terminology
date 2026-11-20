#include "private.h"
#include <Elementary.h>
#include "termio.h"
#include "termpty.h"
#include "termptydbl.h"
#include "termptyesc.h"
#include "termptyops.h"
#include "termptygfx.h"
#include "backlog.h"
#include "simd/simd.h"
#include "miniview.h"
#include <assert.h>

#undef CRITICAL
#undef ERR
#undef WRN
#undef INF
#undef DBG

#define CRITICAL(...) EINA_LOG_DOM_CRIT(_termpty_log_dom, __VA_ARGS__)
#define ERR(...)      EINA_LOG_DOM_ERR(_termpty_log_dom, __VA_ARGS__)
#define WRN(...)      EINA_LOG_DOM_WARN(_termpty_log_dom, __VA_ARGS__)
#define INF(...)      EINA_LOG_DOM_INFO(_termpty_log_dom, __VA_ARGS__)
#define DBG(...)      TERMPTY_DBG(__VA_ARGS__)

void
termpty_cells_clear(Termpty *ty, Termcell *cells, int count)
{
   static const Termcell zero_cell = { 0 };
   Termcell src;

   /* memset() would take a negative count as an enormous unsigned one, where
    * the per-cell loop below simply does nothing. No caller passes one today,
    * but several compute it from a width. */
   if (count <= 0) return;

   memset(&src, 0, sizeof(src));
   src.codepoint = 0;
   src.att = ty->termstate.att;
   src.att.link_id = 0;

   /* Clearing to default attributes makes every cell all-zero, so the row is
    * one memset. Only when no link or block exists, since overwriting either
    * adjusts a refcount. The template is compared against zero rather than
    * field by field, so adding a bit to Termatt cannot make this wrong. */
   if (EINA_LIKELY((ty->hl.size == 0) && (ty->block.blocks == NULL) &&
                   (memcmp(&src, &zero_cell, sizeof(src)) == 0)))
     {
        memset(cells, 0, count * sizeof(Termcell));
        return;
     }

   termpty_cell_fill(ty, &src, cells, count);
}


void
termpty_text_scroll(Termpty *ty)
{
   Termcell *cells = NULL;
   int start_y = 0, end_y = ty->h - 1;

   start_y = ty->termstate.top_margin;
   if (ty->termstate.bottom_margin != 0)
     end_y = ty->termstate.bottom_margin - 1;
   if (!(ty->termstate.top_margin || ty->termstate.bottom_margin ||
         ty->termstate.left_margin || ty->termstate.right_margin) &&
       (!ty->altbuf))
     termpty_text_save_top(ty, &(TERMPTY_SCREEN(ty, 0, 0)), ty->w);

   termio_scroll(ty->obj, -1, start_y, end_y);
   DBG("... scroll!!!!! [%i->%i]", start_y, end_y);

   if ((start_y == 0 && end_y == ty->h - 1) &&
       (ty->termstate.left_margin == 0) &&
       (ty->termstate.right_margin == 0))
     {
        // screen is a circular buffer now
        cells = &(ty->screen[ty->circular_offset * ty->w]);
        termpty_cells_clear(ty, cells, ty->w);

        ty->circular_offset++;
        if (ty->circular_offset >= ty->h)
          ty->circular_offset = 0;
     }
   else
     {
        int x = ty->termstate.left_margin;
        int w = ty->w - x;
        int y;

        if (ty->termstate.right_margin)
          w = ty->termstate.right_margin - x;

        /* Each middle row's references are added and dropped once: the
         * net is the top row's dropped and the bottom row's doubled. */
        cells = &(TERMPTY_SCREEN(ty, x, end_y));
        if (EINA_UNLIKELY((ty->hl.size != 0) || (ty->block.blocks)))
          termpty_cells_copy_refs(ty, cells, &(TERMPTY_SCREEN(ty, x, start_y)),
                                  w);
        for (y = start_y; y < end_y; y++)
          {
             Termcell *cells2;

             cells = &(TERMPTY_SCREEN(ty, x, (y + 1)));
             cells2 = &(TERMPTY_SCREEN(ty, x, y));
             memcpy(cells2, cells, w * sizeof(Termcell));
          }
        termpty_cells_clear(ty, cells, w);
     }
}

void
termpty_text_scroll_rev(Termpty *ty)
{
   Termcell *cells;
   int start_y = ty->termstate.top_margin, end_y = ty->h - 1;

   if (ty->termstate.bottom_margin != 0)
     end_y = ty->termstate.bottom_margin - 1;
   DBG("... scroll rev!!!!! [%i->%i]", start_y, end_y);
   termio_scroll(ty->obj, 1, start_y, end_y);

   if ((start_y == 0 && end_y == (ty->h - 1)) &&
       (ty->termstate.left_margin == 0) &&
       (ty->termstate.right_margin == 0))
     {
        // screen is a circular buffer now
        ty->circular_offset--;
        if (ty->circular_offset < 0)
          ty->circular_offset = ty->h - 1;

        cells = &(ty->screen[ty->circular_offset * ty->w]);
        termpty_cells_clear(ty, cells, ty->w);
     }
   else
     {
        int x = ty->termstate.left_margin;
        int w = ty->w - x;
        int y;

        if (ty->termstate.right_margin)
          w = ty->termstate.right_margin - x;

        /* As in termpty_text_scroll(), upside down. */
        cells = &(TERMPTY_SCREEN(ty, x, end_y));
        if (EINA_UNLIKELY((ty->hl.size != 0) || (ty->block.blocks)))
          termpty_cells_copy_refs(ty, &(TERMPTY_SCREEN(ty, x, start_y)), cells,
                                  w);
        for (y = end_y; y > start_y; y--)
          {
             Termcell *cells2;

             cells = &(TERMPTY_SCREEN(ty, x, (y - 1)));
             cells2 = &(TERMPTY_SCREEN(ty, x, y));
             memcpy(cells2, cells, w * sizeof(Termcell));
          }
        termpty_cells_clear(ty, cells, w);
     }
}

/* The rows and columns of the scroll region. Returns EINA_FALSE when it is
 * the whole screen, which scrolls by rotating the circular buffer. */
static Eina_Bool
_scroll_region_get(const Termpty *ty, int *start_y, int *end_y,
                   int *x, int *w)
{
   *start_y = ty->termstate.top_margin;
   *end_y = ty->h - 1;
   if (ty->termstate.bottom_margin != 0)
     *end_y = ty->termstate.bottom_margin - 1;
   *x = ty->termstate.left_margin;
   *w = ty->w - *x;
   if (ty->termstate.right_margin)
     *w = ty->termstate.right_margin - *x;
   return !((*start_y == 0) && (*end_y == ty->h - 1) &&
            (ty->termstate.left_margin == 0) &&
            (ty->termstate.right_margin == 0));
}

/* As n termpty_text_scroll(ty), moving each row of a region
 * once rather than n times. */
void
termpty_text_scroll_lines(Termpty *ty, int n)
{
   int start_y, end_y, x, w, y, i, kept;

   if ((n <= 1) || !_scroll_region_get(ty, &start_y, &end_y, &x, &w))
     {
        for (i = 0; i < n; i++)
          termpty_text_scroll(ty);
        return;
     }
   for (i = 0; i < n; i++)
     termio_scroll(ty->obj, -1, start_y, end_y);

   n = MIN(n, end_y - start_y + 1);
   kept = end_y - start_y + 1 - n;
   /* The n top rows lose their references and the n bottom ones gain a
    * second, dropped when they are cleared. A row both lost and gained
    * gains first, for no block to be freed in between. */
   if ((kept > 0) && EINA_UNLIKELY((ty->hl.size != 0) || (ty->block.blocks)))
     for (i = 0; i < n; i++)
       termpty_cells_copy_refs(ty, &(TERMPTY_SCREEN(ty, x, start_y + kept + i)),
                               &(TERMPTY_SCREEN(ty, x, start_y + i)), w);
   for (y = start_y; y < start_y + kept; y++)
     memcpy(&(TERMPTY_SCREEN(ty, x, y)), &(TERMPTY_SCREEN(ty, x, y + n)),
            w * sizeof(Termcell));
   for (; y <= end_y; y++)
     termpty_cells_clear(ty, &(TERMPTY_SCREEN(ty, x, y)), w);
}

/* As n termpty_text_scroll_rev(ty). */
void
termpty_text_scroll_rev_lines(Termpty *ty, int n)
{
   int start_y, end_y, x, w, y, i, kept;

   if ((n <= 1) || !_scroll_region_get(ty, &start_y, &end_y, &x, &w))
     {
        for (i = 0; i < n; i++)
          termpty_text_scroll_rev(ty);
        return;
     }
   for (i = 0; i < n; i++)
     termio_scroll(ty->obj, 1, start_y, end_y);

   n = MIN(n, end_y - start_y + 1);
   kept = end_y - start_y + 1 - n;
   if ((kept > 0) && EINA_UNLIKELY((ty->hl.size != 0) || (ty->block.blocks)))
     for (i = n - 1; i >= 0; i--)
       termpty_cells_copy_refs(ty, &(TERMPTY_SCREEN(ty, x, start_y + i)),
                               &(TERMPTY_SCREEN(ty, x, start_y + kept + i)), w);
   for (y = end_y; y >= start_y + n; y--)
     memcpy(&(TERMPTY_SCREEN(ty, x, y)), &(TERMPTY_SCREEN(ty, x, y - n)),
            w * sizeof(Termcell));
   for (; y >= start_y; y--)
     termpty_cells_clear(ty, &(TERMPTY_SCREEN(ty, x, y)), w);
}

void
termpty_text_scroll_test(Termpty *ty)
{
   int e = ty->h;

   if (ty->termstate.bottom_margin != 0)
     e = ty->termstate.bottom_margin;

   if (ty->cursor_state.cy == e)
     {
        /* Stepped off the bottom of the scrolling region: scroll it. */
        termpty_text_scroll(ty);
        ty->cursor_state.cy = e - 1;
     }
   else if (ty->cursor_state.cy >= ty->h)
     {
        /* Below the region already (the cursor sits under the bottom margin):
         * a line feed there just stays put, it does not scroll the region. */
        ty->cursor_state.cy = ty->h - 1;
     }
   else
     {
        return;
     }
   TERMPTY_RESTRICT_FIELD(ty->cursor_state.cy, 0, ty->h);
}

void
termpty_text_scroll_rev_test(Termpty *ty)
{
   int b = 0;

   if (ty->termstate.top_margin != 0)
     b = ty->termstate.top_margin;
   if (ty->cursor_state.cy < b)
     {
        termpty_text_scroll_rev(ty);
        ty->cursor_state.cy = b;
        TERMPTY_RESTRICT_FIELD(ty->cursor_state.cy, 0, ty->h);
     }
}

/* Advance the cursor by `offset` columns (1 for a normal codepoint, 2 for
 * a double-width one), honouring termstate.wrap the same way for any
 * offset. Shared by the main text-append loop and the VS16 retro-widen
 * block (offset == 1 there). */
static inline void
_cursor_advance(Termpty *ty, int offset, int max_right)
{
   ty->cursor_state.wrapnext = 0;
   if (ty->termstate.wrap)
     {
        if (EINA_UNLIKELY(ty->cursor_state.cx >= (max_right - offset)))
          ty->cursor_state.wrapnext = 1;
        else
          {
             ty->cursor_state.cx += offset;
             TERMPTY_RESTRICT_FIELD(ty->cursor_state.cx, 0, max_right);
          }
     }
   else
     {
        ty->cursor_state.cx += offset;
        if (ty->cursor_state.cx > (max_right - offset))
          ty->cursor_state.cx = max_right - offset;
        TERMPTY_RESTRICT_FIELD(ty->cursor_state.cx, 0, max_right);
     }
}

/* Pair `cell` (already marked att.dblwidth) with the zero-codepoint
 * partner cell that follows it, mirroring att. Shared by the main
 * text-append loop and the VS16 retro-widen block. */
static void
_dblwidth_pair(Termpty *ty, Termcell *cell, Termcell *partner)
{
   cell->att.newline = 0;
   termpty_cell_codepoint_att_fill(ty, 0, cell->att, partner, 1);
}

/* Whether a run of plain ASCII can take the bulk path. Fixed for the duration
 * of one text run, so answered once rather than per character.
 * combining_strike is re-checked per run since the general loop sets it. */
static Eina_Bool
_append_fast_ok(const Termpty *ty)
{
   /* Charset translation has to be the identity. */
   if ((ty->termstate.charsetch == '0') || (ty->termstate.charsetch == 'A'))
     return EINA_FALSE;
   if (ty->termstate.att.fraktur || ty->termstate.att.encircled)
     return EINA_FALSE;
   /* Autowrap off clamps the cursor instead of wrapping it, with different
    * enough semantics that it is not worth duplicating here. */
   if (!ty->termstate.wrap) return EINA_FALSE;
   /* A link on the incoming cells needs refcounting per run; rare enough that
    * the general loop can keep it. */
   if (ty->termstate.att.link_id) return EINA_FALSE;
   return EINA_TRUE;
}

/* Write 'n' cells of plain printable ASCII at the cursor. Everything the
 * general loop re-asks per character is constant across such a run, so it is
 * hoisted. The caller guarantees n <= max_right - cx, so the run cannot cross
 * the margin. */
static void
_append_ascii_run(Termpty *ty, Termcell *cells, const Eina_Unicode *cp, int n,
                  int max_right)
{
   Termatt att = ty->termstate.att;
   uint64_t att_lo;
   uint32_t att_hi;
   int cx = ty->cursor_state.cx;
   int k;

   _Static_assert(sizeof(Termatt) == sizeof(att_lo) + sizeof(att_hi),
                  "Termatt is copied as a 64 and a 32 bit word");

   /* Nothing in 0x20..0x7e is ever double width. */
   att.dblwidth = 0;
   /* Copied through two words held in registers: the compiler otherwise
    * clears the bit in att, on the stack, once per cell, and reads att back
    * as wider words in the same iteration. The CPU cannot forward a byte
    * store to a wider load, which then waits for it to reach the cache. */
   memcpy(&att_lo, &att, sizeof(att_lo));
   memcpy(&att_hi, (const unsigned char *)&att + sizeof(att_lo),
          sizeof(att_hi));

   for (k = 0; k < n; k++)
     {
        Termcell *dst = &cells[cx + k];

        HANDLE_BLOCK_CODEPOINT_OVERWRITE(ty, dst->codepoint, cp[k]);
        if (EINA_UNLIKELY(dst->att.link_id))
          term_link_refcount_dec(ty, dst->att.link_id, 1);
        dst->codepoint = cp[k];
        memcpy(&dst->att, &att_lo, sizeof(att_lo));
        memcpy((unsigned char *)&dst->att + sizeof(att_lo), &att_hi,
               sizeof(att_hi));
     }

   /* Recorded before the cursor moves, as the per-character path does. */
   ty->vs16_base_x = cx + n - 1;
   ty->vs16_base_y = ty->cursor_state.cy;

   /* As the per-character path leaves it: on the last cell written, with
    * wrapnext set once the margin is reached. */
   cx += n;
   if (cx >= max_right)
     {
        ty->cursor_state.cx = max_right - 1;
        ty->cursor_state.wrapnext = 1;
     }
   else
     {
        ty->cursor_state.cx = cx;
        ty->cursor_state.wrapnext = 0;
     }
}

/* After a screen's worth of lines, each line leaves the same state. */
int
termpty_text_repeat_count(const Termpty *ty, Eina_Unicode codepoint,
                          int count)
{
   Eina_Unicode g = _termpty_charset_trans(ty, codepoint);
   int cell_w = _termpty_is_dblwidth_get(ty, g, EINA_FALSE) ? 2 : 1;
   int right = ty->termstate.right_margin ? ty->termstate.right_margin : ty->w;
   int line_w = right - ty->termstate.left_margin;
   int per_line, settled;

   if (line_w < 1) line_w = 1;
   per_line = DIV_ROUND_UP(line_w, cell_w);
   settled = ty->w + (ty->h * per_line);
   if (count <= settled + per_line)
     return count;
   return settled + ((count - settled) % per_line);
}

/* Zero-width code points take no cell: they neither consume a pending wrap
 * nor shift the row in insert mode. U+0336 strikes the next character. */
static inline Eina_Bool
_zero_width_skip(Termpty *ty, Eina_Unicode g)
{
   if (EINA_LIKELY(!_termpty_is_zero_width_get(g)))
     return EINA_FALSE;
   if (EINA_UNLIKELY(g == 0x336))
     ty->termstate.combining_strike = 1;
   return EINA_TRUE;
}

void
termpty_text_append(Termpty *ty, const Eina_Unicode *codepoints, int len)
{
   termpty_text_append_known_ascii(ty, codepoints, len, 0);
}

void
termpty_text_append_known_ascii(Termpty *ty, const Eina_Unicode *codepoints,
                                int len, size_t plain_ascii_len)
{
   Termcell *cells;
   int i;
   int origin = ty->termstate.left_margin;
   Eina_Bool fast_ok = _append_fast_ok(ty);

   cells = &(TERMPTY_SCREEN(ty, 0, ty->cursor_state.cy));
   for (i = 0; i < len; i++)
     {
        int max_right = ty->w;
        Eina_Unicode g;
        Eina_Bool wrapped = EINA_FALSE;

        if (ty->termstate.right_margin &&
            (ty->cursor_state.cx < ty->termstate.right_margin))
          {
             max_right = ty->termstate.right_margin;
          }

        g = _termpty_charset_trans(ty, codepoints[i]);

        /* VARIATION SELECTOR-16: retro-widen the character that was just
         * written narrow, if (and only if) it is emoji-table-only (not in
         * the base wide table) and there is a valid, un-wrapped previous
         * write with room for the widened partner cell. This never causes
         * a wrap or scroll by itself, and must be handled *before* the
         * pending-wrapnext block below: if wrapnext is set there is by
         * definition no room to widen (the base char sits in the last
         * usable column), and consuming the pending wrap here would wrap
         * as a side effect of a mere presentation selector. See vs16-spec
         * for rationale (a codepoint + VS16 pair can straddle two
         * termpty_text_append() calls, so lookahead here is not
         * sufficient). */
        if (EINA_UNLIKELY(g == 0xfe0f) && ty->config->emoji_dbl_width)
          {
             /* Always consume the VS16 here without falling into the
              * pending-wrapnext / insert / generic-skip code below: a
              * pending wrapnext must be left untouched (no wrap, no
              * scroll) if we cannot widen. The recorded position is the
              * whole guard: any cursor move since the last text write
              * (DECSTBM, DECSLRM, DECOM, HT, DECRC, ...) lands vs16_base_x/y
              * somewhere that no longer matches cx-1/cy, so those paths
              * need no explicit invalidation here. */
             if (!ty->cursor_state.wrapnext &&
                 ty->cursor_state.cx >= 1 && ty->cursor_state.cx < max_right &&
                 ty->vs16_base_y == ty->cursor_state.cy &&
                 ty->vs16_base_x == ty->cursor_state.cx - 1)
               {
                  int pcx = ty->cursor_state.cx - 1;

                  if (!cells[pcx].att.dblwidth)
                    {
                       Eina_Unicode pg = cells[pcx].codepoint;
                       Eina_Bool emoji_only =
                          _termpty_is_wide_table(ty, pg, EINA_TRUE) &&
                          !_termpty_is_wide_table(ty, pg, EINA_FALSE);

                       if (emoji_only)
                         {
                            cells[pcx].att.dblwidth = 1;
                            _dblwidth_pair(ty, &cells[pcx],
                                           &cells[ty->cursor_state.cx]);
                            _cursor_advance(ty, 1, max_right);
                         }
                    }
               }
             continue;
          }

        if (ty->cursor_state.wrapnext)
          {
             if (_zero_width_skip(ty, g))
               continue;
             cells[max_right-1].att.autowrapped = 1;
             ty->cursor_state.wrapnext = 0;
             ty->cursor_state.cx = origin;
             ty->cursor_state.cy++;
             termpty_text_scroll_test(ty);
             cells = &(TERMPTY_SCREEN(ty, 0, ty->cursor_state.cy));
             wrapped = EINA_TRUE;
          }
        /* Not on an iteration that just wrapped: max_right was computed above
         * from the pre-wrap cursor, and a whole run written against that stale
         * value would sail past the right margin. */
        if (fast_ok && !wrapped && !ty->termstate.combining_strike &&
            (codepoints[i] >= 0x20) && (codepoints[i] < 0x7f))
          {
             int avail = max_right - ty->cursor_state.cx;

             if (avail > 0)
               {
                  size_t run = ((size_t)i < plain_ascii_len)
                     ? plain_ascii_len - (size_t)i
                     : simd_scan_plain_ascii_u32(codepoints + i,
                                                 (size_t)MIN(len - i, avail));

                  if (run > (size_t)avail) run = (size_t)avail;
                  if (run >= 2)
                    {
                       /* one shift for the run, as many as it has cells */
                       if (ty->termstate.insert)
                         TERMPTY_CELL_MOVE(ty, &(cells[ty->cursor_state.cx]),
                                           &(cells[ty->cursor_state.cx + run]),
                                           avail - (int)run);
                       _append_ascii_run(ty, cells, codepoints + i, (int)run,
                                         max_right);
                       i += (int)run - 1;
                       continue;
                    }
               }
          }

        if (_zero_width_skip(ty, g))
          continue;

        if (ty->termstate.insert && (ty->cursor_state.cx < max_right - 1))
          TERMPTY_CELL_MOVE(ty, &(cells[ty->cursor_state.cx]),
                            &(cells[ty->cursor_state.cx + 1]),
                            max_right - 1 - ty->cursor_state.cx);

        termpty_cell_codepoint_att_fill(ty, g, ty->termstate.att,
                                        &(cells[ty->cursor_state.cx]), 1);
        if (EINA_UNLIKELY(ty->termstate.combining_strike))
          {
             ty->termstate.combining_strike = 0;
             cells[ty->cursor_state.cx].att.strike = 1;
          }

        /* Always written narrow here: emoji-table-only codepoints are
         * retro-widened above when/if a following U+FE0F arrives. Genuine
         * wide characters (base table) are unaffected. */
        cells[ty->cursor_state.cx].att.dblwidth = _termpty_is_dblwidth_get(ty, g, EINA_FALSE);
        if (EINA_UNLIKELY((cells[ty->cursor_state.cx].att.dblwidth) && (ty->cursor_state.cx < (max_right - 1))))
          {
             _dblwidth_pair(ty, &cells[ty->cursor_state.cx],
                            &cells[ty->cursor_state.cx + 1]);
          }

        /* Record the cell just written before advancing the cursor: this
         * is the position the VS16 retro-widen guard above checks against. */
        ty->vs16_base_x = ty->cursor_state.cx;
        ty->vs16_base_y = ty->cursor_state.cy;

        {
           unsigned char offset = (cells[ty->cursor_state.cx].att.dblwidth) ? 2 : 1;
           _cursor_advance(ty, offset, max_right);
        }
     }
}

void
termpty_clear_line(Termpty *ty, Termpty_Clear mode, int limit)
{
   Termcell *cells;
   int n = 0;
   Evas_Coord x = 0, y = ty->cursor_state.cy;

   assert (y >= 0 && y < ty->h);

   switch (mode)
     {
      case TERMPTY_CLR_END:
        n = ty->w - ty->cursor_state.cx;
        x = ty->cursor_state.cx;
        break;
      case TERMPTY_CLR_BEGIN:
        n = ty->cursor_state.cx + 1;
        break;
      case TERMPTY_CLR_ALL:
        n = ty->w;
        break;
      default:
        return;
     }
   cells = &(TERMPTY_SCREEN(ty, x, y));
   if (n > limit)
     n = limit;
   termpty_cells_clear(ty, cells, n);
}

void
termpty_clear_tabs_on_screen(Termpty *ty)
{
   if (ty->tabs)
     {
        memset(ty->tabs, 0,
               DIV_ROUND_UP(ty->w, sizeof(unsigned int) * 8u)
               * sizeof(unsigned int));
     }
}

void
termpty_clear_screen(Termpty *ty, Termpty_Clear mode)
{
   Termcell *cells;

   switch (mode)
     {
      case TERMPTY_CLR_END:
        termpty_clear_line(ty, mode, ty->w);
        if (ty->cursor_state.cy < (ty->h - 1))
          {
             int l = ty->h - (ty->cursor_state.cy + 1);

             while (l)
               {
                  cells = &(TERMPTY_SCREEN(ty, 0, (ty->cursor_state.cy + l)));
                  termpty_cells_clear(ty, cells, ty->w);
                  l--;
               }
          }
        break;
      case TERMPTY_CLR_BEGIN:
        if (ty->cursor_state.cy > 0)
          {
             // First clear from circular > height, then from 0 to circular
             int y = ty->cursor_state.cy + ty->circular_offset;

             cells = &(TERMPTY_SCREEN(ty, 0, 0));

             if (y < ty->h)
               {
                  termpty_cells_clear(ty, cells, ty->w * ty->cursor_state.cy);
               }
             else
               {
                  int yt = y % ty->h;
                  int yb = ty->h - ty->circular_offset;

                  termpty_cells_clear(ty, cells, ty->w * yb);
                  termpty_cells_clear(ty, ty->screen, ty->w * yt);
               }
          }
        termpty_clear_line(ty, mode, ty->w);
        break;
      case TERMPTY_CLR_ALL:
        ty->circular_offset = 0;
        termpty_cells_clear(ty, ty->screen, ty->w * ty->h);
        if (ty->cb.cancel_sel.func)
          ty->cb.cancel_sel.func(ty->cb.cancel_sel.data);
        break;
      default:
        break;
     }
}

void
termpty_clear_all(Termpty *ty)
{
   if (!ty->screen) return;
   termpty_cell_fill(ty, NULL, ty->screen, ty->w * ty->h);
}

void
termpty_reset_att(Termatt *att)
{
   att->fg = COL_DEF;
   att->fgrgb = 0;
   att->bg = COL_DEF;
   att->bgrgb = 0;
   att->bold = 0;
   att->faint = 0;
   att->italic = 0;
   att->dblwidth = 0;
   att->underline = 0;
   att->blink = 0;
   att->blink2 = 0;
   att->inverse = 0;
   att->invisible = 0;
   att->strike = 0;
   att->fg256 = 0;
   att->bg256 = 0;
   att->fgintense = 0;
   att->bgintense = 0;
   att->autowrapped = 0;
   att->newline = 0;
   att->fraktur = 0;
   att->framed = 0;
   att->encircled = 0;
   att->overlined = 0;
   att->tab_inserted = 0;
   att->tab_last = 0;
}

unsigned int
termpty_kitty_kbd_flags_get(const Termpty *ty)
{
   const Termpty_Kitty_Kbd *kk = &ty->kitty_kbd[ty->altbuf];

   if (!kk->depth)
     return 0;
   return kk->flags[kk->depth - 1];
}

static Termpty_Kitty_Kbd *
_kitty_kbd_top_ensure(Termpty *ty)
{
   Termpty_Kitty_Kbd *kk = &ty->kitty_kbd[ty->altbuf];

   if (!kk->depth)
     {
        kk->flags[0] = 0;
        kk->depth = 1;
     }
   return kk;
}

void
termpty_kitty_kbd_set(Termpty *ty, unsigned int flags, int mode)
{
   Termpty_Kitty_Kbd *kk;
   uint8_t *top;

   if ((mode < 1) || (mode > 3))
     return;
   kk = _kitty_kbd_top_ensure(ty);
   top = &kk->flags[kk->depth - 1];
   if (mode == 1)
     *top = flags;
   else if (mode == 2)
     *top |= flags;
   else
     *top &= ~flags;
}

void
termpty_kitty_kbd_push(Termpty *ty, unsigned int flags)
{
   Termpty_Kitty_Kbd *kk = _kitty_kbd_top_ensure(ty);

   if (kk->depth == TERMPTY_KITTY_KBD_STACK_SIZE)
     {
        memmove(kk->flags, kk->flags + 1, TERMPTY_KITTY_KBD_STACK_SIZE - 1);
        kk->depth--;
     }
   kk->flags[kk->depth++] = flags;
}

void
termpty_kitty_kbd_pop(Termpty *ty, unsigned int count)
{
   Termpty_Kitty_Kbd *kk = &ty->kitty_kbd[ty->altbuf];

   kk->depth = (count >= kk->depth) ? 0 : kk->depth - count;
}

void
termpty_kitty_kbd_reset(Termpty *ty)
{
   memset(ty->kitty_kbd, 0, sizeof(ty->kitty_kbd));
}

void
termpty_soft_reset_state(Termpty *ty)
{
   int i;
   Config *config = NULL;

   if (ty->obj)
     config = termio_config_get(ty->obj);

   ty->termstate.top_margin = 0;
   ty->termstate.bottom_margin = 0;
   ty->termstate.left_margin = 0;
   ty->termstate.right_margin = 0;
   ty->termstate.lr_margins = 0;
   ty->termstate.had_cr_x = 0;
   ty->termstate.had_cr_y = 0;
   ty->termstate.restrict_cursor = 0;
   termpty_reset_att(&(ty->termstate.att));
   term_link_free_if_unused(ty, ty->termstate.att.link_id);
   ty->termstate.att.link_id = 0;
   ty->termstate.charset = 0;
   ty->termstate.charsetch = 'B';
   ty->termstate.chset[0] = 'B';
   ty->termstate.chset[1] = 'B';
   ty->termstate.chset[2] = 'B';
   ty->termstate.chset[3] = 'B';
   ty->termstate.multibyte = 0;
   ty->termstate.alt_kp = 0;
   ty->termstate.numlock_mode = 1;
   ty->termstate.insert = 0;
   ty->termstate.appcursor = 0;
   ty->termstate.wrap = 1;
   ty->cursor_state.wrapnext = 0;
   ty->vs16_base_x = -1;
   ty->vs16_base_y = -1;
   ty->termstate.crlf = 0;
   ty->termstate.send_bs = 0;
   ty->termstate.reverse = 0;
   ty->termstate.no_autorepeat = 0;
   ty->termstate.kbd_lock = 0;
   ty->termstate.cjk_ambiguous_wide = 0;
   ty->termstate.hide_cursor = 0;
   ty->termstate.sace_rectangular = 0;
   ty->termstate.esc_keycode = 0;
   ty->termstate.alternate_esc = 0;
   memset(ty->termstate.xmod, 0, sizeof(ty->termstate.xmod));
   ty->mouse_mode = MOUSE_OFF;
   ty->mouse_ext = MOUSE_EXT_NONE;
   ty->bracketed_paste = 0;
   termpty_kitty_kbd_reset(ty);
   termpty_sync_output_reset(ty);

   termio_reset_main_colors(ty->obj);
   termio_palette_reset(ty->obj);
   termpty_clear_tabs_on_screen(ty);
   for (i = 0; i < ty->w; i += TAB_WIDTH)
     {
        TAB_SET(ty, i);
     }
   if (config && ty->obj)
     termio_set_cursor_shape(ty->obj, config->cursor_shape);
}

void
termpty_pointer_shape_reset(Termpty *ty)
{
   if (!ty->prop.pointer)
     return;
   eina_stringshare_replace(&ty->prop.pointer, NULL);
   if (ty->cb.set_pointer.func)
     ty->cb.set_pointer.func(ty->cb.set_pointer.data);
}

void
termpty_reset_state(Termpty *ty)
{
   termpty_soft_reset_state(ty);
   /* RIS restores the built-in default: alternate scroll on, as it has
    * always been. DECSTR (soft reset) leaves the application's setting. */
   ty->termstate.alternate_scroll = 1;
   /* RIS drops the pointer shape a program may have set; DECSTR does not */
   termpty_pointer_shape_reset(ty);
   ty->color_scheme_reporting = 0;
   ty->in_band_resize = 0;
   ty->cursor_state.cx = 0;
   ty->cursor_state.cy = 0;
   termpty_clear_backlog(ty);
   termpty_progress_reset(ty);
   /* RIS restarts the XTSAVE/XTRESTORE cache at the defaults; DECSTR does not */
   termpty_xtsave_reset(ty);
}

void
termpty_cursor_copy(Termpty *ty, Eina_Bool save)
{
   if (save)
     {
        ty->cursor_save[ty->altbuf] = ty->cursor_state;
     }
   else
     {
        ty->cursor_state = ty->cursor_save[ty->altbuf];
        TERMPTY_RESTRICT_FIELD(ty->cursor_state.cx, 0, ty->w);
        TERMPTY_RESTRICT_FIELD(ty->cursor_state.cy, 0, ty->h);
     }
}


/* The live screen row, not the one a synchronized update shows. A backlog
 * row is only read: getting it writeable would tell the store its page
 * was written to. */
static Eina_Bool
_row_autowrapped(Termpty *ty, int y)
{
   ssize_t wlen = 0;
   const Termcell *cells;

   if (y >= 0)
     cells = termpty_cellrow_get_writeable(ty, y, &wlen);
   else
     cells = termpty_cellrow_get(ty, y, &wlen);
   return cells && (wlen > 0) && cells[wlen - 1].att.autowrapped;
}

void
termpty_move_cursor(Termpty *ty, int cx, int cy)
{
   int cur_cx = ty->cursor_state.cx;
   int cur_cy = ty->cursor_state.cy;
   int n_to_down = 0;
   int n_to_right = 0;

   /* move Up or Down */
   while (cur_cy != cy)
     {
        if (cur_cy < cy)
          {
             /* go down */
             if (_row_autowrapped(ty, cur_cy))
               {
                  n_to_right += ty->w;
               }
             else
               {
                  n_to_down++;
               }
             cur_cy++;
          }
        else
          {
             /* go up */
             if (_row_autowrapped(ty, cur_cy - 1))
               {
                  n_to_right -= ty->w;
               }
             else
               {
                  n_to_down--;
               }
             cur_cy--;
          }
     }

   n_to_right += cx - cur_cx;

   /* right */
   for (; n_to_right > 0; n_to_right--)
     termpty_write(ty, "\033[C", strlen("\033[C"));
   /* left */
   for (; n_to_right < 0; n_to_right++)
     termpty_write(ty, "\033[D", strlen("\033[D"));

   /* down*/
   for (; n_to_down > 0; n_to_down--)
     termpty_write(ty, "\033[B", strlen("\033[B"));
   /* up */
   for (; n_to_down < 0; n_to_down++)
     termpty_write(ty, "\033[A", strlen("\033[A"));

}
