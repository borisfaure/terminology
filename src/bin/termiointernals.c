#include "private.h"

#include <Elementary.h>

#include "termio.h"
#include "miniview.h"
#include "termpty.h"
#include "backlog.h"
#include "termptydbl.h"
#include "termptyops.h"
#include "termiointernals.h"
#include "colors.h"
#include "utf8.h"
#if defined(BINARY_TYTEST) || defined(ENABLE_TEST_UI)
#include "tytest.h"
#endif
#if defined(BINARY_TYTEST)
#include <assert.h>
#include "tytest_common.h"
#endif

/* {{{ Selection */

void
termio_selection_get(Termio *sd,
                     int c1x, int c1y, int c2x, int c2y,
                     struct ty_sb *sb,
                     Eina_Bool rtrim)
{
   int x, y;

#define SB_ADD(STR, LEN) do {         \
     if (ty_sb_add(sb, STR, LEN) < 0) \
       goto err;                      \
} while (0)

#define RTRIM() do {                  \
     if (rtrim)                       \
       ty_sb_spaces_rtrim(sb);        \
} while (0)

   for (y = c1y; y <= c2y; y++)
     {
        const Termcell *cells;
        ssize_t w;
        int last0, v, start_x, end_x;

        w = 0;
        last0 = -1;
        cells = termpty_cellrow_get(sd->pty, y, &w);
        if (!cells || !w)
          {
             SB_ADD("\n", 1);
             continue;
          }

        /* Define how much needs to be read on that line */
        if (w > sd->grid.w)
          w = sd->grid.w;
        if (y == c1y && c1x >= w)
          {
             RTRIM();
             SB_ADD("\n", 1);
             continue;
          }
        start_x = c1x;
        end_x = (c2x >= w) ? w - 1 : c2x;
        if (c1y != c2y)
          {
             if (y == c1y)
               end_x = w - 1;
             else if (y == c2y)
               start_x = 0;
             else
               {
                  start_x = 0;
                  end_x = w - 1;
               }
          }

        for (x = start_x; x <= end_x; x++)
          {
             if ((cells[x].codepoint == 0) && (cells[x].att.dblwidth))
               {
                  if (x < end_x)
                    x++;
                  else
                    break;
               }
             if (x >= w)
               break;
             if (cells[x].att.tab_inserted)
               {
                  /* There was a tab inserted.
                   * Only output it if there were spaces/empty cells "below"
                   */
                  Eina_Bool is_tab = EINA_TRUE;
                  while ((is_tab) && (x < end_x))
                    {
                       if (((cells[x].codepoint == 0) ||
                            (cells[x].att.invisible == 1) ||
                            (cells[x].codepoint == ' ')))
                         {
                              x++;
                         }
                       else
                         {
                            is_tab = EINA_FALSE;
                         }
                       if (cells[x].att.tab_last)
                         {
                            SB_ADD("\t", 1);
                            if (is_tab)
                              {
                                 x++;
                                 is_tab = EINA_FALSE;
                              }
                            break;
                         }
                    }
               }
             if (cells[x].att.newline)
               {
                  last0 = -1;
                  if ((y != c2y) || (x != end_x))
                    {
                       RTRIM();
                       SB_ADD("\n", 1);
                    }
                  break;
               }
             else if (cells[x].codepoint == 0)
               {
                  /* empty cell, track it to know whether to replace with
                   * spaces */
                  if (last0 < 0)
                    last0 = x;
               }
             else
               {
                  char txt[8];
                  int txtlen;

                  if (last0 >= 0)
                    {
                       v = x - last0 - 1;
                       last0 = -1;
                       while (v >= 0)
                         {
                            SB_ADD(" ", 1);
                            v--;
                         }
                    }
                  txtlen = codepoint_to_utf8(cells[x].codepoint, txt);
                  if (txtlen > 0)
                    SB_ADD(txt, txtlen);
                  if ((x == (w - 1)) &&
                      ((x != c2x) || (y != c2y)))
                    {
                       if (!cells[x].att.autowrapped)
                         {
                            RTRIM();
                            SB_ADD("\n", 1);
                         }
                    }
               }
          }
        if (last0 >= 0)
          {
             /* line stop by empty cell, need to know whether to insert spaces
              * or just go to next line */
             if (y == c2y)
               {
                  Eina_Bool have_more = EINA_FALSE;

                  for (x = end_x + 1; x < w; x++)
                    {
                       if ((cells[x].codepoint == 0) &&
                           (cells[x].att.dblwidth))
                         {
                            if (x < (w - 1))
                              x++;
                            else
                              break;
                         }
                       if (((cells[x].codepoint != 0) &&
                            (cells[x].codepoint != ' ')) ||
                           (cells[x].att.newline))
                         {
                            have_more = EINA_TRUE;
                            break;
                         }
                    }
                  if (!have_more)
                    {
                       RTRIM();
                       SB_ADD("\n", 1);
                    }
                  else
                    {
                       for (x = last0; x <= end_x; x++)
                         {
                            if ((cells[x].codepoint == 0) &&
                                (cells[x].att.dblwidth))
                              {
                                 if (x < (w - 1))
                                   x++;
                                 else
                                   break;
                              }
                            if (x >= w)
                              break;
                            SB_ADD(" ", 1);
                         }
                    }
               }
             else
               {
                  RTRIM();
                  SB_ADD("\n", 1);
               }
          }
     }

   RTRIM();

   return;

err:
   ty_sb_free(sb);
#undef SB_ADD
#undef RTRIM
}


struct Codepoints_Buf {
   Eina_Unicode *codepoints;
   size_t len;
   size_t size;
};

static int
_codepoint_buf_append(struct Codepoints_Buf *buf,
                      Eina_Unicode u)
{
   if (EINA_UNLIKELY(buf->len == buf->size))
     {
        buf->size *= 2;
        Eina_Unicode *codepoints = realloc(buf->codepoints,
                                           buf->size * sizeof(Eina_Unicode));
        if (EINA_UNLIKELY(!codepoints))
          {
             free(buf->codepoints);
             buf->len = buf->size = 0;
             return -1;
          }
        buf->codepoints = codepoints;
     }
   buf->codepoints[buf->len++] = u;
   return 0;
}

static void
_sel_codepoints_get(const Termio *sd,
                    struct Codepoints_Buf *buf,
                    int c1x, int c1y, int c2x, int c2y)
{
   int x, y;

#define TRY(ACTION) do {               \
     if (EINA_UNLIKELY(ACTION < 0))    \
       {                               \
          return;                      \
       }                               \
} while (0)

   for (y = c1y; y <= c2y; y++)
     {
        const Termcell *cells;
        ssize_t w = 0;
        int start_x, end_x;

        cells = termpty_cellrow_get(sd->pty, y, &w);
        if (!cells || !w || (y == c1y && c1x >= w))
          {
             w = 0;
          }

        /* Compute @start_x, @end_x */
        start_x = c1x;
        end_x = c2x;
        if (c1y != c2y)
          {
             if (y == c1y)
               {
                  end_x = sd->grid.w - 1;
               }
             else if (y == c2y)
               {
                  start_x = 0;
               }
             else
               {
                  start_x = 0;
                  end_x = sd->grid.w - 1;
               }
          }
        /* Lookup every cell in that line */
        for (x = start_x; x <= end_x; x++)
          {
             if (x >= w)
               {
                  /* Selection outside of current line of "text" */
                  TRY(_codepoint_buf_append(buf, ' '));
               }
             else if (!cells || cells[x].codepoint == 0)
               {
                  TRY(_codepoint_buf_append(buf, ' '));
               }
             else
               {
                  TRY(_codepoint_buf_append(buf, cells[x].codepoint));
               }
          }
     }
}

static void
_sel_fill_in_codepoints_array(Termio *sd)
{
   int start_x = 0, start_y = 0, end_x = 0, end_y = 0;
   struct Codepoints_Buf buf = {
        .codepoints = NULL,
        .len = 0,
        .size = 256,
   };

   free(sd->pty->selection.codepoints);
   sd->pty->selection.codepoints = NULL;

   if (!sd->pty->selection.is_active)
     return;

   buf.codepoints = malloc(sizeof(Eina_Unicode) * buf.size);
   if (!buf.codepoints)
     return;

   start_x = sd->pty->selection.start.x;
   start_y = sd->pty->selection.start.y;
   end_x = sd->pty->selection.end.x;
   end_y = sd->pty->selection.end.y;

   if (!sd->pty->selection.is_top_to_bottom)
     {
        INT_SWAP(start_y, end_y);
        INT_SWAP(start_x, end_x);
     }

   if (sd->pty->selection.is_box)
     {
        int i;

        for (i = start_y; i <= end_y; i++)
          {
             _sel_codepoints_get(sd, &buf, start_x, i, end_x, i);
          }
     }
   else
     {
        _sel_codepoints_get(sd, &buf, start_x, start_y, end_x, end_y);
     }
   sd->pty->selection.codepoints = buf.codepoints;
}

const char *
termio_internal_get_selection(Termio *sd, size_t *lenp)
{
   int start_x = 0, start_y = 0, end_x = 0, end_y = 0;
   const char *s = NULL;
   size_t len = 0;

   EINA_SAFETY_ON_NULL_RETURN_VAL(sd, NULL);
   if (sd->pty->selection.is_active)
     {
        start_x = sd->pty->selection.start.x;
        start_y = sd->pty->selection.start.y;
        end_x = sd->pty->selection.end.x;
        end_y = sd->pty->selection.end.y;

        if (!sd->pty->selection.is_top_to_bottom)
          {
             INT_SWAP(start_y, end_y);
             INT_SWAP(start_x, end_x);
          }
     }
   else
     {
        if (sd->link.string)
          {
             len = strlen(sd->link.string);
             s = eina_stringshare_add_length(sd->link.string, len);
          }
        goto end;
     }

   if (sd->pty->selection.is_box)
     {
        int i;
        struct ty_sb sb = {.buf = NULL, .len = 0, .alloc = 0};
        char *tmp;

        for (i = start_y; i <= end_y; i++)
          {
             struct ty_sb isb = {.buf = NULL, .len = 0, .alloc = 0};
             termio_selection_get(sd, start_x, i, end_x, i,
                                  &isb, EINA_TRUE);

             if (isb.len)
               {
                  int res;
                  if (isb.buf[isb.len - 1] != '\n' && i != end_y)
                    {
                       res = ty_sb_add(&isb, "\n", 1);
                       if (res < 0)
                         {
                            ERR("failure to add newline to selection buffer");
                         }
                    }
                  res = ty_sb_add(&sb, isb.buf, isb.len);
                  if (res < 0)
                    {
                       ERR("failure to add %zd characters to selection buffer",
                           isb.len);
                    }
               }
             ty_sb_free(&isb);
          }
        len = sb.len;
        tmp = ty_sb_steal_buf(&sb);
        s = eina_stringshare_add_length(tmp, len);
        free(tmp);
        ty_sb_free(&sb);
     }
   else
     {
        struct ty_sb sb = {.buf = NULL, .len = 0, .alloc = 0};

        termio_selection_get(sd, start_x, start_y, end_x, end_y, &sb, EINA_TRUE);
        len = sb.len;

        s = eina_stringshare_add_length(sb.buf, len);
        ty_sb_free(&sb);
     }

end:
   *lenp = len;
   return s;
}

static void
_sel_line(Termio *sd, int cy)
{
   int x, y;
   ssize_t w = 0;
   const Termcell *cells;

   termio_sel_set(sd, EINA_TRUE);
   sd->pty->selection.makesel = EINA_FALSE;

   sd->pty->selection.start.x = 0;
   sd->pty->selection.start.y = cy;
   sd->pty->selection.end.x = sd->grid.w - 1;
   sd->pty->selection.end.y = cy;

   /* check lines above */
   y = cy;
   for (;;)
     {
        cells = termpty_cellrow_get(sd->pty, y - 1, &w);
        if (!cells || w <= 0 || !cells[w-1].att.autowrapped)
          break;
        y--;
     }
   sd->pty->selection.start.y = y;
   y = cy;

   /* check lines below */
   for (;;)
     {
        cells = termpty_cellrow_get(sd->pty, y, &w);
        if (!cells || !cells[w-1].att.autowrapped)
          {
             sd->pty->selection.end.x = w - 1;
             break;
          }
        y++;
     }
   /* Right trim */
   x = sd->pty->selection.end.x;
   while ((x > 0) && (cells != NULL) && ((cells[x].codepoint == 0) ||
                                         (cells[x].codepoint == ' ') ||
                                         (cells[x].att.newline)))
     {
        x--;
     }
   sd->pty->selection.end.x = x;
   sd->pty->selection.end.y = y;

   sd->pty->selection.by_line = EINA_TRUE;
   sd->pty->selection.is_top_to_bottom = EINA_TRUE;
}

static void
_sel_line_to(Termio *sd, int cy, Eina_Bool extend)
{
   int start_y, end_y, c_start_y, c_end_y,
       orig_y, orig_start_y, orig_end_y;

   EINA_SAFETY_ON_NULL_RETURN(sd);

   /* Only change the end position */
   orig_y = sd->pty->selection.orig.y;
   start_y = sd->pty->selection.start.y;
   end_y   = sd->pty->selection.end.y;

   if (!sd->pty->selection.is_top_to_bottom)
     INT_SWAP(start_y, end_y);

   _sel_line(sd, cy);
   c_start_y = sd->pty->selection.start.y;
   c_end_y   = sd->pty->selection.end.y;

   _sel_line(sd, orig_y);
   orig_start_y = sd->pty->selection.start.y;
   orig_end_y   = sd->pty->selection.end.y;

   if (sd->pty->selection.is_box)
     {
        if (extend)
          {
             if (start_y <= cy && cy <= end_y )
               {
                  start_y = MIN(c_start_y, orig_start_y);
                  end_y = MAX(c_end_y, orig_end_y);
               }
             else
               {
                  if (c_end_y > end_y)
                    {
                       orig_y = start_y;
                       end_y = c_end_y;
                    }
                  if (c_start_y < start_y)
                    {
                       orig_y = end_y;
                       start_y = c_start_y;
                    }
               }
             goto end;
          }
        else
          {
             start_y = MIN(c_start_y, orig_start_y);
             end_y = MAX(c_end_y, orig_end_y);
             goto end;
          }
     }
   else
     {
        if (c_start_y < start_y)
          {
             /* orig is at bottom */
             if (extend)
               {
                  orig_y = end_y;
               }
             sd->pty->selection.is_top_to_bottom = EINA_FALSE;
             end_y = c_start_y;
             start_y = orig_end_y;
          }
        else if (c_end_y > end_y)
          {
             if (extend)
               {
                  orig_y = start_y;
               }
             sd->pty->selection.is_top_to_bottom = EINA_TRUE;
             start_y = orig_start_y;
             end_y = c_end_y;
          }
        else
          {
             if (c_start_y < orig_start_y)
               {
                  sd->pty->selection.is_top_to_bottom = EINA_FALSE;
                  start_y = orig_end_y;
                  end_y = c_start_y;
               }
             else
               {
                  sd->pty->selection.is_top_to_bottom = EINA_TRUE;
                  start_y = orig_start_y;
                  end_y = c_end_y;
               }
          }
     }
end:
   sd->pty->selection.orig.y = orig_y;
   sd->pty->selection.start.y = start_y;
   sd->pty->selection.end.y = end_y;
   if (sd->pty->selection.is_top_to_bottom)
     {
        sd->pty->selection.start.x = 0;
        sd->pty->selection.end.x = sd->grid.w - 1;
     }
   else
     {
        sd->pty->selection.end.x = 0;
        sd->pty->selection.start.x = sd->grid.w - 1;
     }
}

__attribute__((const))
static Eina_Bool
_codepoint_is_wordsep(const Eina_Unicode g)
{
   if (g & 0x80000000)
     return EINA_TRUE;
   if (g <= '$')
     return EINA_TRUE;

   // http://en.wikipedia.org/wiki/Asterisk
   // http://en.wikipedia.org/wiki/Comma
   // http://en.wikipedia.org/wiki/Interpunct
   // http://en.wikipedia.org/wiki/Bracket
   switch (g)
     {
      case '\'': return EINA_TRUE;
      case '(': return EINA_TRUE;
      case ')': return EINA_TRUE;
      case '*': return EINA_TRUE;
      case ',': return EINA_TRUE;
      case ';': return EINA_TRUE;
      case '=': return EINA_TRUE;
      case '?': return EINA_TRUE;
      case '[': return EINA_TRUE;
      case '\\': return EINA_TRUE;
      case ']': return EINA_TRUE;
      case '^': return EINA_TRUE;
      case '`': return EINA_TRUE;
      case '{': return EINA_TRUE;
      case '|': return EINA_TRUE;
      case '}': return EINA_TRUE;
      case 0x00a0: return EINA_TRUE;
      case 0x00ab: return EINA_TRUE;
      case 0x00b7: return EINA_TRUE;
      case 0x00bb: return EINA_TRUE;
      case 0x0294: return EINA_TRUE;
      case 0x02bb: return EINA_TRUE;
      case 0x02bd: return EINA_TRUE;
      case 0x02d0: return EINA_TRUE;
      case 0x0312: return EINA_TRUE;
      case 0x0313: return EINA_TRUE;
      case 0x0314: return EINA_TRUE;
      case 0x0315: return EINA_TRUE;
      case 0x0326: return EINA_TRUE;
      case 0x0387: return EINA_TRUE;
      case 0x055d: return EINA_TRUE;
      case 0x055e: return EINA_TRUE;
      case 0x060c: return EINA_TRUE;
      case 0x061f: return EINA_TRUE;
      case 0x066d: return EINA_TRUE;
      case 0x07fb: return EINA_TRUE;
      case 0x1363: return EINA_TRUE;
      case 0x1367: return EINA_TRUE;
      case 0x14fe: return EINA_TRUE;
      case 0x1680: return EINA_TRUE;
      case 0x1802: return EINA_TRUE;
      case 0x1808: return EINA_TRUE;
      case 0x180e: return EINA_TRUE;
      case 0x2000: return EINA_TRUE;
      case 0x2001: return EINA_TRUE;
      case 0x2002: return EINA_TRUE;
      case 0x2003: return EINA_TRUE;
      case 0x2004: return EINA_TRUE;
      case 0x2005: return EINA_TRUE;
      case 0x2006: return EINA_TRUE;
      case 0x2007: return EINA_TRUE;
      case 0x2008: return EINA_TRUE;
      case 0x2009: return EINA_TRUE;
      case 0x200a: return EINA_TRUE;
      case 0x200b: return EINA_TRUE;
      case 0x2018: return EINA_TRUE;
      case 0x2019: return EINA_TRUE;
      case 0x201a: return EINA_TRUE;
      case 0x201b: return EINA_TRUE;
      case 0x201c: return EINA_TRUE;
      case 0x201d: return EINA_TRUE;
      case 0x201e: return EINA_TRUE;
      case 0x201f: return EINA_TRUE;
      case 0x2022: return EINA_TRUE;
      case 0x2027: return EINA_TRUE;
      case 0x202f: return EINA_TRUE;
      case 0x2039: return EINA_TRUE;
      case 0x203a: return EINA_TRUE;
      case 0x203b: return EINA_TRUE;
      case 0x203d: return EINA_TRUE;
      case 0x2047: return EINA_TRUE;
      case 0x2048: return EINA_TRUE;
      case 0x2049: return EINA_TRUE;
      case 0x204e: return EINA_TRUE;
      case 0x205f: return EINA_TRUE;
      case 0x2217: return EINA_TRUE;
      case 0x225f: return EINA_TRUE;
      case 0x2308: return EINA_TRUE;
      case 0x2309: return EINA_TRUE;
      case 0x2420: return EINA_TRUE;
      case 0x2422: return EINA_TRUE;
      case 0x2423: return EINA_TRUE;
      case 0x2722: return EINA_TRUE;
      case 0x2723: return EINA_TRUE;
      case 0x2724: return EINA_TRUE;
      case 0x2725: return EINA_TRUE;
      case 0x2731: return EINA_TRUE;
      case 0x2732: return EINA_TRUE;
      case 0x2733: return EINA_TRUE;
      case 0x273a: return EINA_TRUE;
      case 0x273b: return EINA_TRUE;
      case 0x273c: return EINA_TRUE;
      case 0x273d: return EINA_TRUE;
      case 0x2743: return EINA_TRUE;
      case 0x2749: return EINA_TRUE;
      case 0x274a: return EINA_TRUE;
      case 0x274b: return EINA_TRUE;
      case 0x2a7b: return EINA_TRUE;
      case 0x2a7c: return EINA_TRUE;
      case 0x2cfa: return EINA_TRUE;
      case 0x2e2e: return EINA_TRUE;
      case 0x3000: return EINA_TRUE;
      case 0x3001: return EINA_TRUE;
      case 0x3008: return EINA_TRUE;
      case 0x3009: return EINA_TRUE;
      case 0x300a: return EINA_TRUE;
      case 0x300b: return EINA_TRUE;
      case 0x300c: return EINA_TRUE;
      case 0x300d: return EINA_TRUE;
      case 0x300e: return EINA_TRUE;
      case 0x300f: return EINA_TRUE;
      case 0x3010: return EINA_TRUE;
      case 0x3011: return EINA_TRUE;
      case 0x301d: return EINA_TRUE;
      case 0x301e: return EINA_TRUE;
      case 0x301f: return EINA_TRUE;
      case 0x30fb: return EINA_TRUE;
      case 0xa60d: return EINA_TRUE;
      case 0xa60f: return EINA_TRUE;
      case 0xa6f5: return EINA_TRUE;
      case 0xe0a0: return EINA_TRUE;
      case 0xe0b0: return EINA_TRUE;
      case 0xe0b2: return EINA_TRUE;
      case 0xfe10: return EINA_TRUE;
      case 0xfe41: return EINA_TRUE;
      case 0xfe42: return EINA_TRUE;
      case 0xfe43: return EINA_TRUE;
      case 0xfe44: return EINA_TRUE;
      case 0xfe50: return EINA_TRUE;
      case 0xfe51: return EINA_TRUE;
      case 0xfe56: return EINA_TRUE;
      case 0xfe61: return EINA_TRUE;
      case 0xfe62: return EINA_TRUE;
      case 0xfe63: return EINA_TRUE;
      case 0xfeff: return EINA_TRUE;
      case 0xff02: return EINA_TRUE;
      case 0xff07: return EINA_TRUE;
      case 0xff08: return EINA_TRUE;
      case 0xff09: return EINA_TRUE;
      case 0xff0a: return EINA_TRUE;
      case 0xff0c: return EINA_TRUE;
      case 0xff1b: return EINA_TRUE;
      case 0xff1c: return EINA_TRUE;
      case 0xff1e: return EINA_TRUE;
      case 0xff1f: return EINA_TRUE;
      case 0xff3b: return EINA_TRUE;
      case 0xff3d: return EINA_TRUE;
      case 0xff5b: return EINA_TRUE;
      case 0xff5d: return EINA_TRUE;
      case 0xff62: return EINA_TRUE;
      case 0xff63: return EINA_TRUE;
      case 0xff64: return EINA_TRUE;
      case 0xff65: return EINA_TRUE;
      case 0xe002a: return EINA_TRUE;
     }

   return EINA_FALSE;
}

static Eina_Bool
_to_trim(Eina_Unicode codepoint, Eina_Bool right_trim)
{
   static const Eina_Unicode trim_chars[] =
     {
       ' ',
       ':',
       '<',
       '>',
       '.'
     };
   size_t i = 0, len;
   len = sizeof(trim_chars)/sizeof((trim_chars)[0]);
   if (right_trim)
     len--; /* do not right trim . */

   for (i = 0; i < len; i++)
     if (codepoint == trim_chars[i])
       return EINA_TRUE;
   return EINA_FALSE;
}

static void
_trim_sel_word(Termio *sd)
{
   Termpty *pty = sd->pty;
   const Termcell *cells;
   int start = 0, end = 0, y = 0;
   ssize_t w;

   /* 1st step: trim from the start */
   start = pty->selection.start.x;
   for (y = pty->selection.start.y;
        y <= pty->selection.end.y;
        y++)
     {
        cells = termpty_cellrow_get(pty, y, &w);
        if (!cells)
          return;

        while (start < w && _to_trim(cells[start].codepoint, EINA_TRUE))
          start++;

        if (start < w)
          break;

        start = 0;
     }
   /* check validy of the selection */
   if ((y > pty->selection.end.y) ||
       ((y == pty->selection.end.y) &&
        (start > pty->selection.end.x)))
     {
        termio_sel_set(sd, EINA_FALSE);
        return;
     }
   pty->selection.start.y = y;
   pty->selection.start.x = start;

   /* 2nd step: trim from the end */
   end = pty->selection.end.x;
   for (y = pty->selection.end.y;
        y >= pty->selection.start.y;
        y--)
     {
        cells = termpty_cellrow_get(pty, y, &w);
        if (!cells)
          return;

        if (end >= w) end = w - 1;
        while (end >= 0 && _to_trim(cells[end].codepoint, EINA_FALSE))
          end--;

        if (end >= 0)
          break;
     }
   if (end < 0)
     {
        return;
     }
   /* check validy of the selection */
   if ((y < pty->selection.start.y) ||
       ((y == pty->selection.start.y) &&
        (end < pty->selection.start.x)))
     {
        termio_sel_set(sd, EINA_FALSE);
        return;
     }
   pty->selection.end.x = end;
   pty->selection.end.y = y;
}

static void
_sel_word(Termio *sd, int cx, int cy)
{
   const Termcell *cells;
   int x, y;
   ssize_t w = 0;
   Eina_Bool done = EINA_FALSE;

   termio_sel_set(sd, EINA_TRUE);
   sd->pty->selection.makesel = EINA_TRUE;
   sd->pty->selection.orig.x = cx;
   sd->pty->selection.orig.y = cy;
   sd->pty->selection.start.x = cx;
   sd->pty->selection.start.y = cy;
   sd->pty->selection.end.x = cx;
   sd->pty->selection.end.y = cy;
   x = cx;
   y = cy;

   if (sd->link.string &&
       (sd->link.x1 <= cx) && (cx <= sd->link.x2) &&
       (sd->link.y1 <= cy) && (cy <= sd->link.y2))
     {
        sd->pty->selection.start.x = sd->link.x1;
        sd->pty->selection.start.y = sd->link.y1;
        sd->pty->selection.end.x = sd->link.x2;
        sd->pty->selection.end.y = sd->link.y2;
        goto end;
     }
   cells = termpty_cellrow_get(sd->pty, y, &w);
   if (!cells)
     {
        goto end;
     }
   if (x >= w)
     {
        x = w - 1;
     }

   /* To the left and up */
   do
     {
        for (; x >= 0; x--)
          {
             if ((cells[x].codepoint == 0) && (cells[x].att.dblwidth) &&
                 (x > 0))
               {
                  x--;
               }
             if (_codepoint_is_wordsep(cells[x].codepoint))
               {
                  done = EINA_TRUE;
                  break;
               }
             sd->pty->selection.start.x = x;
             sd->pty->selection.start.y = y;
          }
        if (!done)
          {
             const Termcell *old_cells = cells;
             size_t old_w = w;

             cells = termpty_cellrow_get(sd->pty, y - 1, &w);
             if ((!cells) || (w == 0) || (!cells[w-1].att.autowrapped))
               {
                  x = cx;
                  cells = old_cells;
                  w = old_w;
                  done = EINA_TRUE;
               }
             else
               {
                  y--;
                  x = w - 1;
               }
          }
     }
   while (!done);

   done = EINA_FALSE;
   if (cy != y)
     {
        y = cy;
        cells = termpty_cellrow_get(sd->pty, y, &w);
        if (!cells)
          {
             goto end;
          }
     }
   x = cx;

   /* To the right and down */
   do
     {
        for (; x < w; x++)
          {
             if ((cells[x].codepoint == 0) && (cells[x].att.dblwidth) &&
                 (x < (w - 1)))
               {
                  sd->pty->selection.end.x = x;
                  x++;
               }
             if (_codepoint_is_wordsep(cells[x].codepoint))
               {
                  done = EINA_TRUE;
                  break;
               }
             sd->pty->selection.end.x = x;
             sd->pty->selection.end.y = y;
          }
        if (!done)
          {
             if (!cells[w - 1].att.autowrapped)
               {
                  goto end;
               }
             y++;
             x = 0;
             cells = termpty_cellrow_get(sd->pty, y, &w);
             if (!cells)
               {
                  goto end;
               }
          }
     }
   while (!done);

  end:

   sd->pty->selection.by_word = EINA_TRUE;
   sd->pty->selection.is_top_to_bottom = EINA_TRUE;

   _trim_sel_word(sd);
}

static void
_sel_word_to(Termio *sd, int cx, int cy)
{
   int start_x, start_y, end_x, end_y, orig_x, orig_y,
       to_start_x, to_start_y, to_end_x, to_end_y,
       orig_start_x, orig_start_y, orig_end_y;

   EINA_SAFETY_ON_NULL_RETURN(sd);

   orig_x = sd->pty->selection.orig.x;
   orig_y = sd->pty->selection.orig.y;
   orig_start_x = start_x = sd->pty->selection.start.x;
   orig_start_y = start_y = sd->pty->selection.start.y;
   end_x   = sd->pty->selection.end.x;
   orig_end_y = end_y   = sd->pty->selection.end.y;

   if (!sd->pty->selection.is_top_to_bottom)
     {
        INT_SWAP(start_x, end_x);
        INT_SWAP(start_y, end_y);
     }

   _sel_word(sd, cx, cy);
   to_start_x = sd->pty->selection.start.x;
   to_start_y = sd->pty->selection.start.y;
   to_end_x   = sd->pty->selection.end.x;
   to_end_y   = sd->pty->selection.end.y;

   if (sd->pty->selection.is_box)
     {
        /* special case: kind of line selection */
        if (to_start_y != to_end_y)
          {
             start_x = 0;
             end_x = sd->grid.w - 1;
             if (start_y <= cy && cy <= end_y )
               {
                  start_y = MIN(to_start_y, orig_start_y);
                  end_y = MAX(to_end_y, orig_end_y);
               }
             else
               {
                  if (to_end_y > end_y)
                    {
                       orig_y = start_y;
                       end_y = to_end_y;
                    }
                  if (to_start_y < start_y)
                    {
                       orig_y = end_y;
                       start_y = to_start_y;
                    }
               }
             goto end;
          }
        if ((start_y <= cy && cy <= end_y ) &&
            (start_x <= cx && cx <= end_x ))
          {
             sd->pty->selection.is_top_to_bottom = EINA_TRUE;
             if (to_start_y < orig_y)
               {
                  start_y = to_start_y;
                  end_y = orig_y;
               }
             if (to_start_y >= orig_y)
               {
                  start_y = orig_y;
                  end_y = to_end_y;
               }
             if (to_start_x < orig_x)
               {
                  start_x = to_start_x;
                  end_x = orig_x;
               }
             if (to_start_x >= orig_x)
               {
                  start_x = orig_x;
                  end_x = to_end_x;
               }
          }
        else
          {
             if (to_end_x > end_x)
               {
                  orig_x = start_x;
                  end_x = to_end_x;
               }
             if (to_start_x < start_x)
               {
                  orig_x = end_x;
                  start_x = to_start_x;
               }
             if (to_end_y > end_y)
               {
                  orig_y = start_y;
                  end_y = to_end_y;
               }
             if (to_start_y < start_y)
               {
                  orig_y = end_y;
                  start_y = to_start_y;
               }
             end_x = MAX(to_end_x, end_x);
             start_y = MIN(to_start_y, start_y);
             end_y = MAX(to_end_y, end_y);
             sd->pty->selection.is_top_to_bottom = EINA_TRUE;
          }
     }
   else
     {
        sd->pty->selection.is_top_to_bottom = EINA_TRUE;
        /* Change start */
        if (to_start_y < start_y ||
            (to_start_y == start_y &&
             to_start_x <= start_x))
          {
             /* orig is at bottom */
             orig_x = end_x;
             orig_y = end_y;
             start_x = to_start_x;
             start_y = to_start_y;
          }
        /* change end */
        else if (to_end_y > end_y ||
                 (to_end_y == end_y && to_end_x >= end_x))
          {
             orig_x = start_x;
             orig_y = start_y;
             end_x = to_end_x;
             end_y = to_end_y;
          }
        else
          {
             /* within */
             if (to_start_y < orig_start_y ||
                 (to_start_y == orig_start_y && to_start_x <= orig_start_x))
               {
                  orig_x = start_x;
                  orig_y = start_y;
                  end_x = to_end_x;
                  end_y = to_end_y;
               }
             else
               {
                  sd->pty->selection.is_top_to_bottom = EINA_TRUE;
                  orig_x = end_x;
                  orig_y = end_y;
                  start_x = to_start_x;
                  start_y = to_start_y;
               }
          }
     }

end:
   sd->pty->selection.orig.x = orig_x;
   sd->pty->selection.orig.y = orig_y;
   sd->pty->selection.start.x = start_x;
   sd->pty->selection.start.y = start_y;
   sd->pty->selection.end.x = end_x;
   sd->pty->selection.end.y = end_y;
}

static void
_sel_to(Termio *sd, int cx, int cy, Eina_Bool extend)
{
   int start_x, start_y, end_x, end_y, orig_x, orig_y;

   EINA_SAFETY_ON_NULL_RETURN(sd);

   orig_x = sd->pty->selection.orig.x;
   orig_y = sd->pty->selection.orig.y;
   start_x = sd->pty->selection.start.x;
   start_y = sd->pty->selection.start.y;
   end_x   = sd->pty->selection.end.x;
   end_y   = sd->pty->selection.end.y;

   if (sd->pty->selection.is_box)
     {
        if (!sd->pty->selection.is_top_to_bottom)
          INT_SWAP(start_y, end_y);
        if (start_x > end_x)
          INT_SWAP(start_x, end_x);

        if (cy < start_y)
          {
             start_y = cy;
          }
        else if (cy > end_y)
          {
             end_y = cy;
          }
        else
          {
             start_y = orig_y;
             end_y = cy;
          }

        if (cx < start_x)
          {
             start_x = cx;
          }
        else if (cx > end_x)
          {
             end_x = cx;
          }
        else
          {
             start_x = orig_x;
             end_x = cx;
          }
        sd->pty->selection.is_top_to_bottom = (end_y > start_y);
        if (sd->pty->selection.is_top_to_bottom)
          {
             if (start_x > end_x)
               INT_SWAP(start_x, end_x);
          }
        else
          {
             if (start_x < end_x)
               INT_SWAP(start_x, end_x);
          }
     }
   else
     {
        if (!sd->pty->selection.is_top_to_bottom)
          {
             INT_SWAP(start_x, end_x);
             INT_SWAP(start_y, end_y);
          }
        if (cy < start_y ||
            (cy == start_y &&
             cx < start_x))
          {
             /* orig is at bottom */
             if (sd->pty->selection.is_top_to_bottom && extend)
               {
                  orig_x = end_x;
                  orig_y = end_y;
               }
             sd->pty->selection.is_top_to_bottom = EINA_FALSE;
          }
        else if (cy > end_y ||
                 (cy == end_y && cx >= end_x))
          {
             if (!sd->pty->selection.is_top_to_bottom && extend)
               {
                  orig_x = start_x;
                  orig_y = start_y;
               }
             sd->pty->selection.is_top_to_bottom = EINA_TRUE;
          }
        else
          {
             sd->pty->selection.is_top_to_bottom =
                (cy > orig_y) || (cy == orig_y && cx > orig_x);
          }
        start_x = orig_x;
        start_y = orig_y;
        end_x = cx;
        end_y = cy;
     }

   sd->pty->selection.orig.x = orig_x;
   sd->pty->selection.orig.y = orig_y;
   sd->pty->selection.start.x = start_x;
   sd->pty->selection.start.y = start_y;
   sd->pty->selection.end.x = end_x;
   sd->pty->selection.end.y = end_y;
}

static void
_selection_newline_extend_fix(Termio *sd)
{
   int start_x, start_y, end_x, end_y;
   ssize_t w;

   if ((sd->top_left) || (sd->bottom_right) || (sd->pty->selection.is_box))
     return;

   start_x = sd->pty->selection.start.x;
   start_y = sd->pty->selection.start.y;
   end_x   = sd->pty->selection.end.x;
   end_y   = sd->pty->selection.end.y;
   if (!sd->pty->selection.is_top_to_bottom)
     {
        INT_SWAP(start_y, end_y);
        INT_SWAP(start_x, end_x);
     }

   if ((end_y > start_y) ||
       ((end_y == start_y) &&
        (end_x >= start_x)))
     {
        /* going down/right */
        w = termpty_row_length(sd->pty, start_y);
        if (w < start_x)
          start_x = w;
        w = termpty_row_length(sd->pty, end_y);
        if (w <= end_x)
          end_x = sd->pty->w;
     }
   else
     {
        /* going up/left */
        w = termpty_row_length(sd->pty, end_y);
        if (w < end_x)
          end_x = w;
        w = termpty_row_length(sd->pty, start_y);
        if (w <= start_x)
          start_x = sd->pty->w;
     }

   if (!sd->pty->selection.is_top_to_bottom)
     {
        INT_SWAP(start_y, end_y);
        INT_SWAP(start_x, end_x);
     }
   sd->pty->selection.start.x = start_x;
   sd->pty->selection.start.y = start_y;
   sd->pty->selection.end.x = end_x;
   sd->pty->selection.end.y = end_y;
}

void
termio_selection_dbl_fix(Termio *sd)
{
   int start_x, start_y, end_x, end_y;
   ssize_t w = 0;
   const Termcell *cells;
   /* Only change the end position */

   EINA_SAFETY_ON_NULL_RETURN(sd);

   start_x = sd->pty->selection.start.x;
   start_y = sd->pty->selection.start.y;
   end_x   = sd->pty->selection.end.x;
   end_y   = sd->pty->selection.end.y;
   if (!sd->pty->selection.is_top_to_bottom)
     {
        INT_SWAP(start_y, end_y);
        INT_SWAP(start_x, end_x);
     }

   cells = termpty_cellrow_get(sd->pty, end_y - sd->scroll, &w);
   if (cells)
     {
        // if sel2 after sel1
        if ((end_y > start_y) ||
            ((end_y == start_y) &&
                (end_x >= start_x)))
          {
             if (end_x < (w - 1))
               {
                  if ((cells[end_x].codepoint != 0) &&
                      (cells[end_x].att.dblwidth))
                    end_x++;
               }
          }
        // else sel1 after sel 2
        else
          {
             if (end_x > 0)
               {
                  if ((cells[end_x].codepoint == 0) &&
                      (cells[end_x].att.dblwidth))
                    end_x--;
               }
          }
     }
   cells = termpty_cellrow_get(sd->pty, start_y - sd->scroll, &w);
   if (cells)
     {
        // if sel2 after sel1
        if ((end_y > start_y) ||
            ((end_y == start_y) &&
                (end_x >= start_x)))
          {
             if ((start_x > 0) && (start_x < w))
               {
                  if ((cells[start_x].codepoint == 0) &&
                      (cells[start_x].att.dblwidth))
                    start_x--;
               }
          }
        // else sel1 after sel 2
        else
          {
             if (start_x < (w - 1))
               {
                  if ((cells[start_x].codepoint != 0) &&
                      (cells[start_x].att.dblwidth))
                    start_x++;
               }
          }
     }

   if (!sd->pty->selection.is_top_to_bottom)
     {
        INT_SWAP(start_y, end_y);
        INT_SWAP(start_x, end_x);
     }
   sd->pty->selection.start.x = start_x;
   sd->pty->selection.start.y = start_y;
   sd->pty->selection.end.x = end_x;
   sd->pty->selection.end.y = end_y;
}

/* }}} */

static void
_handle_mouse_down_single_click(Termio *sd,
                                int cx, int cy,
                                Termio_Modifiers modifiers)
{
   sd->didclick = EINA_FALSE;
   /* SINGLE CLICK */
   if (sd->pty->selection.is_active &&
       (sd->top_left || sd->bottom_right))
     {
        /* stretch selection */
        int start_x, start_y, end_x, end_y;

        start_x = sd->pty->selection.start.x;
        start_y = sd->pty->selection.start.y;
        end_x   = sd->pty->selection.end.x;
        end_y   = sd->pty->selection.end.y;

        if (!sd->pty->selection.is_top_to_bottom)
          {
             INT_SWAP(start_y, end_y);
             INT_SWAP(start_x, end_x);
          }

        cy -= sd->scroll;

        sd->pty->selection.makesel = EINA_TRUE;

        if (sd->pty->selection.is_box)
          {
             if (end_x < start_x)
               INT_SWAP(end_x, start_x);
          }
        if (sd->top_left)
          {
             sd->pty->selection.orig.x = end_x;
             sd->pty->selection.orig.y = end_y;
             sd->pty->selection.is_top_to_bottom = EINA_FALSE;
          }
        else
          {
             /* sd->bottom_right */
             sd->pty->selection.orig.x = start_x;
             sd->pty->selection.orig.y = start_y;
             sd->pty->selection.is_top_to_bottom = EINA_TRUE;
          }

        sd->pty->selection.start.x = sd->pty->selection.orig.x;
        sd->pty->selection.start.y = sd->pty->selection.orig.y;
        sd->pty->selection.end.x = cx;
        sd->pty->selection.end.y = cy;
        termio_selection_dbl_fix(sd);
     }
   else if (!modifiers.shift && modifiers.alt && !sd->pty->selection.is_active
            && (sd->pty->mouse_mode == MOUSE_OFF))
     {
        /* move cursor to position */
        termpty_move_cursor(sd->pty, cx, cy);
     }
   else if (!modifiers.shift && !sd->pty->selection.is_active)
     {
        /* New selection */
        sd->moved = EINA_FALSE;
        termio_sel_set(sd, EINA_FALSE);
        sd->pty->selection.is_box = (modifiers.ctrl || modifiers.alt);
        sd->pty->selection.start.x = cx;
        sd->pty->selection.start.y = cy - sd->scroll;
        sd->pty->selection.orig.x = sd->pty->selection.start.x;
        sd->pty->selection.orig.y = sd->pty->selection.start.y;
        sd->pty->selection.end.x = cx;
        sd->pty->selection.end.y = cy - sd->scroll;
        sd->pty->selection.makesel = EINA_TRUE;
        sd->pty->selection.by_line = EINA_FALSE;
        sd->pty->selection.by_word = EINA_FALSE;
        termio_selection_dbl_fix(sd);
     }
   else if (modifiers.shift && sd->pty->selection.is_active)
     {
        /* let cb_up handle it */
        /* do nothing */
        return;
     }
   else if (modifiers.shift &&
            (time(NULL) - sd->pty->selection.last_click) <= 5)
     {
        sd->pty->selection.is_box = modifiers.ctrl;
        _sel_to(sd, cx, cy - sd->scroll, EINA_FALSE);
        sd->pty->selection.is_active = EINA_TRUE;
        termio_selection_dbl_fix(sd);
     }
   else
     {
        sd->pty->selection.is_box = modifiers.ctrl;
        sd->pty->selection.start.x = sd->pty->selection.end.x = cx;
        sd->pty->selection.orig.x = cx;
        sd->pty->selection.start.y = sd->pty->selection.end.y = cy - sd->scroll;
        sd->pty->selection.orig.y = cy - sd->scroll;
        sd->pty->selection.makesel = EINA_TRUE;
        sd->didclick = !sd->pty->selection.is_active;
        sd->pty->selection.is_active = EINA_FALSE;
        termio_sel_set(sd, EINA_FALSE);
     }
}

static Eina_Bool
_rep_mouse_down(Termio *sd, Evas_Event_Mouse_Down *ev,
                int cx, int cy, Termio_Modifiers modifiers)
{
   char buf[64];
   Eina_Bool ret = EINA_FALSE;
   int btn, meta;

   if (sd->pty->mouse_mode == MOUSE_OFF)
     return EINA_FALSE;
   if (!sd->mouse.button)
     {
        /* Need to remember the first button pressed for terminal handling */
        sd->mouse.button = ev->button;
     }

   btn = ev->button - 1;
   meta = (modifiers.alt &&
           (sd->pty->mouse_mode != MOUSE_X10)) ? 8 : 0;

   switch (sd->pty->mouse_ext)
     {
      case MOUSE_EXT_NONE:
           {
              if (btn > 2)
                btn = 0;
              buf[0] = 0x1b;
              buf[1] = '[';
              buf[2] = 'M';
              buf[3] = (btn | meta) + ' ';
              buf[4] = (cx > 94) ? ' ' : cx + 1 + ' ';
              buf[5] = (cy > 94) ? ' ' : cy + 1 + ' ';
              buf[6] = 0;
              termpty_write(sd->pty, buf, strlen(buf));
              ret = EINA_TRUE;
           }
        break;
      case MOUSE_EXT_UTF8: // ESC.[.M.BTN/FLGS.XUTF8.YUTF8
          {
             int v, i;

             if (btn > 2) btn = 0;
             buf[0] = 0x1b;
             buf[1] = '[';
             buf[2] = 'M';
             buf[3] = (btn | meta) + ' ';
             i = 4;
             v = cx + 1 + ' ';
             if (v <= 127) buf[i++] = v;
             else
               { // 14 bits for cx/cy - enough i think
                   buf[i++] = (char)(0xc0 + (v >> 6));
                   buf[i++] = (char)(0x80 + (v & 0x3f));
               }
             v = cy + 1 + ' ';
             if (v <= 127) buf[i++] = v;
             else
               { // 14 bits for cx/cy - enough i think
                   buf[i++] = (char)(0xc0 + (v >> 6));
                   buf[i++] = (char)(0x80 + (v & 0x3f));
               }
             buf[i] = 0;
             termpty_write(sd->pty, buf, strlen(buf));
             ret = EINA_TRUE;
          }
        break;
      case MOUSE_EXT_SGR: // ESC.[.<.NUM.;.NUM.;.NUM.M
          {
             if (btn > 2) btn = 0;
             snprintf(buf, sizeof(buf), "%c[<%i;%i;%iM", 0x1b,
                      (btn | meta), cx + 1, cy + 1);
             termpty_write(sd->pty, buf, strlen(buf));
             ret = EINA_TRUE;
          }
        break;
      case MOUSE_EXT_URXVT: // ESC.[.NUM.;.NUM.;.NUM.M
          {
             if (btn > 2) btn = 0;
             snprintf(buf, sizeof(buf), "%c[%i;%i;%iM", 0x1b,
                      (btn | meta) + ' ',
                      cx + 1, cy + 1);
             termpty_write(sd->pty, buf, strlen(buf));
             ret = EINA_TRUE;
          }
        break;
      default:
        break;
     }
   return ret;
}

void
termio_internal_mouse_down(Termio *sd,
                           Evas_Event_Mouse_Down *ev,
                           Termio_Modifiers modifiers)
{
   int cx, cy;

   termio_cursor_to_xy(sd, ev->canvas.x, ev->canvas.y, &cx, &cy);

   sd->mouse.cx = cx;
   sd->mouse.cy = cy;
   sd->mouse_selection_scroll_accum = 0.0;
   sd->mouse_selection_scroll_cells = 0;

   if ((ev->button == 3) && modifiers.ctrl)
     {
        termio_handle_right_click(ev, sd, cx, cy);
        return;
     }
   if (!modifiers.shift && !modifiers.ctrl)
     if (_rep_mouse_down(sd, ev, cx, cy, modifiers))
       {
           if (sd->pty->selection.is_active)
             {
                termio_sel_set(sd, EINA_FALSE);
                termio_smart_update_queue(sd);
             }
          return;
       }
   if (ev->button == 1)
     {
        sd->pty->selection.makesel = EINA_TRUE;
        if (ev->flags & EVAS_BUTTON_TRIPLE_CLICK)
          {
             if (modifiers.shift && sd->pty->selection.is_active)
               _sel_line_to(sd, cy - sd->scroll, EINA_TRUE);
             else
               _sel_line(sd, cy - sd->scroll);
             if (sd->pty->selection.is_active)
               {
                  termio_take_selection(sd->self, ELM_SEL_TYPE_PRIMARY);
               }
             sd->didclick = EINA_TRUE;
             _sel_fill_in_codepoints_array(sd);
          }
        else if (ev->flags & EVAS_BUTTON_DOUBLE_CLICK)
          {
             if (!sd->pty->selection.is_active && sd->didclick)
               {
                  sd->pty->selection.is_active = EINA_TRUE;
               }
             if (modifiers.shift && sd->pty->selection.is_active)
               {
                  _sel_word_to(sd, cx, cy - sd->scroll);
               }
             else
               {
                  _sel_word(sd, cx, cy - sd->scroll);
               }
             if (sd->pty->selection.is_active)
               {
                  if (!termio_take_selection(sd->self, ELM_SEL_TYPE_PRIMARY))
                    {
                       termio_sel_set(sd, EINA_FALSE);
                    }
               }
             sd->didclick = EINA_TRUE;
             _sel_fill_in_codepoints_array(sd);
          }
        else
          {
             _handle_mouse_down_single_click(sd, cx, cy, modifiers);
          }
        termio_smart_update_queue(sd);
     }
   else if (ev->button == 2)
     {
        termio_paste_selection(sd->self, ELM_SEL_TYPE_PRIMARY);
     }
   else if (ev->button == 3)
     {
        termio_handle_right_click(ev, sd, cx, cy);
     }
}

static Eina_Bool
_rep_mouse_up(Termio *sd, Evas_Event_Mouse_Up *ev,
              int cx, int cy, Termio_Modifiers modifiers)
{
   char buf[64];
   Eina_Bool ret = EINA_FALSE;
   int meta;

   if ((sd->pty->mouse_mode == MOUSE_OFF) ||
       (sd->pty->mouse_mode == MOUSE_X10))
     return EINA_FALSE;
   if (sd->mouse.button == ev->button)
     sd->mouse.button = 0;

   meta = (modifiers.alt) ? 8 : 0;

   switch (sd->pty->mouse_ext)
     {
      case MOUSE_EXT_NONE:
           {
             buf[0] = 0x1b;
             buf[1] = '[';
             buf[2] = 'M';
             buf[3] = (3 | meta) + ' ';
             buf[4] = (cx > 94) ? ' ' : cx + 1 + ' ';
             buf[5] = (cy > 94) ? ' ' : cy + 1 + ' ';
             buf[6] = 0;
             termpty_write(sd->pty, buf, strlen(buf));
             ret = EINA_TRUE;
          }
        break;
      case MOUSE_EXT_UTF8: // ESC.[.M.BTN/FLGS.XUTF8.YUTF8
          {
             int v, i;

             buf[0] = 0x1b;
             buf[1] = '[';
             buf[2] = 'M';
             buf[3] = (3 | meta) + ' ';
             i = 4;
             v = cx + 1 + ' ';
             if (v <= 127) buf[i++] = v;
             else
               { // 14 bits for cx/cy - enough i think
                   buf[i++] = (char)(0xc0 + (v >> 6));
                   buf[i++] = (char)(0x80 + (v & 0x3f));
               }
             v = cy + 1 + ' ';
             if (v <= 127) buf[i++] = v;
             else
               { // 14 bits for cx/cy - enough i think
                   buf[i++] = (char)(0xc0 + (v >> 6));
                   buf[i++] = (char)(0x80 + (v & 0x3f));
               }
             buf[i] = 0;
             termpty_write(sd->pty, buf, strlen(buf));
             ret = EINA_TRUE;
          }
        break;
      case MOUSE_EXT_SGR: // ESC.[.<.NUM.;.NUM.;.NUM.m
          {
             int btn = ev->button - 1;
             if (btn > 2) btn = 0;
             snprintf(buf, sizeof(buf), "%c[<%i;%i;%im", 0x1b,
                      (btn | meta), cx + 1, cy + 1);
             termpty_write(sd->pty, buf, strlen(buf));
             ret = EINA_TRUE;
          }
        break;
      case MOUSE_EXT_URXVT: // ESC.[.NUM.;.NUM.;.NUM.M
          {
             snprintf(buf, sizeof(buf), "%c[%i;%i;%iM", 0x1b,
                      (3 | meta) + ' ',
                      cx + 1, cy + 1);
             termpty_write(sd->pty, buf, strlen(buf));
             ret = EINA_TRUE;
          }
        break;
      default:
        break;
     }
   return ret;
}

static Eina_Bool
_rep_mouse_move(Termio *sd, int cx, int cy, Termio_Modifiers modifiers)
{
   char buf[64];
   Eina_Bool ret = EINA_FALSE;
   int btn;
   int meta = 0;

   if ((sd->pty->mouse_mode == MOUSE_OFF) ||
       (sd->pty->mouse_mode == MOUSE_X10) ||
       (sd->pty->mouse_mode == MOUSE_NORMAL))
     return EINA_FALSE;

   if ((!sd->mouse.button) && (sd->pty->mouse_mode == MOUSE_NORMAL_BTN_MOVE))
     return EINA_FALSE;
   if (modifiers.alt)
     meta = 8;
   btn = (sd->mouse.button > 0) ? sd->mouse.button - 1 : 3;

   switch (sd->pty->mouse_ext)
     {
      case MOUSE_EXT_NONE:
          {
             buf[0] = 0x1b;
             buf[1] = '[';
             buf[2] = 'M';
             buf[3] =  btn + meta + 32 + ' ';
             buf[4] = (cx > 94) ? ' ' : cx + 1 + ' ';
             buf[5] = (cy > 94) ? ' ' : cy + 1 + ' ';
             buf[6] = 0;
             termpty_write(sd->pty, buf, strlen(buf));
             ret = EINA_TRUE;
          }
        break;
      case MOUSE_EXT_UTF8: // ESC.[.M.BTN/FLGS.XUTF8.YUTF8
          {
             int v, i;

             buf[0] = 0x1b;
             buf[1] = '[';
             buf[2] = 'M';
             buf[3] = btn + meta + 32 + ' ';
             i = 4;
             v = cx + 1 + ' ';
             if (v <= 127) buf[i++] = v;
             else
               { // 14 bits for cx/cy - enough i think
                   buf[i++] = (char)(0xc0 + (v >> 6));
                   buf[i++] = (char)(0x80 + (v & 0x3f));
               }
             v = cy + 1 + ' ';
             if (v <= 127) buf[i++] = v;
             else
               { // 14 bits for cx/cy - enough i think
                   buf[i++] = (char)(0xc0 + (v >> 6));
                   buf[i++] = (char)(0x80 + (v & 0x3f));
               }
             buf[i] = 0;
             termpty_write(sd->pty, buf, strlen(buf));
             ret = EINA_TRUE;
          }
        break;
      case MOUSE_EXT_SGR: // ESC.[.<.NUM.;.NUM.;.NUM.M
          {
             snprintf(buf, sizeof(buf), "%c[<%i;%i;%iM", 0x1b,
                      btn + meta + 32, cx + 1, cy + 1);
             termpty_write(sd->pty, buf, strlen(buf));
             ret = EINA_TRUE;
          }
        break;
      case MOUSE_EXT_URXVT: // ESC.[.NUM.;.NUM.;.NUM.M
          {
             snprintf(buf, sizeof(buf), "%c[%i;%i;%iM", 0x1b,
                      btn + meta + 32  + ' ',
                      cx + 1, cy + 1);
             termpty_write(sd->pty, buf, strlen(buf));
             ret = EINA_TRUE;
          }
        break;
      default:
        break;
     }
   return ret;
}


void
termio_internal_mouse_up(Termio *sd,
                         Evas_Event_Mouse_Up *ev,
                         Termio_Modifiers modifiers)
{
   int cx = 0, cy = 0;

   termio_cursor_to_xy(sd, ev->canvas.x, ev->canvas.y, &cx, &cy);

   sd->mouse.cx = cx;
   sd->mouse.cy = cy;

   if (!modifiers.shift && !modifiers.ctrl && !sd->pty->selection.makesel)
      if (_rep_mouse_up(sd, ev, cx, cy, modifiers))
        {
           if (sd->pty->selection.is_active)
             {
                termio_sel_set(sd, EINA_FALSE);
                termio_smart_update_queue(sd);
             }
           return;
        }
   if (sd->link.down.dnd)
     return;
   if (sd->pty->selection.makesel)
     {
        if (sd->mouse_selection_scroll_timer)
          {
             ecore_timer_del(sd->mouse_selection_scroll_timer);
             sd->mouse_selection_scroll_timer = NULL;
          }
        sd->pty->selection.makesel = EINA_FALSE;

        if (!sd->pty->selection.is_active)
          {
             /* Only change the end position */
             if (((sd->pty->selection.start.x == sd->pty->selection.end.x) &&
                  (sd->pty->selection.start.y == sd->pty->selection.end.y)))
               {
                  termio_sel_set(sd, EINA_FALSE);
                  sd->didclick = EINA_FALSE;
                  sd->pty->selection.last_click = time(NULL);
                  sd->pty->selection.by_line = EINA_FALSE;
                  sd->pty->selection.by_word = EINA_FALSE;
                  _sel_fill_in_codepoints_array(sd);
                  termio_smart_update_queue(sd);
                  return;
               }
          }
        else
          {
             if (sd->pty->selection.by_line)
               {
                  _sel_line_to(sd, cy - sd->scroll, modifiers.shift);
               }
             else if (sd->pty->selection.by_word)
               {
                  if (modifiers.shift)
                    {
                       _sel_word_to(sd, cx, cy - sd->scroll);
                    }
                  else
                    {
                       _sel_word(sd, cx, cy - sd->scroll);
                    }
               }
             else
               {
                  if (modifiers.shift)
                    {
                       /* extend selection */
                       _sel_to(sd, cx, cy - sd->scroll, EINA_TRUE);
                    }
                  else
                    {
                       sd->didclick = EINA_TRUE;
                       _sel_to(sd, cx, cy - sd->scroll, EINA_FALSE);
                    }
               }
             termio_selection_dbl_fix(sd);
             _selection_newline_extend_fix(sd);
             termio_take_selection(sd->self, ELM_SEL_TYPE_PRIMARY);
             _sel_fill_in_codepoints_array(sd);
             sd->pty->selection.makesel = EINA_FALSE;
             termio_smart_update_queue(sd);
          }
     }
}

static Eina_Bool
_mouse_selection_scroll(void *data)
{
   Termio *sd = data;
   Evas_Coord oy, my;
   float fcy, over;
   double now, accel;
   int cells, lines;
   Eina_Bool up = EINA_FALSE;

   if (!sd->pty->selection.makesel)
     return EINA_FALSE;

#if defined(BINARY_TYTEST) || defined(ENABLE_TEST_UI)
   test_pointer_canvas_xy_get(NULL, &my);
#else
   evas_pointer_canvas_xy_get(evas_object_evas_get(sd->self), NULL, &my);
#endif
   termio_object_geometry_get(sd, NULL, &oy, NULL, NULL);
   fcy = (my - oy) / (float)sd->font.chh;
   if (fcy < 0.3)
     {
        over = 0.3 - fcy;
        up = EINA_TRUE;
     }
   else if (fcy >= (sd->grid.h - 0.3))
     over = fcy - (sd->grid.h - 0.3);
   else
     return EINA_TRUE;

   /* half a line per tick for each whole cell beyond the edge, so a window
    * against the screen edge still scrolls through a long backlog after a
    * one second grace, +1x per second up to 8x, restarting when the
    * distance changes */
   cells = (int)over;
   if (cells < 1) cells = 1;
   now = ecore_time_get();
   if (cells != sd->mouse_selection_scroll_cells)
     {
        sd->mouse_selection_scroll_cells = cells;
        sd->mouse_selection_scroll_start = now;
     }
   accel = 1.0 + MAX(0.0, now - sd->mouse_selection_scroll_start - 1.0);
   if (accel > 8.0) accel = 8.0;
   sd->mouse_selection_scroll_accum += cells * accel * 0.5;
   lines = (int)sd->mouse_selection_scroll_accum;
   if (lines > sd->grid.h)
     {
        lines = sd->grid.h;
        sd->mouse_selection_scroll_accum = 0.0;
     }
   else
     sd->mouse_selection_scroll_accum -= lines;

   if (up)
     {
        sd->scroll += lines;
        termpty_backscroll_adjust(sd->pty, &sd->scroll);
        sd->pty->selection.end.y = -sd->scroll;
     }
   else
     {
        sd->scroll -= lines;
        if (sd->scroll < 0) sd->scroll = 0;
        sd->pty->selection.end.y = sd->scroll + sd->grid.h - 1;
     }
   termio_smart_update_queue(sd);

   return EINA_TRUE;
}

void
termio_cursor_to_xy(Termio *sd, Evas_Coord x, Evas_Coord y,
                    int *cx, int *cy)
{
   Evas_Coord ox, oy;

   termio_object_geometry_get(sd, &ox, &oy, NULL, NULL);
   *cx = (x - ox) / sd->font.chw;
   *cy = (y - oy) / sd->font.chh;
   if (*cx < 0)
     *cx = 0;
   else if (*cx >= sd->grid.w)
     *cx = sd->grid.w - 1;
   if (*cy < 0)
     *cy = 0;
   else if (*cy >= sd->grid.h)
     *cy = sd->grid.h - 1;
}


void
termio_internal_mouse_move(Termio *sd,
                           Evas_Event_Mouse_Move *ev,
                           Termio_Modifiers modifiers)
{
   int cx, cy;
   float fcy;
   Evas_Coord ox, oy;
   Eina_Bool scroll = EINA_FALSE;

   termio_object_geometry_get(sd, &ox, &oy, NULL, NULL);
   cx = (ev->cur.canvas.x - ox) / sd->font.chw;
   fcy = (ev->cur.canvas.y - oy) / (float)sd->font.chh;

   cy = fcy;
   if (cx < 0)
     cx = 0;
   else if (cx >= sd->grid.w)
     cx = sd->grid.w - 1;
   if (fcy < 0.3)
     {
        cy = 0;
        if (sd->pty->selection.makesel)
             scroll = EINA_TRUE;
     }
   else if (fcy >= (sd->grid.h - 0.3))
     {
        cy = sd->grid.h - 1;
        if (sd->pty->selection.makesel)
             scroll = EINA_TRUE;
     }
   if (scroll == EINA_TRUE)
     {
#if defined(BINARY_TYTEST) || defined(ENABLE_TEST_UI)
        _mouse_selection_scroll(sd);
#else
        if (!sd->mouse_selection_scroll_timer)
          {
             sd->mouse_selection_scroll_accum = 0.0;
             sd->mouse_selection_scroll_cells = 0;
             sd->mouse_selection_scroll_timer
                = ecore_timer_add(0.04 , _mouse_selection_scroll, sd);
          }
#endif
        return;
     }
   else if (sd->mouse_selection_scroll_timer)
     {
        ecore_timer_del(sd->mouse_selection_scroll_timer);
        sd->mouse_selection_scroll_timer = NULL;
     }

   /* Cursor has not changed cells */
   if ((sd->mouse.cx == cx) && (sd->mouse.cy == cy))
     {
        return;
     }

   sd->mouse.cx = cx;
   sd->mouse.cy = cy;
   if (!modifiers.shift && !modifiers.ctrl)
     {
        if (_rep_mouse_move(sd, cx, cy, modifiers))
          {
             /* Mouse move already been taken care of */
             return;
          }
     }
   if (sd->link.down.dnd)
     {
        sd->pty->selection.makesel = EINA_FALSE;
        termio_sel_set(sd, EINA_FALSE);
        termio_smart_update_queue(sd);
        return;
     }
   if (sd->pty->selection.makesel)
     {
        int start_x, start_y;

        /* Only change the end position */
        start_x = sd->pty->selection.start.x;
        start_y = sd->pty->selection.start.y;

        if (!sd->pty->selection.is_active)
          {
             if ((cx != start_x) ||
                 ((cy - sd->scroll) != start_y))
               {
                  termio_sel_set(sd, EINA_TRUE);
               }
          }

        if (sd->pty->selection.by_line)
          {
             _sel_line_to(sd, cy - sd->scroll, EINA_FALSE);
          }
        else if (sd->pty->selection.by_word)
          {
             _sel_word_to(sd, cx, cy - sd->scroll);
          }
        else
          {
             _sel_to(sd, cx, cy - sd->scroll, EINA_FALSE);
          }

        termio_selection_dbl_fix(sd);
        if (!sd->pty->selection.is_box)
          _selection_newline_extend_fix(sd);
        termio_smart_update_queue(sd);
        sd->moved = EINA_TRUE;
     }
   /* TODO: make the following useless */
   if (sd->mouse_move_job)
     ecore_job_del(sd->mouse_move_job);
#if !defined(BINARY_TYTEST)
   sd->mouse_move_job = ecore_job_add(termio_smart_cb_mouse_move_job, sd);
#endif
}

void
termio_internal_mouse_wheel(Termio *sd,
                           Evas_Event_Mouse_Wheel *ev,
                           Termio_Modifiers modifiers)
{
   char buf[64];

   /* do not handle horizontal scrolling */
   if (ev->direction)
     {
        return;
     }

   if (ev->z == 0)
     {
        return;
     }
   if (modifiers.ctrl || modifiers.shift)
     {
        return;
     }

   if (sd->pty->mouse_mode == MOUSE_OFF)
     {
        if (sd->pty->altbuf && sd->pty->termstate.alternate_scroll)
          {
             /* Emulate cursors: SS3 A/B in application cursor mode,
              * CSI A/B otherwise, as in xterm (scrollbar.c) and ghostty */
             buf[0] = 0x1b;
             buf[1] = sd->pty->termstate.appcursor ? 'O' : '[';
             buf[2] = (ev->z < 0) ? 'A' : 'B';
             buf[3] = 0;
             termpty_write(sd->pty, buf, strlen(buf));
          }
        else
          {
             sd->scroll -= (ev->z * 4);
             if (sd->scroll < 0) sd->scroll = 0;
             termio_smart_update_queue(sd);
             miniview_position_offset(term_miniview_get(sd->term),
                                      ev->z * 4, EINA_TRUE);

             termio_smart_cb_mouse_move_job(sd);
          }
     }
   else
     {
       int cx = 0, cy = 0;
       int meta;

       termio_cursor_to_xy(sd, ev->canvas.x, ev->canvas.y, &cx, &cy);
       if (sd->pty->mouse_mode == MOUSE_X10)
         return;
       meta = (modifiers.alt) ? 8 : 0;

       switch (sd->pty->mouse_ext)
         {
          case MOUSE_EXT_NONE:
            if ((cx < (0xff - ' ')) && (cy < (0xff - ' ')))
              {
                 int btn = (ev->z >= 0) ? 1 + 64 : 64;

                 buf[0] = 0x1b;
                 buf[1] = '[';
                 buf[2] = 'M';
                 buf[3] = (btn | meta) + ' ';
                 buf[4] = (cx > 94) ? ' ' : cx + 1 + ' ';
                 buf[5] = (cy > 94) ? ' ' : cy + 1 + ' ';
                 buf[6] = 0;
                 termpty_write(sd->pty, buf, strlen(buf));
              }
            break;
          case MOUSE_EXT_UTF8: // ESC.[.M.BTN/FLGS.XUTF8.YUTF8
              {
                 int v, i;
                 int btn = (ev->z >= 0) ? 'a' : '`';

                 buf[0] = 0x1b;
                 buf[1] = '[';
                 buf[2] = 'M';
                 buf[3] = btn | meta;
                 i = 4;
                 v = cx + 1 + ' ';
                 if (v <= 127) buf[i++] = v;
                 else
                   { // 14 bits for cx/cy - enough i think
                       buf[i++] = 0xc0 + (v >> 6);
                       buf[i++] = 0x80 + (v & 0x3f);
                   }
                 v = cy + 1 + ' ';
                 if (v <= 127) buf[i++] = v;
                 else
                   { // 14 bits for cx/cy - enough i think
                       buf[i++] = 0xc0 + (v >> 6);
                       buf[i++] = 0x80 + (v & 0x3f);
                   }
                 buf[i] = 0;
                 termpty_write(sd->pty, buf, strlen(buf));
              }
            break;
          case MOUSE_EXT_SGR: // ESC.[.<.NUM.;.NUM.;.NUM.M
              {
                 int btn = (ev->z >= 0) ? 1 + 64 : 64;
                 snprintf(buf, sizeof(buf), "%c[<%i;%i;%iM", 0x1b,
                          btn | meta, cx + 1, cy + 1);
                 termpty_write(sd->pty, buf, strlen(buf));
              }
            break;
          case MOUSE_EXT_URXVT: // ESC.[.NUM.;.NUM.;.NUM.M
              {
                 int btn = (ev->z >= 0) ? 1 + 64 : 64;
                 snprintf(buf, sizeof(buf), "%c[%i;%i;%iM", 0x1b,
                          (btn | meta) + ' ',
                          cx + 1, cy + 1);
                 termpty_write(sd->pty, buf, strlen(buf));
              }
            break;
          default:
            break;
         }
     }
}


static void
_termio_scroll_selection(Termio *sd, Termpty *ty,
                         int direction, int start_y, int end_y)
{
   if (!ty->selection.is_active)
     return;

   int sel_start_x = ty->selection.start.x;
   int sel_start_y = ty->selection.start.y;
   int sel_end_x = ty->selection.end.x;
   int sel_end_y = ty->selection.end.y;

   int left_margin = ty->termstate.left_margin;
   int right_margin = ty->termstate.right_margin;

   if (!ty->selection.is_top_to_bottom)
     {
        INT_SWAP(sel_start_y, sel_end_y);
        INT_SWAP(sel_start_x, sel_end_x);
     }

   if (start_y <= sel_start_y &&
       sel_end_y <= end_y)
     {
        if (ty->termstate.left_margin)
          {
             if ((ty->selection.is_box) || (sel_start_y == sel_end_y))
               {
                  /* if selection outside scrolling area */
                  if ((sel_end_x <= left_margin) ||
                      (sel_start_x >= right_margin))
                    {
                       return;
                    }
                  /* if selection not within scrolling area */
                  if (!((sel_start_x >= left_margin) &&
                        (sel_end_x <= right_margin)))
                    {
                       termio_sel_set(sd, EINA_FALSE);
                       return;
                    }
               }
             else
               {
                  termio_sel_set(sd, EINA_FALSE);
                  return;
               }
          }

          ty->selection.orig.y += direction;
          ty->selection.start.y += direction;
          ty->selection.end.y += direction;
          sel_start_y += direction;
          sel_end_y += direction;
          if (!(start_y <= sel_start_y &&
                sel_end_y <= end_y))
            {
               termio_sel_set(sd, EINA_FALSE);
            }
     }
   else if (!((start_y > sel_end_y) ||
              (end_y < sel_start_y)))
     {
        if (ty->termstate.left_margin)
          {
             if ((ty->selection.is_box) || (sel_start_y == sel_end_y))
               {
                  /* if selection outside scrolling area */
                  if ((sel_end_x <= left_margin) ||
                      (sel_start_x >= right_margin))
                    {
                       return;
                    }
               }
          }
        termio_sel_set(sd, EINA_FALSE);
     }
   else if (sd->scroll > 0)
     {
        ty->selection.orig.y += direction;
        ty->selection.start.y += direction;
        ty->selection.end.y += direction;
     }
}


void
termio_scroll(Evas_Object *obj, int direction,
              int start_y, int end_y)
{
   Termio *sd = termio_get_from_obj(obj);
   Termpty *ty;

   EINA_SAFETY_ON_NULL_RETURN(sd);

   ty = sd->pty;

   if ((!sd->jump_on_change) && // if NOT scroll to bottom on updates
       (sd->scroll > 0))
     {
        Evas_Object *mv = term_miniview_get(sd->term);
        if (mv)
          {
             miniview_position_offset(mv, direction, EINA_FALSE);
          }
        // adjust scroll position for added scrollback
        sd->scroll -= direction;
     }

   _termio_scroll_selection(sd, ty, direction, start_y, end_y);
}

/* A program redrawing the hovered link gives its cells a new id */
static void
_link_hover_follow(Termio *sd)
{
   const Termcell *cell;

   if ((!sd->link.id) || (sd->mouse_move_job) || (sd->mouseover_delay))
     return;
   /* the menu takes the focus, and refreshing the hover unfocused drops it */
   if (sd->ctxpopup)
     return;
   if ((sd->mouse.cx < 0) || (sd->mouse.cy < 0))
     return;
   cell = termpty_cell_get(sd->pty, sd->mouse.cy - sd->scroll, sd->mouse.cx);
   if ((cell) && (cell->att.link_id == sd->link.id))
     return;
   termio_smart_cb_mouse_move_job(sd);
}

void
termio_internal_render(Termio *sd,
                       Evas_Coord ox, Evas_Coord oy,
                       int *preedit_xp, int *preedit_yp)
{
   int x, y, ch1 = 0, ch2 = 0, inv = 0, preedit_x = 0, preedit_y = 0;
   const char *preedit_str;
   ssize_t w;
   int sel_start_x = 0, sel_start_y = 0, sel_end_x = 0, sel_end_y = 0;
   Termblock *blk;
   Eina_List *l;
   Eina_Bool has_blocks = (sd->pty->block.blocks != NULL);

   EINA_LIST_FOREACH(sd->pty->block.active, l, blk)
     {
        blk->was_active = blk->active;
        blk->active = EINA_FALSE;
     }

   inv = sd->pty->termstate.reverse;
   termpty_backscroll_adjust(sd->pty, &sd->scroll);
   _link_hover_follow(sd);
#ifdef HAVE_TYMUX
   if (sd->tymux) termtymux_viewport_set(sd->tymux, sd->scroll);
#endif

   /* Make selection bottom to top */
   sel_start_x = sd->pty->selection.start.x;
   sel_start_y = sd->pty->selection.start.y;
   sel_end_x = sd->pty->selection.end.x;
   sel_end_y = sd->pty->selection.end.y;
   if (!sd->pty->selection.is_top_to_bottom)
     {
        INT_SWAP(sel_start_y, sel_end_y);
        INT_SWAP(sel_start_x, sel_end_x);
     }

   /* Look at every visible line */
   for (y = 0; y < sd->grid.h; y++)
     {
        const Termcell *cells;
        Evas_Textgrid_Cell *tc;
#if defined(HAVE_TEXTGRID_RGB)
        Evas_Textgrid_Truecolor *tr = NULL;
#endif
        /* No truecolour row to write to (EFL without the API, or out of
         * memory): RGB cells fall back to the palette approximation. */
        Eina_Bool tr_missing = EINA_TRUE;
        Eina_Unicode *cp = NULL;
        int cur_sel_start_x = -1, cur_sel_end_x = -1;
        int rel_y = y - sd->scroll;
        int l1 = -1, l2 = -1;

        w = 0;
        cells = termpty_cellrow_get(sd->pty, rel_y, &w);
        if (!cells)
          continue;
        tc = evas_object_textgrid_cellrow_get(sd->grid.obj, y);
        if (!tc)
          continue;
#if defined(HAVE_TEXTGRID_RGB)
        tr = evas_object_textgrid_truecolor_cellrow_get(sd->grid.obj, y);
        tr_missing = (tr == NULL);
#endif

        /* Compute @cur_sel_start_x, @cur_sel_end_x */
        if (sd->pty->selection.codepoints)
          {
             cp = sd->pty->selection.codepoints;
             if (sel_start_y <= rel_y && rel_y <= sel_end_y)
               {
                  if (sd->pty->selection.is_box)
                    {
                       cp += (rel_y - sel_start_y) * (sel_end_x - sel_start_x + 1);
                       cur_sel_start_x = sel_start_x;
                       cur_sel_end_x = sel_end_x;
                    }
                  else
                    {
                       cp += (rel_y - sel_start_y) * sd->pty->w;
                       cur_sel_start_x = sel_start_x;
                       cur_sel_end_x = sel_end_x;
                       if (sel_start_y != sel_end_y)
                         {
                            if (rel_y == sel_start_y)
                              {
                                 cur_sel_end_x = sd->grid.w - 1;
                              }
                            else if (rel_y == sel_end_y)
                              {
                                 cp -= sel_start_x;
                                 cur_sel_start_x = 0;
                              }
                            else
                              {
                                 cp -= sel_start_x;
                                 cur_sel_start_x = 0;
                                 cur_sel_end_x = sd->grid.w - 1;
                              }
                         }
                    }
               }
          }
        if (EINA_UNLIKELY(sd->link.objs != NULL))
          {
             if (sd->link.y1 == sd->link.y2)
               {
                  if (y == sd->link.y1)
                    {
                       l1 = sd->link.x1;
                       l2 = sd->link.x2;
                    }
               }
             else
               {
                  if (y == sd->link.y1)
                    {
                       l1 = sd->link.x1;
                       l2 = w;
                    }
                  else if (y == sd->link.y2)
                    {
                       l1 = 0;
                       l2 = sd->link.x2;
                    }
                  else if (y > sd->link.y1 && y < sd->link.y2)
                    {
                       l1 = sd->link.x1;
                       l2 = sd->link.x2;
                    }
               }
          }

        ch1 = -1;
        /* Look at every cell in that line */
        for (x = 0; x < sd->grid.w; x++)
          {
             Eina_Unicode *u = NULL;

             if (cp && cur_sel_start_x <= x && x <= cur_sel_end_x)
               u = cp++;

             if ((!cells) || (x >= w))
               {
                  if ((tc[x].codepoint != 0) ||
                      (tc[x].bg != COL_INVIS) ||
                      (tc[x].bg_extended))
                    {
                       if (ch1 < 0)
                         ch1 = x;
                       ch2 = x;
                    }
                  tc[x].codepoint = 0;
                  tc[x].bg = (inv) ? COL_INVERSEBG : COL_INVIS;
                  tc[x].bg_extended = 0;
                  TC_TRUECOLOR_CLEAR(tc[x], tr, x);
                  tc[x].underline = 0;
                  tc[x].strikethrough = 0;
                  TC_OVERLINE_SET(tc[x], 0);
                  tc[x].bold = 0;
                  tc[x].italic = 0;
                  tc[x].double_width = 0;

                  if (u && *u != ' ' && *u)
                    {
                       termio_sel_set(sd, EINA_FALSE);
                       u = cp = NULL;
                    }
                  if (EINA_UNLIKELY(l1 >= 0 && x >= l1 && x <= l2))
                    {
                       termio_remove_links(sd);
                       l1 = l2 = -1;
                    }
               }
             else
               {
                  int bid = -1, bx = 0, by = 0;

                  if (EINA_UNLIKELY(has_blocks))
                    bid = termpty_block_id_get(&(cells[x]), &bx, &by);
                  if (bid >= 0)
                    {
                       if ((tc[x].codepoint != 0) ||
                           (tc[x].fg != COL_INVIS) ||
                           (tc[x].bg != COL_INVIS) ||
                           (tc[x].fg_extended) ||
                           (tc[x].bg_extended) ||
                           TC_TRUECOLOR_IS_SET(tc[x]) ||
                           (tc[x].underline) ||
                           (tc[x].strikethrough) ||
                           TC_OVERLINE_DIFFERS(tc[x], 0) ||
                           (tc[x].bold) ||
                           (tc[x].italic) ||
                           (tc[x].double_width))
                         {
                            if (ch1 < 0)
                              ch1 = x;
                            ch2 = x;
                         }
                       tc[x].codepoint = 0;
                       tc[x].fg_extended = 0;
                       tc[x].bg_extended = 0;
                       TC_TRUECOLOR_CLEAR(tc[x], tr, x);
                       tc[x].underline = 0;
                       tc[x].strikethrough = 0;
                       TC_OVERLINE_SET(tc[x], 0);
                       tc[x].bold = 0;
                       tc[x].italic = 0;
                       tc[x].double_width = 0;
                       tc[x].fg = COL_INVIS;
                       tc[x].bg = COL_INVIS;
                       blk = termpty_block_get(sd->pty, bid);
                       if (blk)
                         {
                            termio_block_activate(sd->self, blk);
                            blk->x = (x - bx);
                            blk->y = (y - by);
                            evas_object_move(blk->obj,
                                             ox + (blk->x * sd->font.chw),
                                             oy + (blk->y * sd->font.chh));
                            evas_object_resize(blk->obj,
                                               blk->w * sd->font.chw,
                                               blk->h * sd->font.chh);
                         }
                       if (u && *u != ' ' && *u)
                         {
                            termio_sel_set(sd, EINA_FALSE);
                            u = cp = NULL;
                         }
                       if (EINA_UNLIKELY(l1 >= 0 && x >= l1 && x <= l2))
                         {
                            termio_remove_links(sd);
                            l1 = l2 = -1;
                         }
                    }
                  else if (cells[x].att.invisible)
                    {
                       if ((tc[x].codepoint != 0) ||
                           (tc[x].bg != COL_INVIS) ||
                           (tc[x].bg_extended))
                         {
                            if (ch1 < 0)
                              ch1 = x;
                            ch2 = x;
                         }
                       tc[x].codepoint = 0;
                       tc[x].bg = (inv) ? COL_INVERSEBG : COL_INVIS;
                       tc[x].bg_extended = 0;
                       TC_TRUECOLOR_CLEAR(tc[x], tr, x);
                       tc[x].underline = 0;
                       tc[x].strikethrough = 0;
                       TC_OVERLINE_SET(tc[x], 0);
                       tc[x].bold = 0;
                       tc[x].italic = 0;
                       tc[x].double_width = cells[x].att.dblwidth;
                       if ((tc[x].double_width) && (tc[x].codepoint == 0) &&
                           (ch2 == x - 1))
                         ch2 = x;
                       if (u && *u != ' ' && *u)
                         {
                            termio_sel_set(sd, EINA_FALSE);
                            u = cp = NULL;
                         }
                       if (EINA_UNLIKELY(l1 >= 0 && x >= l1 && x <= l2))
                         {
                            termio_remove_links(sd);
                            l1 = l2 = -1;
                         }
                    }
                  else
                    {
                       int fg, bg, fgext, bgext, bold, italic;
                       Eina_Unicode codepoint;
                       /* fg/bg hold a palette index, or 0xRRGGBB when the
                        * matching *_is_rgb flag is set */
                       Eina_Bool fg_is_rgb, bg_is_rgb;

                       // colors
                       fg = cells[x].att.fg;
                       bg = cells[x].att.bg;
                       fgext = cells[x].att.fg256;
                       bgext = cells[x].att.bg256;
                       fg_is_rgb = cells[x].att.fgrgb;
                       bg_is_rgb = cells[x].att.bgrgb;
                       codepoint = cells[x].codepoint;

                       if ((!fg_is_rgb) && (fg == COL_DEF) &&
                           (cells[x].att.inverse ^ inv))
                         fg = COL_INVERSEBG;
                       if ((!bg_is_rgb) && (bg == COL_DEF))
                         {
                            if (cells[x].att.inverse ^ inv)
                              bg = COL_INVERSE;
                            else if (!bgext)
                              bg = COL_INVIS;
                         }

                       if ((!bg_is_rgb) && (cells[x].att.bgintense) &&
                           (!bgext))
                         bg += 12;

                       /* Bold does not brighten an RGB colour, and neither
                        * do the intense nor faint adjustments: kitty, foot
                        * and xterm all leave direct colours alone. */
                       if ((!fg_is_rgb) && (!fgext))
                         {
                            if ((cells[x].att.fgintense) || (cells[x].att.bold))
                              fg += 12;
                            if (cells[x].att.faint)
                              fg += 2 * 12;
                         }

                       if (cells[x].att.inverse ^ inv)
                         {
                            int t;
                            Eina_Bool trgb;

                            t = fgext; fgext = bgext; bgext = t;
                            t = fg; fg = bg; bg = t;
                            trgb = fg_is_rgb; fg_is_rgb = bg_is_rgb;
                            bg_is_rgb = trgb;
                         }

                       if (fg_is_rgb && tr_missing)
                         {
                            /* No truecolour row available (EFL without the
                             * API, or it ran out of memory): approximate,
                             * but the cell keeps the true value for next
                             * time. */
                            fg = colors_rgb_to_palette(sd->grid.obj,
                                                       sd->pty,
                                                       (fg >> 16) & 0xff,
                                                       (fg >> 8) & 0xff,
                                                       fg & 0xff);
                            fgext = 1;
                            fg_is_rgb = EINA_FALSE;
                         }
                       if (bg_is_rgb && tr_missing)
                         {
                            bg = colors_rgb_to_palette(sd->grid.obj,
                                                       sd->pty,
                                                       (bg >> 16) & 0xff,
                                                       (bg >> 8) & 0xff,
                                                       bg & 0xff);
                            bgext = 1;
                            bg_is_rgb = EINA_FALSE;
                         }

                       /* if font does not have bolditalic, bright/bold
                        * color is still applied
                        */
                       if (sd->config->font.bolditalic)
                         {
                            bold = cells[x].att.bold;
                            italic = cells[x].att.italic;
                         }
                       else
                         {
                            bold = 0;
                            italic = 0;
                         }

                       /* EFL's palette index is 8 bits and ignored while
                        * the truecolour flag is set: give the cell a
                        * defined index, and compare cells through it. The
                        * RGB value itself stays in fg/bg for the
                        * truecolour row below. */
                       int fg_idx = (fg_is_rgb) ? COL_DEF : fg;
                       int bg_idx = (bg_is_rgb) ? COL_DEF : bg;

                       Eina_Bool cell_changed =
                          (tc[x].codepoint != codepoint) ||
                          (tc[x].bold != bold) ||
                          (tc[x].italic != italic) ||
                          (tc[x].fg != fg_idx) ||
                          (tc[x].bg != bg_idx) ||
                          (tc[x].fg_extended != fgext) ||
                          (tc[x].bg_extended != bgext) ||
                          (tc[x].underline != cells[x].att.underline) ||
                          (tc[x].strikethrough != cells[x].att.strike) ||
                          TC_OVERLINE_DIFFERS(tc[x], cells[x].att.overlined) ||
                          (tc[x].double_width != cells[x].att.dblwidth);

#if defined(HAVE_TEXTGRID_RGB)
                       if ((!cell_changed) && (tr != NULL))
                         {
                            /* Truecolour is part of the cell's identity:
                             * two cells may share a palette index while
                             * their direct colours differ. */
                            if (((Eina_Bool)tc[x].fg_truecolor != fg_is_rgb) ||
                                ((Eina_Bool)tc[x].bg_truecolor != bg_is_rgb))
                              cell_changed = EINA_TRUE;
                            else if (fg_is_rgb &&
                                     ((tr[x].fg.r != ((fg >> 16) & 0xff)) ||
                                      (tr[x].fg.g != ((fg >> 8) & 0xff)) ||
                                      (tr[x].fg.b != (fg & 0xff)) ||
                                      (tr[x].fg.a != 0xff)))
                              cell_changed = EINA_TRUE;
                            else if (bg_is_rgb &&
                                     ((tr[x].bg.r != ((bg >> 16) & 0xff)) ||
                                      (tr[x].bg.g != ((bg >> 8) & 0xff)) ||
                                      (tr[x].bg.b != (bg & 0xff)) ||
                                      (tr[x].bg.a != 0xff)))
                              cell_changed = EINA_TRUE;
                         }
#endif

                       if (cell_changed)
                         {
                            if (ch1 < 0)
                              ch1 = x;
                            ch2 = x;

                            tc[x].fg_extended = fgext;
                            tc[x].bg_extended = bgext;
#if defined(HAVE_TEXTGRID_RGB)
                            tc[x].fg_truecolor = fg_is_rgb;
                            tc[x].bg_truecolor = bg_is_rgb;
                            if (tr != NULL)
                              {
                                 if (fg_is_rgb)
                                   {
                                      tr[x].fg.r = (fg >> 16) & 0xff;
                                      tr[x].fg.g = (fg >> 8) & 0xff;
                                      tr[x].fg.b = fg & 0xff;
                                      tr[x].fg.a = 0xff;
                                   }
                                 if (bg_is_rgb)
                                   {
                                      tr[x].bg.r = (bg >> 16) & 0xff;
                                      tr[x].bg.g = (bg >> 8) & 0xff;
                                      tr[x].bg.b = bg & 0xff;
                                      tr[x].bg.a = 0xff;
                                   }
                              }
#endif
                            tc[x].underline = cells[x].att.underline;
                            tc[x].strikethrough = cells[x].att.strike;
                            TC_OVERLINE_SET(tc[x], cells[x].att.overlined);
                            if (sd->config->font.bolditalic)
                              {
                                 tc[x].bold = cells[x].att.bold;
                                 tc[x].italic = cells[x].att.italic;
                              }
                            else
                              {
                                 tc[x].bold = 0;
                                 tc[x].italic = 0;
                              }
                            tc[x].double_width = cells[x].att.dblwidth;
                            tc[x].fg = fg_idx;
                            tc[x].bg = bg_idx;
                            if (tc[x].codepoint != codepoint &&
                                EINA_UNLIKELY(l1 >= 0 && x >= l1 && x <= l2))
                              {
                                 termio_remove_links(sd);
                                 l1 = l2 = -1;
                              }
                            tc[x].codepoint = codepoint;
                            if ((tc[x].double_width) && (tc[x].codepoint == 0) &&
                                (ch2 == x - 1))
                              ch2 = x;
                         }
                       // cells[x].att.blink
                       // cells[x].att.blink2
                       if (u && (*u != codepoint) &&
                           !(*u == 0x20 && codepoint == 0))
                         {
                            termio_sel_set(sd, EINA_FALSE);
                            u = cp = NULL;
                         }
                    }
               }
          }
        /* only bothering to keep 1 change span per row - not worth doing
         * more really */
        if (ch1 >= 0)
          {
             evas_object_textgrid_cellrow_set(sd->grid.obj, y, tc);
             evas_object_textgrid_update_add(sd->grid.obj, ch1, y,
                                             ch2 - ch1 + 1, 1);
          }
     }

   preedit_str = term_preedit_str_get(sd->term);
   if (preedit_str && preedit_str[0])
     {
        Eina_Unicode *uni;
        int len = 0;
        x = sd->cursor.x, y = sd->cursor.y;

        uni = eina_unicode_utf8_to_unicode(preedit_str, &len);
        if (uni)
          {
             int i;
             for (i = 0; i < len; i++)
               {
                  int backx;
                  int xx;
                  int jump;
                  Eina_Bool dbl;
                  Evas_Textgrid_Cell *tc;
                  Eina_Unicode g;

                  g = uni[i];
                  /* U+FE0F does not consume its own column: it is folded
                   * into the preceding codepoint's width below via
                   * lookahead (safe here since the whole preedit string
                   * is available in uni[]). */
                  if (EINA_UNLIKELY(g == 0xfe0f))
                    continue;
                  jump = 1;
                  dbl = _termpty_is_dblwidth_get(sd->pty, g,
                                                 (i + 1 < len) && (uni[i + 1] == 0xfe0f));
                  if (dbl) jump = 2;
                  backx = 0;
                  if ((x + jump) > sd->grid.w)
                    {
                       if (y < (sd->grid.h - 1))
                         {
                            x = jump;
                            backx = jump;
                            y++;
                         }
                    }
                  else
                    {
                       x += jump;
                       backx = jump;
                    }
                  tc = evas_object_textgrid_cellrow_get(sd->grid.obj, y);
                  xx = x - backx;
                  tc[xx].bold = 1;
                  tc[xx].bg = COL_BLACK;
                  tc[xx].fg = COL_WHITE;
                  tc[xx].fg_extended = 0;
                  tc[xx].bg_extended = 0;
                  tc[xx].underline = 1;
                  tc[xx].strikethrough = 0;
                  TC_OVERLINE_SET(tc[xx], 0);
                  tc[xx].double_width = dbl;
                  tc[xx].codepoint = g;
                  if (dbl)
                    {
                       xx = x - backx + 1;
                       tc[xx].bold = 1;
                       tc[xx].bg = COL_BLACK;
                       tc[xx].fg = COL_WHITE;
                       tc[xx].fg_extended = 0;
                       tc[xx].bg_extended = 0;
                       tc[xx].underline = 1;
                       tc[xx].strikethrough = 0;
                       TC_OVERLINE_SET(tc[xx], 0);
                       tc[xx].double_width = 0;
                       tc[xx].codepoint = 0;
                    }
                  evas_object_textgrid_cellrow_set(sd->grid.obj, y, tc);
                  if (x >= sd->grid.w)
                    {
                       if (y < (sd->grid.h - 1))
                         {
                            x = 0;
                            y++;
                         }
                    }
               }
             evas_object_textgrid_update_add(sd->grid.obj, 0, sd->cursor.y,
                                             sd->grid.w, y - sd->cursor.y + 1);
          }
        preedit_x = x - sd->cursor.x;
        preedit_y = y - sd->cursor.y;
     }
   *preedit_xp = preedit_x;
   *preedit_yp = preedit_y;
}

/* {{{ Cursor */

/* "focus,in,noblink" does not stop a running blink, "focus,out" does. */
int
termio_cursor_focus_signals_get(Eina_Bool focused, Eina_Bool blink,
                                Eina_Bool focus_visuals,
                                const char *signals[2])
{
   if (focused)
     {
        signals[0] = blink ? "focus,in" : "focus,in,noblink";
        return 1;
     }
   signals[0] = "focus,out";
   if (focus_visuals)
     return 1;
   signals[1] = "focus,in,noblink";
   return 2;
}

double
termio_cursor_blink_left(int timeout, double since_key)
{
   if (timeout <= 0)
     return -1.0;
   if (since_key >= timeout)
     return 0.0;
   return timeout - since_key;
}

#if defined(BINARY_TYTEST)
int
tytest_cursor_focus_signals(void)
{
   const char *signals[2];
   int n;

   n = termio_cursor_focus_signals_get(EINA_TRUE, EINA_TRUE, EINA_TRUE,
                                       signals);
   assert(n == 1);
   assert(strcmp(signals[0], "focus,in") == 0);

   n = termio_cursor_focus_signals_get(EINA_TRUE, EINA_FALSE, EINA_TRUE,
                                       signals);
   assert(n == 1);
   assert(strcmp(signals[0], "focus,in,noblink") == 0);

   n = termio_cursor_focus_signals_get(EINA_FALSE, EINA_TRUE, EINA_TRUE,
                                       signals);
   assert(n == 1);
   assert(strcmp(signals[0], "focus,out") == 0);

   /* no focus visuals: keep the focused look, only stop the blink */
   n = termio_cursor_focus_signals_get(EINA_FALSE, EINA_TRUE, EINA_FALSE,
                                       signals);
   assert(n == 2);
   assert(strcmp(signals[0], "focus,out") == 0);
   assert(strcmp(signals[1], "focus,in,noblink") == 0);

   return 0;
}

int
tytest_cursor_blink_left(void)
{
   assert(termio_cursor_blink_left(0, 0.0) < 0.0);
   assert(termio_cursor_blink_left(0, 3600.0) < 0.0);
   assert(termio_cursor_blink_left(-5, 1.0) < 0.0);

   assert(termio_cursor_blink_left(10, 0.0) == 10.0);
   assert(termio_cursor_blink_left(10, 4.0) == 6.0);
   assert(termio_cursor_blink_left(10, 9.5) == 0.5);
   assert(termio_cursor_blink_left(10, 10.0) == 0.0);
   assert(termio_cursor_blink_left(10, 25.0) == 0.0);
   return 0;
}

static void
_link_feed(const char *str)
{
   tytest_common_feed(str, strlen(str));
}

/* A hovered link redrawn in place, as a program refreshing its screen does,
 * must move the hover to the new link instead of keeping a stale id. */
int
tytest_link_hover_follow(void)
{
   Termpty *ty = tytest_termpty_get();
   const char *link = "\033[H\033]8;;https://example.com\033\\example"
                      "\033]8;;\033\\";
   Termio *sd;
   Termcell *cell;
   int preedit_x = 0, preedit_y = 0;

   eina_init();
   ecore_init();
   tytest_common_init();
   tytest_termio_resize(ty->w, ty->h);
   sd = termio_get_from_obj(ty->obj);

   _link_feed("\033[2J");
   _link_feed(link);
   cell = termpty_cell_get(ty, 0, 2);
   assert(cell);
   assert(cell->att.link_id != 0);
   sd->mouse.cx = 2;
   sd->mouse.cy = 0;
   sd->link.id = cell->att.link_id;
   tytest_mouse_move_jobs_take();

   termio_internal_render(sd, 0, 0, &preedit_x, &preedit_y);
   assert(tytest_mouse_move_jobs_take() == 0);

   _link_feed(link);
   assert(cell->att.link_id != sd->link.id);
   termio_internal_render(sd, 0, 0, &preedit_x, &preedit_y);
   assert(tytest_mouse_move_jobs_take() == 1);

   /* not while the link's menu is open: the hover must outlive it */
   sd->link.id = cell->att.link_id;
   _link_feed(link);
   sd->ctxpopup = (Evas_Object *)sd;
   termio_internal_render(sd, 0, 0, &preedit_x, &preedit_y);
   assert(tytest_mouse_move_jobs_take() == 0);
   sd->ctxpopup = NULL;
   termio_internal_render(sd, 0, 0, &preedit_x, &preedit_y);
   assert(tytest_mouse_move_jobs_take() == 1);

   /* the link replaced by plain text: the hover must go too */
   sd->link.id = cell->att.link_id;
   _link_feed("\033[Hexample");
   termio_internal_render(sd, 0, 0, &preedit_x, &preedit_y);
   assert(tytest_mouse_move_jobs_take() == 1);

   sd->link.id = 0;
   tytest_common_shutdown();
   return 0;
}

/* Selection autoscroll: half a line per tick for each whole cell beyond
 * the edge, accelerating after a one second grace, capped at one screen
 * per tick and clamped at the bottom. */
int
tytest_selection_scroll_speed(void)
{
   Termpty *ty = tytest_termpty_get();
   Termio *sd;
   int i;

   eina_init();
   ecore_init();
   tytest_common_init();
   tytest_termio_resize(ty->w, ty->h);
   sd = termio_get_from_obj(ty->obj);
   /* fill the whole backlog so scrolling up is never stopped by its top */
   for (i = 0; i < TY_H - 1 + TY_BACKSIZE; i++)
     tytest_common_feed("x\r\n", 3);
   ty->selection.makesel = EINA_TRUE;
   sd->mouse_selection_scroll_accum = 0.0;
   sd->mouse_selection_scroll_cells = 0;

   /* just past the top edge: half a line per tick, one line every two ticks */
   test_set_mouse_pointer(35, 3);
   assert(_mouse_selection_scroll(sd) == EINA_TRUE);
   assert(sd->scroll == 0);
   _mouse_selection_scroll(sd);
   assert(sd->scroll == 1);
   assert(ty->selection.end.y == -1);

   /* 3.3 cells above the edge: 3 cells x 0.5 = 1.5 lines per tick */
   test_set_mouse_pointer(35, -44);
   sd->mouse_selection_scroll_accum = 0.0;
   _mouse_selection_scroll(sd);
   assert(sd->scroll == 2);
   _mouse_selection_scroll(sd);
   assert(sd->scroll == 4);
   assert(ty->selection.end.y == -4);

   /* still within the one second grace: no acceleration */
   sd->mouse_selection_scroll_start = ecore_time_get() - 0.9;
   sd->mouse_selection_scroll_accum = 0.0;
   _mouse_selection_scroll(sd);
   assert(sd->scroll == 5);

   /* held 3 s: accel 3, 3 cells x 3 x 0.5 = 4.5 lines */
   sd->mouse_selection_scroll_start = ecore_time_get() - 3.0;
   sd->mouse_selection_scroll_accum = 0.0;
   _mouse_selection_scroll(sd);
   assert(sd->scroll == 9);

   /* held long: accel capped at 8, 3 cells x 8 x 0.5 = 12 lines */
   sd->mouse_selection_scroll_start = ecore_time_get() - 100.0;
   sd->mouse_selection_scroll_accum = 0.0;
   _mouse_selection_scroll(sd);
   assert(sd->scroll == 21);

   /* moving to 4 cells out restarts the ramp: 4 x 0.5 = 2 lines */
   test_set_mouse_pointer(35, -60);
   sd->mouse_selection_scroll_accum = 0.0;
   _mouse_selection_scroll(sd);
   assert(sd->scroll == 23);

   /* far above the top edge: capped at one screen per tick */
   test_set_mouse_pointer(35, -2000);
   sd->mouse_selection_scroll_accum = 0.0;
   _mouse_selection_scroll(sd);
   assert(sd->scroll == 23 + TY_H);

   /* far below the bottom edge: 42 cells x 0.5 = 21 lines per tick, then
    * clamped at 0 */
   test_set_mouse_pointer(35, 1000);
   sd->mouse_selection_scroll_accum = 0.0;
   _mouse_selection_scroll(sd);
   assert(sd->scroll == 23 + TY_H - 21);
   _mouse_selection_scroll(sd);
   assert(sd->scroll == 23 + TY_H - 42);
   _mouse_selection_scroll(sd);
   assert(sd->scroll == 0);
   assert(ty->selection.end.y == TY_H - 1);

   /* no selection in progress: the timer stops */
   ty->selection.makesel = EINA_FALSE;
   assert(_mouse_selection_scroll(sd) == EINA_FALSE);
   assert(sd->scroll == 0);

   tytest_common_shutdown();
   return 0;
}

/* Selection autoscroll stops at the oldest line of the backlog */
int
tytest_selection_scroll_backlog_top(void)
{
   Termpty *ty = tytest_termpty_get();
   Termio *sd;
   int i;

   eina_init();
   ecore_init();
   tytest_common_init();
   tytest_termio_resize(ty->w, ty->h);
   sd = termio_get_from_obj(ty->obj);
   /* the last line stays on screen */
   for (i = 0; i < TY_H - 1 + 7; i++)
     tytest_common_feed("x\r\n", 3);
   ty->selection.makesel = EINA_TRUE;
   sd->mouse_selection_scroll_accum = 0.0;
   sd->mouse_selection_scroll_cells = 0;

   /* one screen per tick, but only 7 lines of backlog */
   test_set_mouse_pointer(35, -2000);
   _mouse_selection_scroll(sd);
   assert(sd->scroll == 7);
   assert(ty->selection.end.y == -7);
   _mouse_selection_scroll(sd);
   assert(sd->scroll == 7);
   assert(ty->selection.end.y == -7);

   tytest_common_shutdown();
   return 0;
}
#endif
/* }}} */
