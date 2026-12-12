#include "private.h"
#include <Elementary.h>
#include <stdint.h>
#include <assert.h>
#include "colors.h"
#include "color_names.h"
#include "termio.h"
#include "termpty.h"
#include "termptydbl.h"
#include "termptyesc.h"
#include "termptyops.h"
#include "termptyext.h"
#include "termptynotify.h"
#include "termptystatus.h"
#include "termptytcap.h"
#include "simd/simd.h"
#include "theme.h"
#if defined(BINARY_TYTEST) || defined(BINARY_TYFUZZ)
#include "tytest.h"
#include "tytest_common.h"
#endif
#include "utils.h"
#include "uri_decode.h"
#include <limits.h>
#include <unistd.h>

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

#define ST 0x9c // String Terminator
#define BEL 0x07 // Bell
#define ESC 033 // Escape
#define CAN 0x18 // Cancel
#define SUB 0x1a // Substitute
#define CSI 0x9b
#define OSC 0x9d
#define APC 0x9f
#define DEL 0x7f


/* XXX: all handle_ functions return the number of bytes successfully read, 0
 * if not enough bytes could be read
 */

static const char *const ASCII_CHARS_TABLE[] =
{
   "NUL", // '\0'
   "SOH", // '\001'
   "STX", // '\002'
   "ETX", // '\003'
   "EOT", // '\004'
   "ENQ", // '\005'
   "ACK", // '\006'
   "BEL", // '\007'
   "BS",  // '\010'
   "HT",  // '\011'
   "LF",  // '\012'
   "VT",  // '\013'
   "FF",  // '\014'
   "CR" , // '\015'
   "SO",  // '\016'
   "SI",  // '\017'
   "DLE", // '\020'
   "DC1", // '\021'
   "DC2", // '\022'
   "DC3", // '\023'
   "DC4", // '\024'
   "NAK", // '\025'
   "SYN", // '\026'
   "ETB", // '\027'
   "CAN", // '\030'
   "EM",  // '\031'
   "SUB", // '\032'
   "ESC", // '\033'
   "FS",  // '\034'
   "GS",  // '\035'
   "RS",  // '\036'
   "US"   // '\037'
};

const char * EINA_PURE
termptyesc_safechar(const unsigned int c)
{
   static char _str[9];

   // This should avoid 'BEL' and 'ESC' in particular, which would
   // have side effects in the parent terminal (esp. ESC).
   if (c < (sizeof(ASCII_CHARS_TABLE) / sizeof(ASCII_CHARS_TABLE[0])))
     return ASCII_CHARS_TABLE[c];

   if (c == DEL)
     return "DEL";

   // The rest should be safe (?)
   snprintf(_str, 9, "%c", c);
   _str[8] = '\0';
   return _str;
}

/* Render a run of printable codepoints into one DBG line. Checks the level
 * itself, since it is the formatting loop that needs skipping. Long runs are
 * truncated. */
#if defined(EINA_LOG_LEVEL_MAXIMUM)
static void
_log_text_run(const Eina_Unicode *c EINA_UNUSED, int len EINA_UNUSED)
{
}
#else
static void
_log_text_run(const Eina_Unicode *c, int len)
{
   char buf[512];
   int i, n = 0;

   /* Binaries that compile logging out never register the domain, so asking
    * about its level would trip eina's safety check. */
   if (EINA_LIKELY(!eina_log_domain_level_check(_termpty_log_dom,
                                                EINA_LOG_LEVEL_DBG)))
     return;

   for (i = 0; i < len; i++)
     {
        /* termptyesc_safechar() returns a pointer to its own static buffer, so
         * copy before calling it again. */
        const char *s = termptyesc_safechar(c[i]);
        int l = strlen(s);

        if (n + l >= (int)sizeof(buf) - 1) break;
        memcpy(buf + n, s, l);
        n += l;
     }
   buf[n] = '\0';

   if (i < len)
     DBG("txt: [%s...] (%d codepoints)", buf, len);
   else
     DBG("txt: [%s]", buf);
}
#endif

static Eina_Bool
_cursor_is_within_margins(const Termpty *ty)
{
   return !(
      ((ty->termstate.top_margin > 0)
       && (ty->cursor_state.cy < ty->termstate.top_margin))
      || ((ty->termstate.bottom_margin > 0)
          && (ty->cursor_state.cy >= ty->termstate.bottom_margin))
      || ((ty->termstate.left_margin > 0)
          && (ty->cursor_state.cx < ty->termstate.left_margin))
      || ((ty->termstate.right_margin > 0)
          && (ty->cursor_state.cx >= ty->termstate.right_margin))
      );
}

enum esc_arg_error {
     ESC_ARG_NO_VALUE = 1,
     ESC_ARG_ERROR = 2
};

/* sub_follows is set when the argument returned was terminated by ':',
 * meaning the next argument is a subparameter of it */
static int
_csi_arg_get_subparam(Termpty *ty, Eina_Unicode **ptr, Eina_Bool *sub_follows)
{
   Eina_Unicode *b = *ptr;
   int sum = 0;

   *sub_follows = EINA_FALSE;

   if ((b == NULL) || (*b == '\0'))
     {
        *ptr = NULL;
        return -ESC_ARG_NO_VALUE;
     }

   /* Skip potential '?', '>'.... */
   while ((*b) && ( (*b) != ';' && ((*b) < '0' || (*b) > '9')))
     b++;

   if (*b == ';')
     {
        b++;
        *ptr = b;
        return -ESC_ARG_NO_VALUE;
     }

   if (*b == '\0')
     {
        *ptr = NULL;
        return -ESC_ARG_NO_VALUE;
     }

   while ((*b >= '0') && (*b <= '9'))
     {
        /* The digit-by-digit add overflows int exactly at
         * INT32_MAX/10,9 / INT32_MAX, so the boundary has to be
         * checked before the add, not just past it. */
        if ((sum > INT32_MAX / 10) ||
            ((sum == INT32_MAX / 10) && (*b - '0' > INT32_MAX % 10)))
          {
             ERR("Invalid sequence: argument is too large");
             ty->decoding_error = EINA_TRUE;
             goto error;
          }
        sum *= 10;
        sum += *b - '0';
        b++;
     }

   if ((*b == ';') || (*b == ':'))
     {
        *sub_follows = (*b == ':');
        if (b[1])
          b++;
        *ptr = b;
     }
   else if (*b == '\0')
     {
        *ptr = NULL;
     }
   else
     {
        *ptr = b;
     }
   return sum;

error:
   ERR("Invalid CSI argument");
   ty->decoding_error = EINA_TRUE;
   *ptr = NULL;
   return -ESC_ARG_ERROR;
}

static int
_csi_arg_get(Termpty *ty, Eina_Unicode **ptr)
{
   Eina_Bool sub_follows;

   return _csi_arg_get_subparam(ty, ptr, &sub_follows);
}

static Eina_Bool
_csi_subparams_skip(Termpty *ty, Eina_Unicode **ptr,
                    Eina_Bool *sub_follows)
{
   while (*sub_follows)
     {
        if (_csi_arg_get_subparam(ty, ptr, sub_follows) == -ESC_ARG_ERROR)
          return EINA_FALSE;
     }
   return EINA_TRUE;
}

static void
_tab_forward(Termpty *ty, int n)
{
   int cx = ty->cursor_state.cx;

   for (; n > 0; n--)
     {
        do
          {
             cx++;
          }
        while ((cx < ty->w) && (!TAB_TEST(ty, cx)));
     }

   ty->cursor_state.cx = cx;
   TERMPTY_RESTRICT_FIELD(ty->cursor_state.cx, 0, ty->w);
}

static void
_cursor_to_start_of_line(Termpty *ty)
{
   // a cursor left of the left margin goes to column 0
   if ((ty->termstate.restrict_cursor) ||
       (ty->cursor_state.cx >= ty->termstate.left_margin))
     ty->cursor_state.cx = ty->termstate.left_margin;
   else
     ty->cursor_state.cx = 0;
}

/* Map the character set Gn into GL */
static void
_charset_lock(Termpty *ty, int n)
{
   ty->termstate.charset = n;
   ty->termstate.charsetch = ty->termstate.chset[n];
}

static void
_handle_cursor_control(Termpty *ty, const Eina_Unicode *cc)
{
   Termcell *cell;

   switch (*cc)
     {
      case 0x07: // BEL '\a' (bell)
        DBG("->BEL");
         if (ty->cb.bell.func) ty->cb.bell.func(ty->cb.bell.data);
         return;
      case 0x08: // BS  '\b' (backspace)
         DBG("->BS");
         ty->cursor_state.wrapnext = 0;
         ty->cursor_state.cx--;
         TERMPTY_RESTRICT_FIELD(ty->cursor_state.cx, 0, ty->w);
         return;
      case 0x09: // HT  '\t' (horizontal tab)
         DBG("->HT");
         cell = &(TERMPTY_SCREEN(ty, ty->cursor_state.cx, ty->cursor_state.cy));
         cell->att.tab_inserted = 1;
         _tab_forward(ty, 1);
         cell = &(TERMPTY_SCREEN(ty, MAX(ty->cursor_state.cx - 1, 0),
                                 ty->cursor_state.cy));
         cell->att.tab_last = 1;
         return;
      case 0x0a: // LF  '\n' (new line)
      case 0x0b: // VT  '\v' (vertical tab)
      case 0x0c: // FF  '\f' (form feed)
         DBG("->LF");
         ty->cursor_state.wrapnext = 0;
         if (ty->termstate.crlf)
           _cursor_to_start_of_line(ty);
         ty->cursor_state.cy++;
         termpty_text_scroll_test(ty);
         return;
      case 0x0d: // CR  '\r' (carriage ret)
         DBG("->CR");
         if (ty->cursor_state.cx != 0)
           {
              ty->termstate.had_cr_x = ty->cursor_state.cx;
              ty->termstate.had_cr_y = ty->cursor_state.cy;
              ty->cursor_state.wrapnext = 0;
           }
         _cursor_to_start_of_line(ty);
         return;
      /* only reached from within a CSI, which xterm executes them in */
      case 0x0e: // SO
         _charset_lock(ty, 1);
         return;
      case 0x0f: // SI
         _charset_lock(ty, 0);
         return;
      default:
         return;
     }
}

/* Forward declaration: defined in the Synchronized Output section below. */
static void _sync_output_end(Termpty *ty);

static void
_switch_to_alternative_screen(Termpty *ty, int mode)
{
   /* An alt-buffer switch invalidates the sync window; the app will re-bracket. */
   if (ty->sync_output.active)
     _sync_output_end(ty);
   /* a full-screen program that exits without resetting its pointer shape
    * must not leave it behind */
   if (ty->altbuf && !mode)
     termpty_pointer_shape_reset(ty);
   // swap screen content now
   if (mode != ty->altbuf)
     termpty_screen_swap(ty);
}

static void
_move_cursor_to_origin(Termpty *ty)
{
  if (ty->termstate.restrict_cursor)
    {
      ty->cursor_state.cx = ty->termstate.left_margin;
      TERMPTY_RESTRICT_FIELD(ty->cursor_state.cx, 0, ty->w);
      ty->cursor_state.cy = ty->termstate.top_margin;
      TERMPTY_RESTRICT_FIELD(ty->cursor_state.cy, 0, ty->h);
    }
  else
    {
      ty->cursor_state.cx = 0;
      ty->cursor_state.cy = 0;
    }
}


/* --- Synchronized Output (DECSET/DECRST 2026) helpers --- */

static void
_sync_output_end(Termpty *ty)
{
   if (!ty->sync_output.active) return;

   /* Drop active first: accessor calls during teardown fall through to live. */
   ty->sync_output.active = EINA_FALSE;
   if (ty->sync_output.watchdog)
     {
        ecore_timer_del(ty->sync_output.watchdog);
        ty->sync_output.watchdog = NULL;
     }
   termpty_sync_output_snapshot_free(ty);
   /* Nudge the change pipeline so the renderer paints the now-live cells. */
   if (ty->cb.change.func)
     ty->cb.change.func(ty->cb.change.data);
}

static Eina_Bool
_sync_output_watchdog_cb(void *data)
{
   Termpty *ty = data;

   WRN("Synchronized Output watchdog fired — ESU missing after 150 ms, "
       "forcing render (mode 2026)");
   ty->sync_output.watchdog = NULL; /* timer owns itself; NULL before _end */
   _sync_output_end(ty);
   return ECORE_CALLBACK_CANCEL;
}

static void
_sync_output_begin(Termpty *ty)
{
   if (ty->sync_output.active)
     {
        /* Nested BSU: ignore but reset the watchdog deadline. */
        if (ty->sync_output.watchdog)
          ecore_timer_reset(ty->sync_output.watchdog);
        return;
     }

   {
      int y;
      Termcell **rows = calloc(ty->h, sizeof(Termcell *));
      if (!rows)
        {
           /* Allocation failure: skip sync, render live. */
           return;
        }
      for (y = 0; y < ty->h; y++)
        {
           Termcell *snap = malloc(ty->w * sizeof(Termcell));
           if (!snap)
             {
                /* Partial snapshot: free what we have and bail out. */
                int k;
                for (k = 0; k < y; k++) free(rows[k]);
                free(rows);
                return;
             }
           /* Snapshot row y from the live circular screen buffer. */
           memcpy(snap, &(TERMPTY_SCREEN(ty, 0, y)), ty->w * sizeof(Termcell));
           rows[y] = snap;
        }
      ty->sync_output.shadow_rows = rows;
   }
   ty->sync_output.shadow_h = ty->h;
   ty->sync_output.shadow_w = ty->w;
   ty->sync_output.shadow_cur_x = ty->cursor_state.cx;
   ty->sync_output.shadow_cur_y = ty->cursor_state.cy;
   ty->sync_output.shadow_cur_hidden = ty->termstate.hide_cursor;
   ty->sync_output.active = EINA_TRUE;
   ty->sync_output.watchdog =
      ecore_timer_add(0.150, _sync_output_watchdog_cb, ty);
}

/* --------------------------------------------------------- */

/* Set or reset one DEC private mode (one DECSET/DECRST parameter). */
static void
_dec_private_mode_set(Termpty *ty, int arg, Eina_Bool mode)
{
   // complete-ish list here:
   // http://ttssh2.sourceforge.jp/manual/en/about/ctrlseq.html
   switch (arg)
     {
      /* TODO: -ESC_ARG_NO_VALUE */
      case 1:
         ty->termstate.appcursor = mode;
         break;
      case 2:
         DBG("DECANM: no VT52 mode, ignored (%i)", mode);
         break;
      case 3: // 132 column mode… should we handle this?
#if defined(SUPPORT_80_132_COLUMNS)
         if (ty->termstate.att.is_80_132_mode_allowed)
           {
              /* ONLY FOR TESTING PURPOSE FTM */
              Evas_Object *wn;
              int w, h;

              wn = termio_win_get(ty->obj);
              elm_win_size_step_get(wn, &w, &h);
              evas_object_resize(wn,
                                 4 +
                                 (mode ? 132 : 80) * w,
                                 4 + ty->h * h);
              termpty_resize(ty, mode ? 132 : 80,
                             ty->h);
              termpty_reset_state(ty);
              termpty_clear_screen(ty,
                                   TERMPTY_CLR_ALL);
           }
#endif
         break;
      case 4:
         DBG("scrolling mode (DECSCLM): %i (always fast mode)", mode);
         break;
      case 5:
         ty->termstate.reverse = mode;
         break;
      case 6:
         /* DECOM */
         if (mode)
           {
              /* set, within margins */
              ty->termstate.restrict_cursor = 1;
           }
         else
           {
              ty->termstate.restrict_cursor = 0;
           }
         _move_cursor_to_origin(ty);
         DBG("DECOM: mode (%d): cursor is at 0,0"
             " cursor limited to screen/start point"
             " for line #'s depends on top margin",
             mode);
         break;
      case 7:
         DBG("DECAWM: set/reset wrap mode to %i", mode);
         ty->termstate.wrap = mode;
         break;
      case 8:
         ty->termstate.no_autorepeat = !mode;
         DBG("DECARM - auto repeat %i", mode);
         break;
      case 9:
         DBG("set mouse (X10) %i", mode);
         if (mode) ty->mouse_mode = MOUSE_X10;
         else ty->mouse_mode = MOUSE_OFF;
         break;
      case 12: // ignore
         WRN("TODO: set blinking cursor to (stop?) %i or local echo (ignored)", mode);
         break;
      case 19: // never seen this - what to do?
         WRN("TODO: set print extent to full screen");
         ty->decoding_error = EINA_TRUE;
         break;
      case 20: // crfl==1 -> cur moves to col 0 on LF, FF or VT, ==0 -> mode is cr+lf
         ty->termstate.crlf = mode;
         break;
      case 25:
         ty->termstate.hide_cursor = !mode;
         DBG("hide cursor: %d", !mode);
         break;
      case 30: // ignore
         WRN("TODO: set scrollbar mapping %i", mode);
         ty->decoding_error = EINA_TRUE;
         break;
      case 33: // ignore
         WRN("TODO: Stop cursor blink %i", mode);
         break;
      case 34: // ignore
         WRN("TODO: Underline cursor mode %i", mode);
         ty->decoding_error = EINA_TRUE;
         break;
      case 35: // ignore
         WRN("TODO: set shift keys %i", mode);
         ty->decoding_error = EINA_TRUE;
         break;
      case 38: // ignore
         WRN("TODO: switch to tek window %i", mode);
         ty->decoding_error = EINA_TRUE;
         break;
      case 40:
         DBG("Allow 80 -> 132 Mode %i", mode);
#if defined(SUPPORT_80_132_COLUMNS)
         ty->termstate.att.is_80_132_mode_allowed = mode;
#endif
         break;
      case 45: // ignore
         WRN("TODO: Reverse-wraparound Mode");
         ty->decoding_error = EINA_TRUE;
         break;
      case 47:
         _switch_to_alternative_screen(ty, mode);
         break;
      case 59: // ignore
         WRN("TODO: kanji terminal mode %i", mode);
         ty->decoding_error = EINA_TRUE;
         break;
      case 66:
         WRN("TODO: app keypad mode %i", mode);
         ty->decoding_error = EINA_TRUE;
         break;
      case 67:
         ty->termstate.send_bs = mode;
         DBG("backspace send bs not del = %i", mode);
         break;
      case 69:
         ty->termstate.lr_margins = mode;
         if (!mode)
           {
              ty->termstate.left_margin = 0;
              ty->termstate.right_margin = 0;
           }
         break;
      case 98:
         DBG("DECARSM Set/Reset Auto Resize Mode: %d", mode);
         break;
      case 100:
         DBG("DECAAM Set/Reset Auto Answerback Mode: %d", mode);
         break;
      case 101:
         DBG("DECCANSM Set/Reset Conceal Answerback Message Mode: %d", mode);
         break;
      case 109:
         DBG("DECCAPSLK Set/Reset Caps Lock Mode: %d", mode);
         break;
      case 1000:
         if (mode) ty->mouse_mode = MOUSE_NORMAL;
         else ty->mouse_mode = MOUSE_OFF;
         DBG("set mouse (press+release only) to %i", mode);
         break;
      case 1001:
         WRN("TODO: x11 mouse highlighting %i", mode);
         ty->decoding_error = EINA_TRUE;
         break;
      case 1002:
         if (mode) ty->mouse_mode = MOUSE_NORMAL_BTN_MOVE;
         else ty->mouse_mode = MOUSE_OFF;
         DBG("set mouse (press+release+motion while pressed) %i", mode);
         break;
      case 1003:
         if (mode) ty->mouse_mode = MOUSE_NORMAL_ALL_MOVE;
         else ty->mouse_mode = MOUSE_OFF;
         DBG("set mouse (press+release+all motion) %i", mode);
         break;
      case 1004:
         DBG("%s focus reporting", mode ? "enable" : "disable");
         if (mode)
           {
              ty->focus_reporting = EINA_TRUE;
              termpty_focus_report(ty, termio_is_focused(ty->obj));
           }
         else
           {
              ty->focus_reporting = EINA_FALSE;
           }
         break;
      case 1005:
         if (mode) ty->mouse_ext = MOUSE_EXT_UTF8;
         else ty->mouse_ext = MOUSE_EXT_NONE;
         DBG("set mouse (xterm utf8 style) %i", mode);
         break;
      case 1006:
         if (mode) ty->mouse_ext = MOUSE_EXT_SGR;
         else ty->mouse_ext = MOUSE_EXT_NONE;
         DBG("set mouse (xterm sgr style) %i", mode);
         break;
      case 1007: /* alternate scroll: on the alternate screen with
                  * no mouse reporting, the wheel sends cursor
                  * keys instead of scrolling the history */
         DBG("alternate scroll mode %i", mode);
         ty->termstate.alternate_scroll = mode;
         break;
      case 1010: // ignore
         WRN("TODO: set home on tty output %i", mode);
         ty->decoding_error = EINA_TRUE;
         break;
      case 1012: // ignore
         WRN("TODO: set home on tty input %i", mode);
         ty->decoding_error = EINA_TRUE;
         break;
      case 1015:
         if (mode) ty->mouse_ext = MOUSE_EXT_URXVT;
         else ty->mouse_ext = MOUSE_EXT_NONE;
         DBG("set mouse (rxvt-unicode style) %i", mode);
         break;
      case 1016: /* SGR-Pixels mouse: never set, so reset is done */
         if (mode)
           {
              WRN("SGR-Pixels mouse (1016) not supported");
              ty->decoding_error = EINA_TRUE;
           }
         break;
      case 1034: // ignore
         /* libreadline6 emits it but it shouldn't.
            See http://bugs.debian.org/cgi-bin/bugreport.cgi?bug=577012
            */
         WRN("Ignored screen mode %i", arg);
         break;
      case 1035:
         DBG("%s numLock mode", mode ? "enable" : "disable");
         ty->termstate.numlock_mode = mode;
         break;
      case 1047:
         if (!mode && ty->altbuf)
           /* clear screen before switching back to normal */
           termpty_clear_screen(ty, TERMPTY_CLR_ALL);
         _switch_to_alternative_screen(ty, mode);
         break;
      case 1048:
         termpty_cursor_copy(ty, mode);
         break;
      case 1049:
         if (mode)
           {
              // switch to altbuf
              termpty_cursor_copy(ty, mode);
              _switch_to_alternative_screen(ty, mode);
              if (ty->altbuf)
                /* clear screen before switching back to normal */
                termpty_clear_screen(ty, TERMPTY_CLR_ALL);
           }
         else
           {
              if (ty->altbuf)
                /* clear screen before switching back to normal */
                termpty_clear_screen(ty, TERMPTY_CLR_ALL);
              _switch_to_alternative_screen(ty, mode);
              termpty_cursor_copy(ty, mode);
           }
         break;
      case 2004:
         ty->bracketed_paste = mode;
         break;
      case 2026: /* Synchronized Output (BSU/ESU) */
         if (mode)
           _sync_output_begin(ty);
         else
           _sync_output_end(ty);
         break;
      case 2027: /* grapheme cluster processing (Contour's
                 * terminal-unicode-core): not implemented, cells
                 * hold one codepoint each. DECRQM reports 4. */
         DBG("grapheme cluster mode %i ignored: not supported",
             mode);
         break;
      case 2031: /* colour scheme change reporting */
         ty->color_scheme_reporting = mode;
         break;
      case 2048: /* in-band resize reports, one at once on set */
         ty->in_band_resize = mode;
         if (mode)
           termpty_size_report(ty);
         break;
      case 7700: // ignore
         WRN("TODO: ambiguous width reporting %i", mode);
         ty->decoding_error = EINA_TRUE;
         break;
      case 7727:
         DBG("%s application escape mode", mode ? "enable" : "disable");
         ty->termstate.esc_keycode = !!mode;
         break;
      case 7728:
         DBG("%s alternate escape", mode ? "enable" : "disable");
         ty->termstate.alternate_esc = !!mode;
         break;
      case 7766: // ignore
         WRN("TODO: %s scrollbar", mode ? "hide" : "show");
         ty->decoding_error = EINA_TRUE;
         break;
      case 7783: // ignore
         WRN("TODO: shortcut override mode %i", mode);
         ty->decoding_error = EINA_TRUE;
         break;
      case 7786: // ignore
         EINA_FALLTHROUGH;
      case 7787: // ignore
         WRN("TODO: enable mouse wheel -> cursor key xlation %i", mode);
         ty->decoding_error = EINA_TRUE;
         break;
      default:
         WRN("Unhandled DEC Private Reset Mode arg %i", arg);
         ty->decoding_error = EINA_TRUE;
         break;
     }
}

static void
_handle_esc_csi_reset_mode(Termpty *ty, Eina_Unicode cc, Eina_Unicode *b,
                           const Eina_Unicode * const end)
{
   Eina_Bool mode = EINA_FALSE;
   Eina_Bool priv = EINA_FALSE;
   int arg;

   if (cc == 'h')
     mode = EINA_TRUE;
   if (*b == '?')
     {
        priv = EINA_TRUE;
        b++;
     }
   if (priv) /* DEC Private Mode Set/Reset (DECSET/DECRST) */
     {
        while (b && b <= end)
          {
             arg = _csi_arg_get(ty, &b);
             if (arg == -ESC_ARG_ERROR)
               return;
             _dec_private_mode_set(ty, arg, mode);
          }
     }
   else /* Reset Mode (RM) */
     {
        while (b && b <= end)
          {
             arg = _csi_arg_get(ty, &b);

             switch (arg)
               {
                case -ESC_ARG_ERROR:
                   return;
              /* TODO: -ESC_ARG_NO_VALUE */
                case 1:
                   ty->termstate.appcursor = mode;
                   break;
                case 2:
                   DBG("KAM: keyboard %s", mode ? "locked" : "unlocked");
                   ty->termstate.kbd_lock = mode;
                   break;
                case 3:
                   WRN("CRM - Show Control Character Mode: %i", mode);
                   ty->decoding_error = EINA_TRUE;
                   break;
                case 4:
                   DBG("set insert mode to %i", mode);
                   ty->termstate.insert = mode;
                   break;
                case 34:
                   WRN("TODO: hebrew keyboard mapping: %i", mode);
                   ty->decoding_error = EINA_TRUE;
                   break;
                case 36:
                   WRN("TODO: hebrew encoding mode: %i", mode);
                   ty->decoding_error = EINA_TRUE;
                   break;
                default:
                   WRN("Unhandled ANSI Reset Mode arg %i", arg);
                   ty->decoding_error = EINA_TRUE;
               }
          }
     }
}

/* DECRPM reply values, from DEC STD 070 / VT510,
 * https://vt100.net/docs/vt510-rm/DECRPM.html */
enum decrpm_status
{
   DECRPM_NOT_RECOGNIZED = 0,
   DECRPM_SET = 1,
   DECRPM_RESET = 2,
   DECRPM_PERMANENTLY_SET = 3,
   DECRPM_PERMANENTLY_RESET = 4
};

static enum decrpm_status
_decrpm_from_bool(Eina_Bool is_set)
{
   return is_set ? DECRPM_SET : DECRPM_RESET;
}

static enum decrpm_status
_dec_private_mode_status(const Termpty *ty, int mode)
{
   switch (mode)
     {
      case 1:
         return _decrpm_from_bool(ty->termstate.appcursor);
      case 2: /* DECANM: there is no VT52 mode, always ANSI */
         return DECRPM_PERMANENTLY_SET;
      case 3: /* DECCOLM */
#if defined(SUPPORT_80_132_COLUMNS)
         return _decrpm_from_bool(ty->w == 132);
#else
         return DECRPM_PERMANENTLY_RESET;
#endif
      case 4: /* DECSCLM: always jump scrolling */
         return DECRPM_PERMANENTLY_RESET;
      case 5:
         return _decrpm_from_bool(ty->termstate.reverse);
      case 6:
         return _decrpm_from_bool(ty->termstate.restrict_cursor);
      case 7:
         return _decrpm_from_bool(ty->termstate.wrap);
      case 8:
         return _decrpm_from_bool(!ty->termstate.no_autorepeat);
      case 9:
         return _decrpm_from_bool(ty->mouse_mode == MOUSE_X10);
      case 12: /* blinking cursor: accepted and ignored */
         return DECRPM_NOT_RECOGNIZED;
      case 20:
         return _decrpm_from_bool(ty->termstate.crlf);
      case 25:
         return _decrpm_from_bool(!ty->termstate.hide_cursor);
      case 40:
#if defined(SUPPORT_80_132_COLUMNS)
         return _decrpm_from_bool(ty->termstate.att.is_80_132_mode_allowed);
#else
         return DECRPM_PERMANENTLY_RESET;
#endif
      case 47:
         return _decrpm_from_bool(ty->altbuf);
      case 66: /* DECNKM is a TODO */
         return DECRPM_NOT_RECOGNIZED;
      case 67:
         return _decrpm_from_bool(ty->termstate.send_bs);
      case 69:
         return _decrpm_from_bool(ty->termstate.lr_margins);
      case 1000:
         return _decrpm_from_bool(ty->mouse_mode == MOUSE_NORMAL);
      case 1002:
         return _decrpm_from_bool(ty->mouse_mode == MOUSE_NORMAL_BTN_MOVE);
      case 1003:
         return _decrpm_from_bool(ty->mouse_mode == MOUSE_NORMAL_ALL_MOVE);
      case 1004:
         return _decrpm_from_bool(ty->focus_reporting);
      case 1005:
         return _decrpm_from_bool(ty->mouse_ext == MOUSE_EXT_UTF8);
      case 1006:
         return _decrpm_from_bool(ty->mouse_ext == MOUSE_EXT_SGR);
      case 1007: /* alternate scroll */
         return _decrpm_from_bool(ty->termstate.alternate_scroll);
      case 1015:
         return _decrpm_from_bool(ty->mouse_ext == MOUSE_EXT_URXVT);
      case 1016: /* SGR with pixel coordinates, not implemented */
         return DECRPM_NOT_RECOGNIZED;
      case 1034: /* eightBitInput: Alt always sends ESC */
         return DECRPM_PERMANENTLY_RESET;
      case 1035: /* numLock: set, Num_Lock overrides DECPAM */
         return _decrpm_from_bool(ty->termstate.numlock_mode);
      case 1047:
         return _decrpm_from_bool(ty->altbuf);
      case 1048: /* save cursor is an action, there is no state to report */
         return DECRPM_NOT_RECOGNIZED;
      case 1049:
         return _decrpm_from_bool(ty->altbuf);
      case 2004:
         return _decrpm_from_bool(ty->bracketed_paste);
      case 2026:
         return _decrpm_from_bool(ty->sync_output.active);
      case 2027: /* grapheme clustering is not implemented */
         return DECRPM_PERMANENTLY_RESET;
      case 2031:
         return _decrpm_from_bool(ty->color_scheme_reporting);
      case 2048:
         return _decrpm_from_bool(ty->in_band_resize);
      case 7727:
         return _decrpm_from_bool(ty->termstate.esc_keycode);
      case 7728:
         return _decrpm_from_bool(ty->termstate.alternate_esc);
      default:
         return DECRPM_NOT_RECOGNIZED;
     }
}

/* XTSAVE / XTRESTORE cache, one level (CSI ? Pm s / CSI ? Pm r) */

/* one bit per entry of saved_modes; must match _dec_private_mode_status()
 * answering SET/RESET, minus the slotted modes in _xtsave_mode() below */
static const int _xtsave_modes[] =
{
   1, 5, 6, 7, 8, 20, 25, 67, 69,
   1004, 1007, 1035,
   2004, 2026, 2031, 2048,
   7727, 7728,
};

_Static_assert(EINA_C_ARRAY_LENGTH(_xtsave_modes) <= 64,
               "saved_modes is a uint64_t bitmask");

/* DECSET parameter whose set value is this mouse tracking mode */
static int
_mouse_mode_arg(unsigned int mouse_mode)
{
   switch (mouse_mode)
     {
      case MOUSE_X10: return 9;
      case MOUSE_NORMAL: return 1000;
      case MOUSE_NORMAL_BTN_MOVE: return 1002;
      case MOUSE_NORMAL_ALL_MOVE: return 1003;
      default: return 1000;
     }
}

static int
_mouse_ext_arg(unsigned int mouse_ext)
{
   switch (mouse_ext)
     {
      case MOUSE_EXT_UTF8: return 1005;
      case MOUSE_EXT_SGR: return 1006;
      case MOUSE_EXT_URXVT: return 1015;
      default: return 1005;
     }
}

/* save or restore one parameter; restore goes through the DECSET/DECRST
 * setter, and only when the saved value differs from the current one */
static void
_xtsave_mode(Termpty *ty, int arg, Eina_Bool save)
{
   size_t i;

   switch (arg)
     {
      case 9: case 1000: case 1002: case 1003:
         /* one slot for the whole tracking mode: DECRST 1000 clears any */
         if (save)
           ty->saved_mouse_mode = ty->mouse_mode;
         else if (ty->saved_mouse_mode != ty->mouse_mode)
           _dec_private_mode_set(ty, _mouse_mode_arg(ty->saved_mouse_mode),
                                 ty->saved_mouse_mode != MOUSE_OFF);
         return;
      case 1005: case 1006: case 1015:
         if (save)
           ty->saved_mouse_ext = ty->mouse_ext;
         else if (ty->saved_mouse_ext != ty->mouse_ext)
           _dec_private_mode_set(ty, _mouse_ext_arg(ty->saved_mouse_ext),
                                 ty->saved_mouse_ext != MOUSE_EXT_NONE);
         return;
      case 47: case 1047: case 1049:
         /* one slot for the alternate screen; restore switches the buffer
          * only, without the clear and cursor save of DECSET 1049 */
         if (save)
           ty->saved_altbuf = ty->altbuf;
         else if (ty->saved_altbuf != ty->altbuf)
           _switch_to_alternative_screen(ty, ty->saved_altbuf);
         return;
      case 1048:
         /* not a state: save and restore the cursor, as SCOSC/SCORC */
         termpty_cursor_copy(ty, save);
         return;
      default:
         break;
     }
   for (i = 0; i < EINA_C_ARRAY_LENGTH(_xtsave_modes); i++)
     {
        if (_xtsave_modes[i] != arg)
          continue;
        if (save)
          {
             if (_dec_private_mode_status(ty, arg) == DECRPM_SET)
               ty->saved_modes |=  (uint64_t)1 << i;
             else
               ty->saved_modes &= ~((uint64_t)1 << i);
          }
        else
          {
             Eina_Bool saved = (ty->saved_modes & ((uint64_t)1 << i)) != 0;
             Eina_Bool cur = _dec_private_mode_status(ty, arg) == DECRPM_SET;

             if (saved != cur)
               _dec_private_mode_set(ty, arg, saved);
          }
        return;
     }
   /* only a mode DECRQM does not recognize is an error; a handled mode with
    * a fixed value (permanently set/reset) simply has nothing to save */
   if (_dec_private_mode_status(ty, arg) == DECRPM_NOT_RECOGNIZED)
     {
        WRN("XTSAVE/XTRESTORE: unhandled mode %i", arg);
        ty->decoding_error = EINA_TRUE;
     }
}

static void
_handle_esc_csi_xtsave(Termpty *ty, Eina_Unicode **ptr,
                       const Eina_Unicode * const end, Eina_Bool save)
{
   Eina_Unicode *b = *ptr;
   int arg;

   b++; /* skip the '?' */
   while (b && b <= end)
     {
        arg = _csi_arg_get(ty, &b);
        if (arg == -ESC_ARG_ERROR)
          return;
        if (arg == -ESC_ARG_NO_VALUE)
          continue;
        _xtsave_mode(ty, arg, save);
     }
}

/* RIS and init restart the cache at a snapshot of the mode defaults */
void
termpty_xtsave_reset(Termpty *ty)
{
   size_t i;

   ty->saved_modes = 0;
   for (i = 0; i < EINA_C_ARRAY_LENGTH(_xtsave_modes); i++)
     if (_dec_private_mode_status(ty, _xtsave_modes[i]) == DECRPM_SET)
       ty->saved_modes |= (uint64_t)1 << i;
   ty->saved_mouse_mode = ty->mouse_mode;
   ty->saved_mouse_ext = ty->mouse_ext;
   ty->saved_altbuf = ty->altbuf;
}

static enum decrpm_status
_ansi_mode_status(const Termpty *ty, int mode)
{
   switch (mode)
     {
      case 2:
         return _decrpm_from_bool(ty->termstate.kbd_lock);
      case 4:
         return _decrpm_from_bool(ty->termstate.insert);
      default:
         return DECRPM_NOT_RECOGNIZED;
     }
}

static void
_handle_esc_csi_decrqm(Termpty *ty, Eina_Unicode **ptr)
{
   Eina_Unicode *b = *ptr;
   Eina_Bool priv = (*b == '?');
   enum decrpm_status status;
   char bf[32];
   int len, mode;

   if (priv)
     b++;
   if ((*b < '0') || (*b > '9'))
     return;
   mode = _csi_arg_get(ty, &b);
   if (mode < 0)
     return;
   if (priv)
     status = _dec_private_mode_status(ty, mode);
   else
     status = _ansi_mode_status(ty, mode);
   len = snprintf(bf, sizeof(bf), "\033[%s%d;%d$y",
                  priv ? "?" : "", mode, (int)status);
   termpty_write(ty, bf, len);
}

static int
_csi_truecolor_arg_get(Termpty *ty, Eina_Unicode **ptr)
{
   Eina_Unicode *b = *ptr;
   int sum = 0;
   char separator;

   if ((b == NULL) || (*b == '\0'))
     {
        *ptr = NULL;
        return -ESC_ARG_NO_VALUE;
     }

   /* by construction, shall be the same separator as the following ones */
   separator = *(b-1);
   if ((separator != ';') && (separator != ':'))
     {
        *ptr = NULL;
        return -ESC_ARG_NO_VALUE;
     }

   if (*b == separator)
     {
        b++;
        *ptr = b;
        return -ESC_ARG_NO_VALUE;
     }

   if (*b == '\0')
     {
        *ptr = NULL;
        return -ESC_ARG_NO_VALUE;
     }
   /* invalid values */
   if ((*b < '0') || (*b > '9'))
     {
        *ptr = NULL;
        return -ESC_ARG_ERROR;
     }

   while ((*b >= '0') && (*b <= '9'))
     {
        if (sum > INT32_MAX/10 )
          {
             *ptr = NULL;
             ERR("Invalid sequence: argument is too large");
             ty->decoding_error = EINA_TRUE;
             return -ESC_ARG_ERROR;
          }
        sum *= 10;
        sum += *b - '0';
        b++;
     }
   if (*b == separator)
     {
        b++;
        *ptr = b;
     }
   else if (*b == '\0')
     {
        *ptr = NULL;
     }
   else
     {
        *ptr = b;
     }
   return sum;
}

static uint32_t
_handle_esc_csi_truecolor_rgb(Termpty *ty, Eina_Unicode **ptr)
{
   int r, g, b;
   Eina_Unicode *u = *ptr;
   char separator;

   if ((u == NULL) || (*u == '\0'))
     {
        return 0;
     }
   separator = *(u-1);

   r = _csi_truecolor_arg_get(ty, ptr);
   g = _csi_truecolor_arg_get(ty, ptr);
   b = _csi_truecolor_arg_get(ty, ptr);
   if ((r == -ESC_ARG_ERROR) ||
       (g == -ESC_ARG_ERROR) ||
       (b == -ESC_ARG_ERROR))
     return 0;

   if (separator == ':' && *ptr)
     {
        if (**ptr != ';')
          {
             /* then the first parameter was a color-space-id (ignored) */
             r = g;
             g = b;
             b = _csi_truecolor_arg_get(ty, ptr);
             /* Skip other parameters */
             while ((*ptr) && (**ptr != ';'))
               {
                  int arg = _csi_truecolor_arg_get(ty, ptr);
                  if (arg == -ESC_ARG_ERROR)
                    break;
               }
          }
        if ((*ptr) && (**ptr == ';'))
          {
             *ptr = (*ptr) + 1;
          }
     }

   if (r == -ESC_ARG_NO_VALUE)
     r = 0;
   if (g == -ESC_ARG_NO_VALUE)
     g = 0;
   if (b == -ESC_ARG_NO_VALUE)
     b = 0;

   return (((uint32_t)r & 0xff) << 16) |
      (((uint32_t)g & 0xff) << 8) |
      ((uint32_t)b & 0xff);
}

static uint32_t
_handle_esc_csi_truecolor_cmy(Termpty *ty, Eina_Unicode **ptr)
{
   int r, g, b, c, m, y;
   Eina_Unicode *u = *ptr;
   char separator;

   if ((u == NULL) || (*u == '\0'))
     {
        return 0;
     }
   separator = *(u-1);

   /* Considering CMY stored as percents */
   c = _csi_truecolor_arg_get(ty, ptr);
   m = _csi_truecolor_arg_get(ty, ptr);
   y = _csi_truecolor_arg_get(ty, ptr);

   if ((c == -ESC_ARG_ERROR) ||
       (m == -ESC_ARG_ERROR) ||
       (y == -ESC_ARG_ERROR))
     return 0;

   if (separator == ':' && *ptr)
     {
        if (**ptr != ';')
          {
             /* then the first parameter was a color-space-id (ignored) */
             c = m;
             m = y;
             y = _csi_truecolor_arg_get(ty, ptr);
             /* Skip other parameters */
             while ((*ptr) && (**ptr != ';'))
               {
                  int arg = _csi_truecolor_arg_get(ty, ptr);
                  if (arg == -ESC_ARG_ERROR)
                    break;
               }
          }
        if ((*ptr) && (**ptr == ';'))
          {
             *ptr = (*ptr) + 1;
          }
     }

   if (c == -ESC_ARG_NO_VALUE)
     c = 0;
   if (m == -ESC_ARG_NO_VALUE)
     m = 0;
   if (y == -ESC_ARG_NO_VALUE)
     y = 0;

   r = 255 - ((c * 255) / 100);
   g = 255 - ((m * 255) / 100);
   b = 255 - ((y * 255) / 100);

   return (((uint32_t)r & 0xff) << 16) |
      (((uint32_t)g & 0xff) << 8) |
      ((uint32_t)b & 0xff);
}

static uint32_t
_handle_esc_csi_truecolor_cmyk(Termpty *ty, Eina_Unicode **ptr)
{
   int r, g, b, c, m, y, k;
   Eina_Unicode *u = *ptr;
   char separator;

   if ((u == NULL) || (*u == '\0'))
     {
        return 0;
     }
   separator = *(u-1);

   /* Considering CMYK stored as percents */
   c = _csi_truecolor_arg_get(ty, ptr);
   m = _csi_truecolor_arg_get(ty, ptr);
   y = _csi_truecolor_arg_get(ty, ptr);
   k = _csi_truecolor_arg_get(ty, ptr);

   if ((c == -ESC_ARG_ERROR) ||
       (m == -ESC_ARG_ERROR) ||
       (y == -ESC_ARG_ERROR) ||
       (k == -ESC_ARG_ERROR))
     return 0;

   if (separator == ':' && *ptr)
     {
        if (**ptr != ';')
          {
             /* then the first parameter was a color-space-id (ignored) */
             c = m;
             m = y;
             y = k;
             k = _csi_truecolor_arg_get(ty, ptr);
             /* Skip other parameters */
             while ((*ptr) && (**ptr != ';'))
               {
                  int arg = _csi_truecolor_arg_get(ty, ptr);
                  if (arg == -ESC_ARG_ERROR)
                    break;
               }
          }
        if ((*ptr) && (**ptr == ';'))
          {
             *ptr = (*ptr) + 1;
          }
     }

   if (c == -ESC_ARG_NO_VALUE)
     c = 0;
   if (m == -ESC_ARG_NO_VALUE)
     m = 0;
   if (y == -ESC_ARG_NO_VALUE)
     y = 0;
   if (k == -ESC_ARG_NO_VALUE)
     k = 0;

   r = (255 * (100 - c) * (100 - k)) / 100 / 100;
   g = (255 * (100 - m) * (100 - k)) / 100 / 100;
   b = (255 * (100 - y) * (100 - k)) / 100 / 100;

   return (((uint32_t)r & 0xff) << 16) |
      (((uint32_t)g & 0xff) << 8) |
      ((uint32_t)b & 0xff);
}

enum sgr_color_status {
     SGR_COLOR_SET,
     SGR_COLOR_INVALID,
     SGR_COLOR_ABORT
};

/* ECMA-48 5.4.2 */
static Eina_Bool
_sgr_takes_subparams(int code)
{
   return (code == 4) || (code == 38) || (code == 48) || (code == 58);
}

/* Parse the colour argument of SGR 38, 48 and 58: the colour type, then
 * the colour itself, as a palette index and a 256-palette flag, or as a
 * packed 0xRRGGBB value when is_rgb is set. */
static enum sgr_color_status
_sgr_extended_color_get(Termpty *ty, Eina_Unicode **ptr,
                        uint32_t *color, Eina_Bool *palette256,
                        Eina_Bool *is_rgb)
{
   Eina_Bool more;
   int arg = _csi_arg_get_subparam(ty, ptr, &more);

   switch (arg)
     {
      case -ESC_ARG_ERROR:
         EINA_FALLTHROUGH;
      case -ESC_ARG_NO_VALUE:
         return SGR_COLOR_ABORT;
      case 1:
         if ((more) && (!_csi_subparams_skip(ty, ptr, &more)))
           return SGR_COLOR_ABORT;
         *palette256 = EINA_FALSE;
         *is_rgb = EINA_FALSE;
         *color = COL_INVIS;
         return SGR_COLOR_SET;
      case 2:
         *palette256 = EINA_FALSE;
         *is_rgb = EINA_TRUE;
         *color = _handle_esc_csi_truecolor_rgb(ty, ptr);
         return SGR_COLOR_SET;
      case 3:
         *palette256 = EINA_FALSE;
         *is_rgb = EINA_TRUE;
         *color = _handle_esc_csi_truecolor_cmy(ty, ptr);
         return SGR_COLOR_SET;
      case 4:
         *palette256 = EINA_FALSE;
         *is_rgb = EINA_TRUE;
         *color = _handle_esc_csi_truecolor_cmyk(ty, ptr);
         return SGR_COLOR_SET;
      case 5:
         arg = _csi_arg_get_subparam(ty, ptr, &more);
         if ((arg <= -ESC_ARG_ERROR) || (arg > 255))
           {
              ERR("Invalid indexed color %d", arg);
              ty->decoding_error = EINA_TRUE;
              if ((more) && (!_csi_subparams_skip(ty, ptr, &more)))
                return SGR_COLOR_ABORT;
              return SGR_COLOR_INVALID;
           }
         if (arg == -ESC_ARG_NO_VALUE)
           arg = 0;
         if ((more) && (!_csi_subparams_skip(ty, ptr, &more)))
           return SGR_COLOR_ABORT;
         *palette256 = EINA_TRUE;
         *is_rgb = EINA_FALSE;
         *color = arg;
         return SGR_COLOR_SET;
      default:
         ERR("Unknown extended color type %d", arg);
         ty->decoding_error = EINA_TRUE;
         if ((more) && (!_csi_subparams_skip(ty, ptr, &more)))
           return SGR_COLOR_ABORT;
         return SGR_COLOR_INVALID;
     }
}

static void
_handle_esc_csi_color_set(Termpty *ty, Eina_Unicode **ptr,
                          const Eina_Unicode * const end)
{
   Eina_Unicode *b = *ptr;

   DBG("color set");
   while (b && b <= end)
     {
        Eina_Bool sub_follows = EINA_FALSE;
        enum sgr_color_status status;
        uint32_t color = 0;
        Eina_Bool palette256 = EINA_FALSE;
        Eina_Bool is_rgb = EINA_FALSE;
        int arg = _csi_arg_get_subparam(ty, &b, &sub_follows);
        if ((sub_follows) && (arg >= 0) && (!_sgr_takes_subparams(arg)))
          {
             WRN("Ignored SGR %d with subparameters", arg);
             ty->decoding_error = EINA_TRUE;
             if (!_csi_subparams_skip(ty, &b, &sub_follows))
               return;
             continue;
          }
        switch (arg)
          {
           case -ESC_ARG_ERROR:
              return;
           case -ESC_ARG_NO_VALUE:
              EINA_FALLTHROUGH;
           case 0: // reset to normal
              termpty_reset_att(&(ty->termstate.att));
              break;
           case 1: // bold/bright
              ty->termstate.att.bold = 1;
              break;
           case 2: // faint
              ty->termstate.att.faint = 1;
              break;
           case 3: // italic
              ty->termstate.att.italic = 1;
              break;
           case 4: // underline, possibly styled: 4:0 to 4:5
              if (sub_follows)
                {
                   int style = _csi_arg_get_subparam(ty, &b, &sub_follows);

                   if (style == -ESC_ARG_ERROR)
                     return;
                   /* only 4:0 removes the underline; terminology draws every
                    * other style the same way for now */
                   ty->termstate.att.underline = (style != 0);
                   while (sub_follows)
                     {
                        if (_csi_arg_get_subparam(ty, &b, &sub_follows)
                            == -ESC_ARG_ERROR)
                          return;
                     }
                }
              else
                {
                   ty->termstate.att.underline = 1;
                }
              break;
           case 5: // blink
              ty->termstate.att.blink = 1;
              break;
           case 6: // blink rapid
              ty->termstate.att.blink2 = 1;
              break;
           case 7: // reverse
              ty->termstate.att.inverse = 1;
              break;
           case 8: // invisible
              ty->termstate.att.invisible = 1;
              break;
           case 9: // strikethrough
              ty->termstate.att.strike = 1;
              break;
           case 10: // primary font, the only one there is
              break;
           case 20: // fraktur!
              ty->termstate.att.fraktur = 1;
              break;
           case 21: // no bold/bright
              ty->termstate.att.bold = 0;
              break;
           case 22: // no bold/bright, no faint
              ty->termstate.att.bold = 0;
              ty->termstate.att.faint = 0;
              break;
           case 23: // no italic, not fraktur
              ty->termstate.att.italic = 0;
              ty->termstate.att.fraktur = 0;
              break;
           case 24: // no underline
              ty->termstate.att.underline = 0;
              break;
           case 25: // no blink
              ty->termstate.att.blink = 0;
              ty->termstate.att.blink2 = 0;
              break;
           case 27: // no reverse
              ty->termstate.att.inverse = 0;
              break;
           case 28: // no invisible
              ty->termstate.att.invisible = 0;
              break;
           case 29: // no strikethrough
              ty->termstate.att.strike = 0;
              break;
           case 30: // fg
           case 31:
           case 32:
           case 33:
           case 34:
           case 35:
           case 36:
           case 37:
              ty->termstate.att.fgrgb = 0;
              ty->termstate.att.fg256 = 0;
              ty->termstate.att.fg = (arg - 30) + COL_BLACK;
              ty->termstate.att.fgintense = 0;
              break;
           case 38: // extended fg color
              status = _sgr_extended_color_get(ty, &b, &color, &palette256,
                                               &is_rgb);
              if (status == SGR_COLOR_ABORT)
                return;
              if (status == SGR_COLOR_SET)
                {
                   ty->termstate.att.fgrgb = is_rgb;
                   ty->termstate.att.fg256 = palette256;
                   ty->termstate.att.fg = color;
                }
              ty->termstate.att.fgintense = 0;
              break;
           case 39: // default fg color
              ty->termstate.att.fgrgb = 0;
              ty->termstate.att.fg256 = 0;
              ty->termstate.att.fg = COL_DEF;
              ty->termstate.att.fgintense = 0;
              break;
           case 40: // bg
           case 41:
           case 42:
           case 43:
           case 44:
           case 45:
           case 46:
           case 47:
              ty->termstate.att.bgrgb = 0;
              ty->termstate.att.bg256 = 0;
              ty->termstate.att.bg = (arg - 40) + COL_BLACK;
              ty->termstate.att.bgintense = 0;
              break;
           case 48: // extended bg color
              status = _sgr_extended_color_get(ty, &b, &color, &palette256,
                                               &is_rgb);
              if (status == SGR_COLOR_ABORT)
                return;
              if (status == SGR_COLOR_SET)
                {
                   ty->termstate.att.bgrgb = is_rgb;
                   ty->termstate.att.bg256 = palette256;
                   ty->termstate.att.bg = color;
                }
              ty->termstate.att.bgintense = 0;
              break;
           case 49: // default bg color
              ty->termstate.att.bgrgb = 0;
              ty->termstate.att.bg256 = 0;
              ty->termstate.att.bg = COL_DEF;
              ty->termstate.att.bgintense = 0;
              break;
           case 51:
              WRN("TODO: support SGR 51 - framed attribute");
              ty->termstate.att.framed = 1;
              break;
           case 52:
              ty->termstate.att.encircled = 1;
              break;
           case 53:
              ty->termstate.att.overlined = 1;
              break;
           case 54:
              ty->termstate.att.framed = 0;
              ty->termstate.att.encircled = 0;
              break;
           case 55:
              ty->termstate.att.overlined = 0;
              break;
           case 58: // underline color, not stored yet
              if (_sgr_extended_color_get(ty, &b, &color, &palette256,
                                          &is_rgb)
                  == SGR_COLOR_ABORT)
                return;
              break;
           case 59: // default underline color
              break;
           case 90: // fg
           case 91:
           case 92:
           case 93:
           case 94:
           case 95:
           case 96:
           case 97:
              ty->termstate.att.fgrgb = 0;
              ty->termstate.att.fg256 = 0;
              ty->termstate.att.fg = (arg - 90) + COL_BLACK;
              ty->termstate.att.fgintense = 1;
              break;
           case 99: // default fg color
              ty->termstate.att.fgrgb = 0;
              ty->termstate.att.fg256 = 0;
              ty->termstate.att.fg = COL_DEF;
              ty->termstate.att.fgintense = 1;
              break;
           case 100: // bg
           case 101:
           case 102:
           case 103:
           case 104:
           case 105:
           case 106:
           case 107:
              ty->termstate.att.bgrgb = 0;
              ty->termstate.att.bg256 = 0;
              ty->termstate.att.bg = (arg - 100) + COL_BLACK;
              ty->termstate.att.bgintense = 1;
              break;
           case 109: // default bg color
              ty->termstate.att.bgrgb = 0;
              ty->termstate.att.bg256 = 0;
              ty->termstate.att.bg = COL_DEF;
              ty->termstate.att.bgintense = 1;
              break;
           default: //  not handled???
              WRN("Unhandled color cmd [%i]", arg);
              ty->decoding_error = EINA_TRUE;
              break;
          }
     }
}

static void
_handle_esc_csi_cnl(Termpty *ty, Eina_Unicode **ptr)
{
   Eina_Unicode *b = *ptr;
   int arg = _csi_arg_get(ty, &b);
   int max = ty->h;

   if (arg == -ESC_ARG_ERROR)
     return;
   if (arg < 1)
     arg = 1;

   DBG("CNL - Cursor Next Line: %d", arg);
   ty->cursor_state.wrapnext = 0;
   ty->cursor_state.cy += arg;
   if (ty->termstate.bottom_margin)
     {
        max = ty->termstate.bottom_margin;
     }
   TERMPTY_RESTRICT_FIELD(ty->cursor_state.cy,
                          ty->termstate.top_margin,
                          max);
   ty->cursor_state.cx = ty->termstate.left_margin;
}

static void
_handle_esc_csi_cpl(Termpty *ty, Eina_Unicode **ptr)
{
   Eina_Unicode *b = *ptr;
   int arg = _csi_arg_get(ty, &b);
   int max = ty->h;

   if (arg == -ESC_ARG_ERROR)
     return;
   if (arg < 1)
     arg = 1;

   DBG("CPL - Cursor Previous Line: %d", arg);
   ty->cursor_state.wrapnext = 0;
   ty->cursor_state.cy -= arg;
   if (ty->termstate.bottom_margin)
     {
        max = ty->termstate.bottom_margin;
     }
   TERMPTY_RESTRICT_FIELD(ty->cursor_state.cy,
                          ty->termstate.top_margin,
                          max);
   ty->cursor_state.cx = ty->termstate.left_margin;
}

static void
_handle_esc_csi_dch(Termpty *ty, Eina_Unicode **ptr)
{
   Eina_Unicode *b = *ptr;
   int arg = _csi_arg_get(ty, &b);
   Termcell *cells;
   int x, lim, max;

   if (arg == -ESC_ARG_ERROR)
     return;

   DBG("DCH - Delete Character: %d chars", arg);

   cells = &(TERMPTY_SCREEN(ty, 0, ty->cursor_state.cy));
   max = ty->w;
   if (ty->termstate.left_margin)
     {
        if (ty->cursor_state.cx < ty->termstate.left_margin)
          return;
     }
   if (ty->termstate.right_margin)
     {
        if (ty->cursor_state.cx > ty->termstate.right_margin)
          return;
        max = ty->termstate.right_margin;
     }
   TERMPTY_RESTRICT_FIELD(arg, 1, max + 1);
   lim = max - arg;
   x = ty->cursor_state.cx;
   if (x < lim)
     {
        TERMPTY_CELL_MOVE(ty, &(cells[x + arg]), &(cells[x]), lim - x);
        x = lim;
     }
   for (; x < max; x++)
     {
        cells[x].codepoint = ' ';
        if (EINA_UNLIKELY(cells[x].att.link_id))
          term_link_refcount_dec(ty, cells[x].att.link_id, 1);
        cells[x].att = ty->termstate.att;
        cells[x].att.link_id = 0;
        cells[x].att.dblwidth = 0;
     }
}


static void
_handle_esc_csi_dsr(Termpty *ty, Eina_Unicode *b)
{
   int arg, len;
   char bf[32];
   Eina_Bool question_mark = EINA_FALSE;

   if (*b == '?')
     {
        question_mark = EINA_TRUE;
        b++;
     }
   arg = _csi_arg_get(ty, &b);
   switch (arg)
     {
      case -ESC_ARG_ERROR:
         return;
      case 5:
         if (question_mark)
           {
              WRN("unhandled DSR (dec specific: %s) %d",
                  (question_mark)? "yes": "no", arg);
              ty->decoding_error = EINA_TRUE;
           }
         else
           {
              /* DSR-OS (Operating Status)
               * Reply Ok */
              TERMPTY_WRITE_STR("\033[0n");
           }
         break;
      case 6:
         DBG("CPR - Cursor Position Report");
           {
              int cx = ty->cursor_state.cx,
                  cy = ty->cursor_state.cy;
              if (ty->termstate.restrict_cursor)
                {
                   if (ty->termstate.top_margin)
                     cy -= ty->termstate.top_margin;
                   if (ty->termstate.left_margin)
                     cx -= ty->termstate.left_margin;
                }
              if (question_mark)
                {
                   len = snprintf(bf, sizeof(bf), "\033[?%d;%d;1R",
                                  cy + 1,
                                  cx + 1);
                }
              else
                {
                   len = snprintf(bf, sizeof(bf), "\033[%d;%dR",
                                  cy + 1,
                                  cx + 1);
                }
              termpty_write(ty, bf, len);
           }
         break;
      case 15:
         if (question_mark)
           {
              /* DSR-PP (Printer Port)
               * Reply None */
              termpty_write(ty, "\033[?13n",
                            strlen("\033[?13n"));
           }
         else
           {
              WRN("unhandled DSR (dec specific: %s) %d",
                  (question_mark)? "yes": "no", arg);
              ty->decoding_error = EINA_TRUE;
           }
         break;
      case 25:
         if (question_mark)
           {
              /* DSR-UDK (User-Defined Keys)
               * Reply Unlocked */
              termpty_write(ty, "\033[?20n",
                            strlen("\033[?20n"));
           }
         else
           {
              WRN("unhandled DSR (dec specific: %s) %d",
                  (question_mark)? "yes": "no", arg);
              ty->decoding_error = EINA_TRUE;
           }
         break;
      case 26:
         if (question_mark)
           {
              /* DSR-KBD (Keyboard)
               * Reply North American */
              termpty_write(ty, "\033[?27;1;0;0n",
                            strlen("\033[?27;1;0;0n"));
           }
         else
           {
              WRN("unhandled DSR (dec specific: %s) %d",
                  (question_mark)? "yes": "no", arg);
              ty->decoding_error = EINA_TRUE;
           }
         break;
      case 62:
         if (question_mark)
           {
              /* DSR-MSR (Macro Space Report)
               * Reply 0 */
              termpty_write(ty, "\033[0000*{",
                            strlen("\033[0000*{"));
           }
         else
           {
              WRN("unhandled DSR (dec specific: %s) %d",
                  (question_mark)? "yes": "no", arg);
              ty->decoding_error = EINA_TRUE;
           }
         break;
      case 63:
         if (question_mark)
           {
              /* DSR-DECCKSR (Memory Checksum) */
              int pid = _csi_arg_get(ty, &b);
              if (pid == -ESC_ARG_NO_VALUE)
                pid = 65535;
              len = snprintf(bf, sizeof(bf), "\033P%u!~0000\033\\",
                             ((unsigned int)pid) % 65536);
              termpty_write(ty, bf, len);
           }
         else
           {
              WRN("unhandled DSR (dec specific: %s) %d",
                  (question_mark)? "yes": "no", arg);
              ty->decoding_error = EINA_TRUE;
           }
         break;
      case 75:
         if (question_mark)
           {
              /* DSR-DIR (Data Integrity Report) */
              termpty_write(ty, "\033[?70n", strlen("\033[?70n"));
           }
         else
           {
              WRN("unhandled DSR (dec specific: %s) %d",
                  (question_mark)? "yes": "no", arg);
              ty->decoding_error = EINA_TRUE;
           }
         break;
      /* TODO: -ESC_ARG_NO_VALUE */
      case 996:
         if (question_mark)
           {
              /* DSR-ColorScheme */
              termpty_color_scheme_report(ty);
           }
         else
           {
              WRN("unhandled DSR (dec specific: %s) %d",
                  (question_mark)? "yes": "no", arg);
              ty->decoding_error = EINA_TRUE;
           }
         break;
      default:
         WRN("unhandled DSR (dec specific: %s) %d",
             (question_mark)? "yes": "no", arg);
         ty->decoding_error = EINA_TRUE;
         break;
     }
}

static void
_handle_esc_csi_decslrm(Termpty *ty, Eina_Unicode **b)
{
  int left = _csi_arg_get(ty, b);
  int right = _csi_arg_get(ty, b);

  DBG("DECSLRM (%d;%d) Set Left and Right Margins", left, right);
  if ((left == -ESC_ARG_ERROR) || (right == -ESC_ARG_ERROR))
    goto bad;

  TERMPTY_RESTRICT_FIELD(left, 1, ty->w);
  if (right < 1)
    right = ty->w;
  TERMPTY_RESTRICT_FIELD(right, 3, ty->w+1);

  if ((left >= right) || (right > ty->w))
    goto bad;
  if (right - left < 2)
    goto bad;

  if (right == ty->w)
    right = 0;

  ty->termstate.left_margin = left  - 1;
  ty->termstate.right_margin = right;
  _move_cursor_to_origin(ty);

  return;

bad:
  ty->termstate.left_margin = 0;
  ty->termstate.right_margin = 0;
}

static void
_handle_esc_csi_decstbm(Termpty *ty, Eina_Unicode **b)
{
  int top = _csi_arg_get(ty, b);
  int bottom = _csi_arg_get(ty, b);

  DBG("DECSTBM (%d;%d) Set Top and Bottom Margins", top, bottom);
  if ((top == -ESC_ARG_ERROR) || (bottom == -ESC_ARG_ERROR))
    goto bad;

  TERMPTY_RESTRICT_FIELD(top, 1, ty->h+1);
  TERMPTY_RESTRICT_FIELD(bottom, 1, ty->h+1);

  if (top >= bottom) goto bad;

  if (bottom == ty->h)
    bottom = 0;

  ty->termstate.top_margin = top - 1;
  ty->termstate.bottom_margin = bottom;

  _move_cursor_to_origin(ty);
  return;

bad:
  ty->termstate.top_margin = 0;
  ty->termstate.bottom_margin = 0;
}

static int
_clean_up_rect_coordinates(Termpty *ty,
                           int *top_ptr,
                           int *left_ptr,
                           int *bottom_ptr,
                           int *right_ptr)
{
   int top = *top_ptr;
   int left = *left_ptr;
   int bottom = *bottom_ptr;
   int right = *right_ptr;

   TERMPTY_RESTRICT_FIELD(top, 1, ty->h + 1);
   if (ty->termstate.restrict_cursor)
     {
        top += ty->termstate.top_margin;
        if (ty->termstate.bottom_margin && top >= ty->termstate.bottom_margin)
          top = ty->termstate.bottom_margin;
     }
   top--;

   TERMPTY_RESTRICT_FIELD(left, 1, ty->w + 1);
   if (ty->termstate.restrict_cursor)
     {
        left += ty->termstate.left_margin;
        if (ty->termstate.right_margin && left >= ty->termstate.right_margin)
          left = ty->termstate.right_margin;
     }
   left--;

   if ((right < 1) || (right > ty->w))
     right = ty->w;
   if (ty->termstate.restrict_cursor)
     {
        right += ty->termstate.left_margin;
        if (ty->termstate.right_margin && right >= ty->termstate.right_margin)
          right = ty->termstate.right_margin;
     }
   if (right > ty->w)
     right = ty->w;

   if ((bottom < 1) || (bottom > ty->h))
     bottom = ty->h;
   if (ty->termstate.restrict_cursor)
     {
        bottom += ty->termstate.top_margin;
        if (ty->termstate.bottom_margin && bottom >= ty->termstate.bottom_margin)
          bottom = ty->termstate.bottom_margin;
     }
   bottom--;
   if (bottom >= ty->h)
     bottom = ty->h - 1;

   if ((bottom < top) || (right < left))
     return -1;

   *top_ptr = top;
   *left_ptr = left;
   *bottom_ptr = bottom;
   *right_ptr = right;

   return 0;
}

static int
_clean_up_from_to_coordinates(Termpty *ty,
                              int *top_ptr,
                              int *left_ptr,
                              int *bottom_ptr,
                              int *right_ptr,
                              int *left_border,
                              int *right_border)
{
   int top = *top_ptr;
   int left = *left_ptr;
   int bottom = *bottom_ptr;
   int right = *right_ptr;

   TERMPTY_RESTRICT_FIELD(top, 1, ty->h + 1);
   if (ty->termstate.restrict_cursor)
     {
        top += ty->termstate.top_margin;
        if (ty->termstate.bottom_margin && top >= ty->termstate.bottom_margin)
          top = ty->termstate.bottom_margin;
     }
   top--;

   TERMPTY_RESTRICT_FIELD(left, 1, ty->w + 1);
   if (ty->termstate.restrict_cursor)
     {
        left += ty->termstate.left_margin;
        if (ty->termstate.right_margin && left >= ty->termstate.right_margin)
          left = ty->termstate.right_margin;
     }
   left--;

   if ((right < 1) || (right > ty->w))
     right = ty->w;
   if (ty->termstate.restrict_cursor)
     {
        right += ty->termstate.left_margin;
        if (ty->termstate.right_margin && right >= ty->termstate.right_margin)
          right = ty->termstate.right_margin;
     }
   if (right > ty->w)
     right = ty->w;

   if ((bottom < 1) || (bottom > ty->h))
     bottom = ty->h;
   if (ty->termstate.restrict_cursor)
     {
        bottom += ty->termstate.top_margin;
        if (ty->termstate.bottom_margin && bottom >= ty->termstate.bottom_margin)
          bottom = ty->termstate.bottom_margin;
     }
   bottom--;
   if (bottom >= ty->h)
     bottom = ty->h - 1;

   if ((bottom == top) && (right < left))
     return -1;

   *left_border = 0;
   *right_border = ty->w-1;
   if (ty->termstate.restrict_cursor)
     {
        *left_border = ty->termstate.left_margin;
        *right_border = ty->termstate.right_margin;
     }

   *top_ptr = top;
   *left_ptr = left;
   *bottom_ptr = bottom;
   *right_ptr = right;

   return 0;
}

static void
_handle_esc_csi_decfra(Termpty *ty, Eina_Unicode **b)
{
   int c = _csi_arg_get(ty, b);

   int top = _csi_arg_get(ty, b);
   int left = _csi_arg_get(ty, b);
   int bottom = _csi_arg_get(ty, b);
   int right = _csi_arg_get(ty, b);
   int len;

   DBG("DECFRA (%d; %d;%d;%d;%d) Fill Rectangular Area",
       c, top, left, bottom, right);
   if ((c == -ESC_ARG_ERROR) ||
       (c == -ESC_ARG_NO_VALUE) ||
       (top == -ESC_ARG_ERROR) ||
       (left == -ESC_ARG_ERROR) ||
       (bottom == -ESC_ARG_ERROR) ||
       (right == -ESC_ARG_ERROR))
     return;

   if (! ((c >= 32 && c <= 126) || (c >= 160 && c <= 255)))
     return;

   if (_clean_up_rect_coordinates(ty, &top, &left, &bottom, &right) < 0)
     return;

   len = right - left;

   for (; top <= bottom; top++)
     {
        Termcell *cells = &(TERMPTY_SCREEN(ty, left, top));
        termpty_cells_att_fill_preserve_colors(ty, cells, c, len);
     }
}

static void
_deccara(Termcell *cells, int len,
         Eina_Bool set_bold, Eina_Bool reset_bold,
         Eina_Bool set_underline, Eina_Bool reset_underline,
         Eina_Bool set_blink, Eina_Bool reset_blink,
         Eina_Bool set_inverse, Eina_Bool reset_inverse)
{
   int i;

   for (i = 0; i < len; i++)
     {
        Termatt * att = &cells[i].att;
        if (set_bold)
          att->bold = 1;
        if (set_underline)
          att->underline = 1;
        if (set_blink)
          att->blink = 1;
        if (set_inverse)
          att->inverse = 1;
        if (reset_bold)
          att->bold = 0;
        if (reset_underline)
          att->underline = 0;
        if (reset_blink)
          att->blink = 0;
        if (reset_inverse)
          att->inverse = 0;
     }
}

static void
_handle_esc_csi_deccara(Termpty *ty, Eina_Unicode **ptr,
                        const Eina_Unicode * const end)
{
   Eina_Unicode *b = *ptr;
   Termcell *cells;
   int top;
   int left;
   int bottom;
   int right;
   int len;
   Eina_Bool set_bold = EINA_FALSE, reset_bold = EINA_FALSE;
   Eina_Bool set_underline = EINA_FALSE, reset_underline = EINA_FALSE;
   Eina_Bool set_blink = EINA_FALSE, reset_blink = EINA_FALSE;
   Eina_Bool set_inverse = EINA_FALSE, reset_inverse = EINA_FALSE;

   top = _csi_arg_get(ty, &b);
   left = _csi_arg_get(ty, &b);
   bottom = _csi_arg_get(ty, &b);
   right = _csi_arg_get(ty, &b);

   DBG("DECCARA (%d;%d;%d;%d) Change Attributes in Rectangular Area",
       top, left, bottom, right);
   if ((top == -ESC_ARG_ERROR) ||
       (left == -ESC_ARG_ERROR) ||
       (bottom == -ESC_ARG_ERROR) ||
       (right == -ESC_ARG_ERROR))
     return;

   while (b && b < end)
     {
        int arg = _csi_arg_get(ty, &b);
        switch (arg)
          {
           case -ESC_ARG_ERROR:
              return;
           case -ESC_ARG_NO_VALUE:
              EINA_FALLTHROUGH;
           case 0:
              set_bold = set_underline = set_blink = set_inverse = EINA_FALSE;
              reset_bold = reset_underline = reset_blink = reset_inverse = EINA_TRUE;
              break;
           case 1:
              set_bold = EINA_TRUE;
              reset_bold = EINA_FALSE;
              break;
           case 4:
              set_underline = EINA_TRUE;
              reset_underline = EINA_FALSE;
              break;
           case 5:
              set_blink = EINA_TRUE;
              reset_blink = EINA_FALSE;
              break;
           case 7:
              set_inverse = EINA_TRUE;
              reset_inverse = EINA_FALSE;
              break;
           case 22:
              set_bold = EINA_FALSE;
              reset_bold = EINA_TRUE;
              break;
           case 24:
              set_underline = EINA_FALSE;
              reset_underline = EINA_TRUE;
              break;
           case 25:
              set_blink = EINA_FALSE;
              reset_blink = EINA_TRUE;
              break;
           case 27:
              set_inverse = EINA_FALSE;
              reset_inverse = EINA_TRUE;
              break;
           default:
              WRN("Invalid change attribute [%i]", arg);
              ty->decoding_error = EINA_TRUE;
              return;
          }
     }

   if (ty->termstate.sace_rectangular)
     {
        if (_clean_up_rect_coordinates(ty, &top, &left, &bottom, &right) < 0)
          return;

        len = right - left;

        for (; top <= bottom; top++)
          {
             cells = &(TERMPTY_SCREEN(ty, left, top));
             _deccara(cells, len, set_bold, reset_bold, set_underline,
                      reset_underline, set_blink, reset_blink, set_inverse,
                      reset_inverse);
          }
     }
   else
     {
        int left_border = 0;
        int right_border = ty->w - 1;

        if (_clean_up_from_to_coordinates(ty, &top, &left, &bottom, &right,
                                          &left_border, &right_border) < 0)
          return;
        if (top == bottom)
          {
             cells = &(TERMPTY_SCREEN(ty, left, top));
             len = right - left;
             _deccara(cells, len, set_bold, reset_bold,
                      set_underline, reset_underline,
                      set_blink, reset_blink,
                      set_inverse, reset_inverse);
          }
        else
          {
             /* First line */
             cells = &(TERMPTY_SCREEN(ty, left, top));
             len = right_border - left;
             _deccara(cells, len, set_bold, reset_bold,
                      set_underline, reset_underline,
                      set_blink, reset_blink,
                      set_inverse, reset_inverse);

             /* Middle */
             len = right_border - left_border;
             for (top = top + 1; top < bottom; top++)
               {
                  cells = &(TERMPTY_SCREEN(ty, left_border, top));
                  _deccara(cells, len, set_bold, reset_bold,
                           set_underline, reset_underline,
                           set_blink, reset_blink,
                           set_inverse, reset_inverse);
               }

             /* Last line */
             cells = &(TERMPTY_SCREEN(ty, left_border, bottom));
             len = right - left_border;
             _deccara(cells, len, set_bold, reset_bold,
                      set_underline, reset_underline,
                      set_blink, reset_blink,
                      set_inverse, reset_inverse);
          }
     }
}

static void
_decrara(Termcell *cells, int len,
         Eina_Bool reverse_bold,
         Eina_Bool reverse_underline,
         Eina_Bool reverse_blink,
         Eina_Bool reverse_inverse)
{
   int i;

   for (i = 0; i < len; i++)
     {
        Termatt * att = &cells[i].att;
        if (reverse_bold)
          att->bold = !att->bold;
        if (reverse_underline)
          att->underline = !att->underline;
        if (reverse_blink)
          att->blink = !att->blink;
        if (reverse_inverse)
          att->inverse = !att->inverse;
     }
}

static void
_handle_esc_csi_decrara(Termpty *ty, Eina_Unicode **ptr,
                        const Eina_Unicode * const end)
{
   Eina_Unicode *b = *ptr;
   Termcell *cells;
   int top;
   int left;
   int bottom;
   int right;
   int len;
   Eina_Bool reverse_bold = EINA_FALSE;
   Eina_Bool reverse_underline = EINA_FALSE;
   Eina_Bool reverse_blink = EINA_FALSE;
   Eina_Bool reverse_inverse = EINA_FALSE;

   top = _csi_arg_get(ty, &b);
   left = _csi_arg_get(ty, &b);
   bottom = _csi_arg_get(ty, &b);
   right = _csi_arg_get(ty, &b);

   DBG("DECRARA (%d;%d;%d;%d) Reverse Attributes in Rectangular Area",
       top, left, bottom, right);
   if ((top == -ESC_ARG_ERROR) ||
       (left == -ESC_ARG_ERROR) ||
       (bottom == -ESC_ARG_ERROR) ||
       (right == -ESC_ARG_ERROR))
     return;

   while (b && b < end)
     {
        int arg = _csi_arg_get(ty, &b);
        switch (arg)
          {
           case -ESC_ARG_ERROR:
              return;
           case -ESC_ARG_NO_VALUE:
              EINA_FALLTHROUGH;
           case 0:
              reverse_bold = reverse_underline = reverse_blink = reverse_inverse = EINA_TRUE;
              break;
           case 1:
              reverse_bold = EINA_TRUE;
              break;
           case 4:
              reverse_underline = EINA_TRUE;
              break;
           case 5:
              reverse_blink = EINA_TRUE;
              break;
           case 7:
              reverse_inverse = EINA_TRUE;
              break;
           default:
              WRN("Invalid change attribute [%i]", arg);
              ty->decoding_error = EINA_TRUE;
              return;
          }
     }

   if (ty->termstate.sace_rectangular)
     {
        if (_clean_up_rect_coordinates(ty, &top, &left, &bottom, &right) < 0)
          return;

        len = right - left;

        for (; top <= bottom; top++)
          {
             cells = &(TERMPTY_SCREEN(ty, left, top));
             _decrara(cells, len, reverse_bold, reverse_underline,
                      reverse_blink, reverse_inverse);
          }
     }
   else
     {
        int left_border = 0;
        int right_border = ty->w - 1;

        if (_clean_up_from_to_coordinates(ty, &top, &left, &bottom, &right,
                                          &left_border, &right_border) < 0)
          return;
        if (top == bottom)
          {
             cells = &(TERMPTY_SCREEN(ty, left, top));
             len = right - left;
             _decrara(cells, len, reverse_bold, reverse_underline,
                      reverse_blink, reverse_inverse);
          }
        else
          {
             /* First line */
             cells = &(TERMPTY_SCREEN(ty, left, top));
             len = right_border - left;
             _decrara(cells, len, reverse_bold, reverse_underline,
                      reverse_blink, reverse_inverse);

             /* Middle */
             len = right_border - left_border;
             for (top = top + 1; top < bottom; top++)
               {
                  cells = &(TERMPTY_SCREEN(ty, left_border, top));
                  _decrara(cells, len, reverse_bold, reverse_underline,
                           reverse_blink, reverse_inverse);
               }

             /* Last line */
             cells = &(TERMPTY_SCREEN(ty, left_border, bottom));
             len = right - left_border;
             _decrara(cells, len, reverse_bold, reverse_underline,
                      reverse_blink, reverse_inverse);
          }
     }
}

static void
_handle_esc_csi_decera(Termpty *ty, Eina_Unicode **b)
{
   int top = _csi_arg_get(ty ,b);
   int left = _csi_arg_get(ty, b);
   int bottom = _csi_arg_get(ty, b);
   int right = _csi_arg_get(ty, b);
   int len;

   DBG("DECERA (%d;%d;%d;%d) Erase Rectangular Area",
       top, left, bottom, right);

   if ((top == -ESC_ARG_ERROR) ||
       (left == -ESC_ARG_ERROR) ||
       (bottom == -ESC_ARG_ERROR) ||
       (right == -ESC_ARG_ERROR))
     return;

   if (_clean_up_rect_coordinates(ty, &top, &left, &bottom, &right) < 0)
     return;

   len = right - left;
   for (; top <= bottom; top++)
     {
        Termcell *cells = &(TERMPTY_SCREEN(ty, left, top));
        termpty_cells_set_content(ty, cells, ' ', len);
     }
}

static void
_handle_esc_csi_deccra(Termpty *ty, Eina_Unicode **b)
{
   int top = _csi_arg_get(ty, b);
   int left = _csi_arg_get(ty, b);
   int bottom = _csi_arg_get(ty, b);
   int right = _csi_arg_get(ty, b);
   int p1 = _csi_arg_get(ty, b);
   int to_top = _csi_arg_get(ty, b);
   int to_left = _csi_arg_get(ty, b);
   int p2 = _csi_arg_get(ty, b);
   int to_bottom = ty->h - 1;
   int to_right = ty->w;
   int len;

   DBG("DECFRA (%d;%d;%d;%d -> %d;%d) Copy Rectangular Area",
       top, left, bottom, right, to_top, to_left);
   if ((top == -ESC_ARG_ERROR) ||
       (left == -ESC_ARG_ERROR) ||
       (bottom == -ESC_ARG_ERROR) ||
       (right == -ESC_ARG_ERROR) ||
       (p1 == -ESC_ARG_ERROR) ||
       (to_top == -ESC_ARG_ERROR) ||
       (to_left == -ESC_ARG_ERROR) ||
       (p2 == -ESC_ARG_ERROR))
     return;

   if (_clean_up_rect_coordinates(ty, &top, &left, &bottom, &right) < 0)
     return;

   TERMPTY_RESTRICT_FIELD(to_top, 1, ty->h + 1);
   if (ty->termstate.restrict_cursor)
     {
        to_top += ty->termstate.top_margin;
        if (ty->termstate.bottom_margin)
          {
             if (to_top >= ty->termstate.bottom_margin)
               to_top = ty->termstate.bottom_margin;
             to_bottom = ty->termstate.bottom_margin - 1;
          }
     }
   to_top--;
   if (to_bottom - to_top > bottom - top)
     to_bottom = to_top + bottom - top;
   TERMPTY_RESTRICT_FIELD(to_left, 1, ty->w + 1);
   if (ty->termstate.restrict_cursor)
     {
        to_left += ty->termstate.left_margin;
        if (ty->termstate.right_margin)
          {
             if (to_left >= ty->termstate.right_margin)
               to_left = ty->termstate.right_margin;
             to_right = ty->termstate.right_margin;
          }
     }
   to_left--;

   len = MIN(right - left, to_right - to_left);

   if (to_top < top)
     {
        /* Up -> Bottom */
        for (; top <= bottom && to_top <= to_bottom; top++, to_top++)
          {
             Termcell *cells_src = &(TERMPTY_SCREEN(ty, left, top));
             Termcell *cells_dst = &(TERMPTY_SCREEN(ty, to_left, to_top));
             int x;
             if (to_left <= left)
               {
                  /* -> */
                  for (x = 0; x < len; x++)
                    {
                       if (&(cells_src[x]) != &(cells_dst[x]))
                         {
                            TERMPTY_CELL_COPY(ty, &(cells_src[x]), &(cells_dst[x]), 1);
                         }
                    }
               }
             else
               {
                  /* <- */
                  for (x = len - 1; x >= 0; x--)
                    {
                       if (&(cells_src[x]) != &(cells_dst[x]))
                         {
                            TERMPTY_CELL_COPY(ty, &(cells_src[x]), &(cells_dst[x]), 1);
                         }
                    }
               }
          }
     }
   else
     {
        /* Bottom -> Up */
        for (; bottom >= top && to_bottom >= to_top; bottom--, to_bottom--)
          {
             Termcell *cells_src = &(TERMPTY_SCREEN(ty, left, bottom));
             Termcell *cells_dst = &(TERMPTY_SCREEN(ty, to_left, to_bottom));
             int x;
             if (to_left <= left)
               {
                  /* -> */
                  for (x = 0; x < len; x++)
                    {
                       if (&(cells_src[x]) != &(cells_dst[x]))
                         {
                            TERMPTY_CELL_COPY(ty, &(cells_src[x]), &(cells_dst[x]), 1);
                         }
                    }
               }
             else
               {
                  /* <- */
                  for (x = len - 1; x >= 0; x--)
                    {
                       if (&(cells_src[x]) != &(cells_dst[x]))
                         {
                            TERMPTY_CELL_COPY(ty, &(cells_src[x]), &(cells_dst[x]), 1);
                         }
                    }
               }
          }
     }
}

static void
_handle_esc_csi_cursor_pos_set(Termpty *ty, Eina_Unicode **b,
                               const Eina_Unicode *cc)
{
   int cx = 0, cy = 0;
   ty->cursor_state.wrapnext = 0;
   cy = _csi_arg_get(ty, b);
   cx = _csi_arg_get(ty, b);

   if ((cx == -ESC_ARG_ERROR) || (cy == -ESC_ARG_ERROR))
     return;

   DBG("cursor pos set (%s) (%d;%d)", (*cc == 'H') ? "CUP" : "HVP",
       cx, cy);
   cx--;
   if (cx < 0)
     cx = 0;
   /* Clamp before the origin-mode margins come in: with margins set and an
    * argument at int's ceiling, cx + left_margin would overflow and sneak
    * past every clamp below as a negative value, and the next write would
    * go through a wild cells pointer. */
   if (cx >= ty->w)
     cx = ty->w - 1;
   if (ty->termstate.restrict_cursor)
     {
        cx += ty->termstate.left_margin;
        if (ty->termstate.right_margin > 0 && cx >= ty->termstate.right_margin)
          cx = ty->termstate.right_margin - 1;
     }
   if (cx >= ty->w)
     cx = ty->w -1;
   ty->cursor_state.cx = cx;


   cy--;
   if (cy < 0)
     cy = 0;
   if (cy >= ty->h)
     cy = ty->h - 1;
   if (ty->termstate.restrict_cursor)
     {
        cy += ty->termstate.top_margin;
        if (ty->termstate.bottom_margin > 0 && cy >= ty->termstate.bottom_margin)
          cy = ty->termstate.bottom_margin - 1;
     }
   if (cy >= ty->h)
     cy = ty->h - 1;
   ty->cursor_state.cy = cy;
}

static void
_handle_esc_csi_decscusr(Termpty *ty, Eina_Unicode **b)
{
  int arg = _csi_arg_get(ty, b);
  Cursor_Shape shape = CURSOR_SHAPE_BLOCK;

  DBG("DECSCUSR (%d) Set Cursor Shape", arg);

  switch (arg)
    {
     case -ESC_ARG_ERROR:
        return;
     case -ESC_ARG_NO_VALUE:
        EINA_FALLTHROUGH;
     case 0:
        EINA_FALLTHROUGH;
     case 1:
        EINA_FALLTHROUGH;
     case 2:
        shape = CURSOR_SHAPE_BLOCK;
        break;
     case 3:
        EINA_FALLTHROUGH;
     case 4:
        shape = CURSOR_SHAPE_UNDERLINE;
        break;
     case 5:
        EINA_FALLTHROUGH;
     case 6:
        shape = CURSOR_SHAPE_BAR;
        break;
     default:
        WRN("Invalid DECSCUSR %d", arg);
        ty->decoding_error = EINA_TRUE;
        return;
    }

  termio_set_cursor_shape(ty->obj, shape);
}

static void
_handle_esc_csi_term_version(Termpty *ty, Eina_Unicode **b)
{
  int arg = _csi_arg_get(ty, b);

  DBG("CSI Term version (%d)", arg);

  switch (arg)
    {
     case -ESC_ARG_ERROR:
        return;
     case -ESC_ARG_NO_VALUE:
        EINA_FALLTHROUGH;
     case 0:
        break;
     default:
        WRN("Invalid Term Version %d", arg);
        ty->decoding_error = EINA_TRUE;
        return;
    }
  TERMPTY_WRITE_STR("\033P>|" PACKAGE_NAME "(" PACKAGE_VERSION ")\033\\");
}

static void
_handle_esc_csi_decsace(Termpty *ty, Eina_Unicode **b)
{
  int arg = _csi_arg_get(ty, b);

  DBG("DECSACE (%d) Select Attribute Change Extent", arg);

  switch (arg)
    {
     case -ESC_ARG_ERROR:
        return;
     case -ESC_ARG_NO_VALUE:
        EINA_FALLTHROUGH;
     case 0:
        EINA_FALLTHROUGH;
     case 1:
        ty->termstate.sace_rectangular = 0;
        break;
     case 2:
        ty->termstate.sace_rectangular = 1;
        break;
     default:
        WRN("Invalid DECSACE %d", arg);
        ty->decoding_error = EINA_TRUE;
        return;
    }
}

/* Shift cells [x, max_right) of a row right by n, losing those pushed past
 * max_right, and blank the n cells opened at x. */
static void
_cells_insert_blanks(Termpty *ty, Termcell *cells, int x, int max_right,
                     int n)
{
   if (n > max_right - x)
     n = max_right - x;
   if (n <= 0)
     return;
   TERMPTY_CELL_MOVE(ty, &(cells[x]), &(cells[x + n]), max_right - x - n);
   termpty_cell_codepoint_att_fill(ty, ' ', ty->termstate.att,
                                   &(cells[x]), n);
}

static void
_handle_esc_csi_decic(Termpty *ty, Eina_Unicode **b)
{
   int arg = _csi_arg_get(ty, b);
   int top = 0;
   int bottom = ty->h;
   int max_right = ty->w;

   DBG("DECIC Insert %d Column", arg);

   if (arg == -ESC_ARG_ERROR)
     return;
   if (arg < 1)
     arg = 1;
   if (ty->termstate.top_margin > 0)
     {
        if (ty->cursor_state.cy < ty->termstate.top_margin)
          return;
        top = ty->termstate.top_margin;
     }
   if (ty->termstate.bottom_margin != 0)
     {
        if (ty->cursor_state.cy >= ty->termstate.bottom_margin)
          return;
        bottom = ty->termstate.bottom_margin;
     }

   if (((ty->termstate.left_margin > 0)
        && (ty->cursor_state.cx < ty->termstate.left_margin))
       || ((ty->termstate.right_margin > 0)
           && (ty->cursor_state.cx >= ty->termstate.right_margin)))
     return;
   if (ty->termstate.right_margin > 0)
     max_right = ty->termstate.right_margin;

   ty->cursor_state.wrapnext = 0;
   for (; top < bottom; top++)
     _cells_insert_blanks(ty, &(TERMPTY_SCREEN(ty, 0, top)),
                          ty->cursor_state.cx, max_right, arg);
}

static void
_handle_esc_csi_decdc(Termpty *ty, Eina_Unicode **b)
{
   int arg = _csi_arg_get(ty, b);
   int y = 0;
   int max_y = ty->h;
   int max_x = ty->w;
   int lim;

   DBG("DECDC Delete %d Column", arg);

   if (arg == -ESC_ARG_ERROR)
     return;
   if (arg < 1)
     arg = 1;
   if (ty->termstate.top_margin > 0)
     {
        if (ty->cursor_state.cy < ty->termstate.top_margin)
          return;
        y = ty->termstate.top_margin;
     }
   if (ty->termstate.bottom_margin != 0)
     {
        if (ty->cursor_state.cy >= ty->termstate.bottom_margin)
          return;
        max_y = ty->termstate.bottom_margin;
     }

   if (ty->termstate.right_margin > 0)
     {
        if (ty->cursor_state.cx >= ty->termstate.right_margin)
          return;
        max_x = ty->termstate.right_margin;
     }

   if (((ty->termstate.left_margin > 0)
        && (ty->cursor_state.cx < ty->termstate.left_margin)))
     return;

   TERMPTY_RESTRICT_FIELD(arg, 1, max_x + 1);
   lim = max_x - arg;
   for (; y < max_y; y++)
     {
        int x;
        Termcell *cells = &(TERMPTY_SCREEN(ty, 0, y));

        x = ty->cursor_state.cx;
        if (x < lim)
          {
             TERMPTY_CELL_MOVE(ty, &(cells[x + arg]), &(cells[x]), lim - x);
             x = lim;
          }
        for (; x < max_x; x++)
          {
             cells[x].codepoint = ' ';
             if (EINA_UNLIKELY(cells[x].att.link_id))
               term_link_refcount_dec(ty, cells[x].att.link_id, 1);
             cells[x].att = ty->termstate.att;
             cells[x].att.link_id = 0;
             cells[x].att.dblwidth = 0;
          }
     }
}

static void
_handle_esc_csi_ich(Termpty *ty, Eina_Unicode **ptr)
{
   Eina_Unicode *b = *ptr;
   int arg = _csi_arg_get(ty, &b);
   int max = ty->w;

   if (arg == -ESC_ARG_ERROR)
     return;
   TERMPTY_RESTRICT_FIELD(arg, 1, ty->w * ty->h);

   DBG("ICH - Insert %d Characters", arg);

   if (ty->termstate.lr_margins)
     {
        if ((ty->termstate.left_margin)
            && (ty->cursor_state.cx < ty->termstate.left_margin))
          {
             return;
          }
        if (ty->termstate.right_margin)
          {
             if (ty->cursor_state.cx >= ty->termstate.right_margin)
               {
                  return;
               }
             max = ty->termstate.right_margin;
          }
     }

   ty->cursor_state.wrapnext = 0;
   _cells_insert_blanks(ty, &(TERMPTY_SCREEN(ty, 0, ty->cursor_state.cy)),
                        ty->cursor_state.cx, max, arg);
}

static void
_handle_esc_csi_cuu(Termpty *ty, Eina_Unicode **ptr)
{
   Eina_Unicode *b = *ptr;
   int arg = _csi_arg_get(ty, &b);

   if (arg == -ESC_ARG_ERROR)
     return;
   if (arg < 1)
     arg = 1;
   DBG("CUU - Cursor Up %d", arg);
   ty->cursor_state.wrapnext = 0;
   ty->cursor_state.cy = MAX(0, ty->cursor_state.cy - arg);
   TERMPTY_RESTRICT_FIELD(ty->cursor_state.cy, 0, ty->h);
   if (ty->termstate.restrict_cursor && (ty->termstate.top_margin > 0)
       && (ty->cursor_state.cy < ty->termstate.top_margin))
     {
        ty->cursor_state.cy = ty->termstate.top_margin;
     }
}

static void
_handle_esc_csi_cud_or_vpr(Termpty *ty, Eina_Unicode **ptr,
                           const Eina_Unicode *cc)
{
   Eina_Unicode *b = *ptr;
   int arg = _csi_arg_get(ty, &b);

   if (arg == -ESC_ARG_ERROR)
     return;

   if (arg < 1)
     arg = 1;

   if (*cc == 'e')
     {
        DBG("VPR - Vertical Position Relative: %d", arg);
     }
   else
     {
        DBG("CUD - Cursor Down: %d", arg);
     }

   ty->cursor_state.wrapnext = 0;
   ty->cursor_state.cy = MIN(ty->h - 1, ty->cursor_state.cy + arg);
   TERMPTY_RESTRICT_FIELD(ty->cursor_state.cy, 0, ty->h);
   if (ty->termstate.restrict_cursor && (ty->termstate.bottom_margin > 0)
       && (ty->cursor_state.cy >= ty->termstate.bottom_margin))
     {
        ty->cursor_state.cy = ty->termstate.bottom_margin - 1;
     }
}

static void
_handle_esc_csi_cuf(Termpty *ty, Eina_Unicode **ptr)
{
   Eina_Unicode *b = *ptr;
   int arg = _csi_arg_get(ty, &b);

   if (arg == -ESC_ARG_ERROR)
     return;
   if (arg < 1)
     arg = 1;
   DBG("CUF - Cursor Forward %d", arg);
   ty->cursor_state.wrapnext = 0;
   ty->cursor_state.cx += arg;
   TERMPTY_RESTRICT_FIELD(ty->cursor_state.cx, 0, ty->w);
   if (ty->termstate.restrict_cursor && (ty->termstate.right_margin != 0)
       && (ty->cursor_state.cx >= ty->termstate.right_margin))
     {
        ty->cursor_state.cx = ty->termstate.right_margin - 1;
     }
}

static void
_handle_esc_csi_cub(Termpty *ty, Eina_Unicode **ptr)
{
   Eina_Unicode *b = *ptr;
   int arg = _csi_arg_get(ty, &b);

   if (arg == -ESC_ARG_ERROR)
     return;
   if (arg < 1)
     arg = 1;
   DBG("CUB - Cursor Backward %d", arg);
   ty->cursor_state.wrapnext = 0;
   ty->cursor_state.cx -= arg;
   TERMPTY_RESTRICT_FIELD(ty->cursor_state.cx, 0, ty->w);
   if (ty->termstate.restrict_cursor && (ty->termstate.left_margin != 0)
       && (ty->cursor_state.cx < ty->termstate.left_margin))
     {
        ty->cursor_state.cx = ty->termstate.left_margin;
     }
}

static void
_handle_esc_csi_cha(Termpty *ty, Eina_Unicode **ptr,
                    const Eina_Unicode *cc)
{
   Eina_Unicode *b = *ptr;
   int arg = _csi_arg_get(ty, &b);
   int min = 0;
   int max = ty->w;

   if (*cc == '`')
     {
        DBG("HPA - Horizontal Position Absolute: %d", arg);
     }
   else
     {
        DBG("CHA - Cursor Horizontal Absolute: %d", arg);
     }
   if (arg == -ESC_ARG_ERROR)
     return;
   if (arg < 1)
     arg = 1;
   ty->cursor_state.wrapnext = 0;
   if (ty->termstate.restrict_cursor)
     {
        if (ty->termstate.left_margin)
          {
             arg += ty->termstate.left_margin;
          }
        if (ty->termstate.right_margin)
          {
             max = ty->termstate.right_margin;
          }
     }
   ty->cursor_state.cx = arg - 1;
   TERMPTY_RESTRICT_FIELD(ty->cursor_state.cx, min, max);
}

static void
_handle_esc_csi_cht(Termpty *ty, Eina_Unicode **ptr)
{
   Eina_Unicode *b = *ptr;
   int arg = _csi_arg_get(ty, &b);

   if (arg == -ESC_ARG_ERROR)
     return;
   TERMPTY_RESTRICT_FIELD(arg, 1, ty->w);
   DBG("CHT - Cursor Forward Tabulation: %d", arg);
   _tab_forward(ty, arg);
}

static void
_handle_esc_csi_ed(Termpty *ty, Eina_Unicode **ptr)
{
   Eina_Unicode *b = *ptr;
   int arg = _csi_arg_get(ty, &b);

   if (arg == -ESC_ARG_ERROR)
     return;
   if (arg < 1)
     arg = 0;
   /* 3J erases the backlog,
    * 2J erases the screen,
    * 1J erase from screen start to cursor,
    * 0J erase form cursor to end of screen
    */
   DBG("ED/DECSED %d: erase in display", arg);
   switch (arg)
     {
      case TERMPTY_CLR_END /* 0 */:
      case TERMPTY_CLR_BEGIN /* 1 */:
      case TERMPTY_CLR_ALL /* 2 */:
         termpty_clear_screen(ty, arg);
         break;
      case 3:
         termpty_clear_backlog(ty);
         break;
      default:
         ERR("invalid EL/DECSEL argument %d", arg);
         ty->decoding_error = EINA_TRUE;
     }
   TERMPTY_RESTRICT_FIELD(arg, 1, ty->w);
}

static void
_handle_esc_csi_decsed(Termpty *ty, Eina_Unicode **ptr)
{
   WRN("DECSED - Selective Erase in Display: Unsupported");
   _handle_esc_csi_ed(ty, ptr);
}

static void
_handle_esc_csi_el(Termpty *ty, Eina_Unicode **ptr)
{
   Eina_Unicode *b = *ptr;
   int arg = _csi_arg_get(ty, &b);

   if (arg == -ESC_ARG_ERROR)
     return;
   if (arg < 1)
     arg = 0;
   DBG("EL - Erase in Line: %d", arg);
   switch (arg)
     {
      case TERMPTY_CLR_END:
      case TERMPTY_CLR_BEGIN:
      case TERMPTY_CLR_ALL:
         termpty_clear_line(ty, arg, ty->w);
         break;
      default:
         ERR("invalid EL/DECSEL argument %d", arg);
         ty->decoding_error = EINA_TRUE;
     }
}

static void
_handle_esc_csi_decsel(Termpty *ty, Eina_Unicode **ptr)
{
   WRN("DECSEL - Selective Erase in Line: Unsupported");
   _handle_esc_csi_el(ty, ptr);
}

static void
_handle_esc_csi_il(Termpty *ty, Eina_Unicode **ptr)
{
   Eina_Unicode *b = *ptr;
   int arg = _csi_arg_get(ty, &b);
   int sy1, sy2;

   if (arg == -ESC_ARG_ERROR)
     return;

   TERMPTY_RESTRICT_FIELD(arg, 1, ty->h);
   DBG("IL - Insert Lines: %d", arg);

   if (!_cursor_is_within_margins(ty))
     return;

   sy1 = ty->termstate.top_margin;
   sy2 = ty->termstate.bottom_margin;
   if (ty->termstate.bottom_margin == 0)
     {
        ty->termstate.top_margin = ty->cursor_state.cy;
        ty->termstate.bottom_margin = ty->h;
     }
   else
     {
        ty->termstate.top_margin = ty->cursor_state.cy;
        if (ty->termstate.bottom_margin <= ty->termstate.top_margin)
          ty->termstate.bottom_margin = ty->termstate.top_margin + 1;
     }
   termpty_text_scroll_rev_lines(ty, arg);
   ty->termstate.top_margin = sy1;
   ty->termstate.bottom_margin = sy2;
   ty->cursor_state.cx = ty->termstate.left_margin;
}

static void
_handle_esc_csi_dl(Termpty *ty, Eina_Unicode **ptr)
{
   Eina_Unicode *b = *ptr;
   int arg = _csi_arg_get(ty, &b);
   int sy1, sy2;

   if (arg == -ESC_ARG_ERROR)
     return;

   TERMPTY_RESTRICT_FIELD(arg, 1, ty->h);
   DBG("DL - Delete Lines: %d", arg);

   if (!_cursor_is_within_margins(ty))
     return;

   sy1 = ty->termstate.top_margin;
   sy2 = ty->termstate.bottom_margin;
   if (ty->termstate.bottom_margin == 0)
     {
        ty->termstate.top_margin = ty->cursor_state.cy;
        ty->termstate.bottom_margin = ty->h;
     }
   else
     {
        ty->termstate.top_margin = ty->cursor_state.cy;
        if (ty->termstate.bottom_margin <= ty->termstate.top_margin)
          ty->termstate.bottom_margin = ty->termstate.top_margin + 1;
     }
   termpty_text_scroll_lines(ty, arg);
   ty->termstate.top_margin = sy1;
   ty->termstate.bottom_margin = sy2;
   ty->cursor_state.cx = ty->termstate.left_margin;
}

static void
_handle_esc_csi_su(Termpty *ty, Eina_Unicode **ptr)
{
   Eina_Unicode *b = *ptr;
   int arg = _csi_arg_get(ty, &b);

   if (arg == -ESC_ARG_ERROR)
     return;

   TERMPTY_RESTRICT_FIELD(arg, 1, ty->h);
   DBG("SU - Scroll Up: %d", arg);
   termpty_text_scroll_lines(ty, arg);
}

static void
_handle_esc_csi_sd(Termpty *ty, Eina_Unicode **ptr)
{
   Eina_Unicode *b = *ptr;
   int arg = _csi_arg_get(ty, &b);

   if (arg == -ESC_ARG_ERROR)
     return;
   if (arg == 0)
     {
        WRN("Track Mouse: TODO");
        return;
     }

   TERMPTY_RESTRICT_FIELD(arg, 1, ty->h);
   DBG("SD - Scroll Down: %d", arg);
   termpty_text_scroll_rev_lines(ty, arg);
}

static void
_handle_xterm_unset_title_modes(Termpty *ty EINA_UNUSED,
                                Eina_Unicode **ptr EINA_UNUSED,
                                const Eina_Unicode * const end EINA_UNUSED)
{
   DBG("Unset Title Modes: TODO");
}

static void
_handle_sixel_regis_graphics_attributes(Termpty *ty EINA_UNUSED,
                                        Eina_Unicode **ptr EINA_UNUSED)
{
   DBG("Sixel/ReGIS Graphics Attributes: TODO");
}

static void
_handle_esc_csi_decst8c(Termpty *ty, Eina_Unicode **ptr)
{
   Eina_Unicode *b = *ptr;
   int arg = _csi_arg_get(ty, &b);
   int i;

   if (arg == -ESC_ARG_ERROR)
     return;
   if ((arg != -ESC_ARG_NO_VALUE) && (arg != 5))
     {
        ERR("Invalid DECST8C argument");
        ty->decoding_error = EINA_TRUE;
        return;
     }

   DBG("DECST8C - Set Tab at Every 8 Columns: %d", arg);
   termpty_clear_tabs_on_screen(ty);
   for (i = 0; i < ty->w; i += TAB_WIDTH)
     {
        TAB_SET(ty, i);
     }
}

static void
_handle_esc_csi_ctc(Termpty *ty, Eina_Unicode **ptr)
{
   Eina_Unicode *b = *ptr;
   int arg = _csi_arg_get(ty, &b);

   if (arg == -ESC_ARG_ERROR)
     return;

   DBG("CTC - Cursor Tab Control: %d", arg);
   switch (arg)
     {
      case -ESC_ARG_NO_VALUE:
         EINA_FALLTHROUGH;
      case 0:
        TAB_SET(ty, ty->cursor_state.cx);
        break;
      case 2:
        TAB_UNSET(ty, ty->cursor_state.cx);
        break;
      case 4:
        EINA_FALLTHROUGH;
      case 5:
        termpty_clear_tabs_on_screen(ty);
        break;
      default:
         ERR("invalid CTC argument %d", arg);
         ty->decoding_error = EINA_TRUE;
     }
}

static void
_handle_esc_csi_tbc(Termpty *ty, Eina_Unicode **ptr)
{
   Eina_Unicode *b = *ptr;
   int arg = _csi_arg_get(ty, &b);

   if (arg == -ESC_ARG_ERROR)
     return;
   DBG("TBC - Tab Clear: %d", arg);
   switch (arg)
     {
      case -ESC_ARG_NO_VALUE:
         EINA_FALLTHROUGH;
      case 0:
        TAB_UNSET(ty, ty->cursor_state.cx);
        break;
      case 2:
         EINA_FALLTHROUGH;
      case 3:
         EINA_FALLTHROUGH;
      case 5:
        termpty_clear_tabs_on_screen(ty);
        break;
      default:
        ERR("Tabulation Clear (TBC) with invalid argument: %d", arg);
        ty->decoding_error = EINA_TRUE;
     }
}

static void
_handle_esc_csi_ech(Termpty *ty, Eina_Unicode **ptr)
{
   Eina_Unicode *b = *ptr;
   int arg = _csi_arg_get(ty, &b);

   if (arg == -ESC_ARG_ERROR)
     return;
   DBG("ECH - Erase Character: %d", arg);
   TERMPTY_RESTRICT_FIELD(arg, 1, ty->w);
   termpty_clear_line(ty, TERMPTY_CLR_END, arg);
}

static void
_handle_esc_csi_cbt(Termpty *ty, Eina_Unicode **ptr)
{
   Eina_Unicode *b = *ptr;
   int cx = ty->cursor_state.cx;
   int arg = _csi_arg_get(ty, &b);

   if (arg == -ESC_ARG_ERROR)
     return;
   DBG("CBT - Cursor Horizontal Backward Tabulation: %d", arg);

   TERMPTY_RESTRICT_FIELD(arg, 1, ty->w);
   for (; arg > 0; arg--)
     {
        do
          {
             cx--;
          }
        while ((cx >= 0) && (!TAB_TEST(ty, cx)));
     }

   ty->cursor_state.cx = cx;
   TERMPTY_RESTRICT_FIELD(ty->cursor_state.cx, 0, ty->w);
}

static void
_handle_esc_csi_rep(Termpty *ty, Eina_Unicode **ptr)
{
   Eina_Unicode *b = *ptr;
   int arg = _csi_arg_get(ty, &b);

   if (arg == -ESC_ARG_ERROR)
     return;
   DBG("REP - Repeat last character %d times", arg);

   if (ty->last_char)
     {
        Eina_Unicode run[256];
        int i, n;

        if (arg <= 0)
          {
             arg = 1;
          }
        else
          {
             arg = termpty_text_repeat_count(ty, ty->last_char, arg);
          }
        n = MIN(arg, (int)EINA_C_ARRAY_LENGTH(run));
        for (i = 0; i < n; i++)
          run[i] = ty->last_char;
        for (; arg > 0; arg -= n)
          {
             n = MIN(arg, (int)EINA_C_ARRAY_LENGTH(run));
             termpty_text_append(ty, run, n);
          }
     }
}

static void
_handle_esc_csi_da(Termpty *ty, Eina_Unicode **ptr)
{
   Eina_Unicode *b = *ptr;
   char bf[32];
   char start = 'X';
   int arg;
   int len;

   if (b)
     {
        start = *b;
     }
   arg = _csi_arg_get(ty, &b);

   if ((arg == -ESC_ARG_ERROR) || (arg > 0))
     return;

   DBG("DA - Device Attributes");
   switch (start)
     {
      case '=':
        /* Tertiary device attributes
         * Device ID is set to ~~TY in ascii:
         * - '~' is 7E
         * - 'T' is 54
         * - 'Y' is 59
         */
        len = snprintf(bf, sizeof(bf), "\033P!|7E7E5459\033\\");
        break;
      case '>':
        /* Secondary device attributes
         *  0 → VT100
         *  1 → VT220
         *  2 → VT240
         * 18 → VT330
         * 19 → VT340
         * 24 → VT320
         * 41 → VT420
         * 61 → VT510
         * 64 → VT520
         * 65 → VT525
         */
        len = snprintf(bf, sizeof(bf), "\033[>61;337;%ic", 0);
        break;
      default:
        /* Primary device attributes
         * 1       132 columns
         * 2       Printer port
         * 4       Sixel
         * 6       Selective erase
         * 7       Soft character set (DRCS)
         * 8       User-defined keys (UDKs)
         * 9       National replacement character sets (NRCS) (International terminal only)
         * 12      Yugoslavian (SCS)
         * 15      Technical character set
         * 18      Windowing capability
         * 21      Horizontal scrolling
         * 22      Color
         * 23      Greek
         * 24      Turkish
         * 28      Rectangular editing
         * 29      ANSI text locator
         * 42      ISO Latin-2 character set
         * 44      PCTerm
         * 45      Soft key map
         * 46      ASCII emulation
         * 52      Clipboard access (OSC 52)
         */
        len = snprintf(bf, sizeof(bf), "\033[?64;1;9;15;18;21;22;28;52c");
     }
   termpty_write(ty, bf, len);
}

static void
_handle_esc_csi_uts(Termpty *ty, Eina_Unicode **ptr)
{
   Eina_Unicode *b = *ptr;
   int arg = _csi_arg_get(ty, &b);

   if (arg == -ESC_ARG_ERROR)
     return;
   DBG("UTS - Unset Tab Stop: %d", arg);
   TERMPTY_RESTRICT_FIELD(arg, 0, ty->w);
   TAB_UNSET(ty, arg);
}

static void
_handle_esc_csi_vpa(Termpty *ty, Eina_Unicode **ptr)
{
   Eina_Unicode *b = *ptr;
   int arg = _csi_arg_get(ty, &b);
   int max = ty->h + 1;

   if (arg == -ESC_ARG_ERROR)
     return;
   DBG("VPA - Cursor Vertical Position Absolute: %d", arg);
   if (ty->termstate.restrict_cursor && (ty->termstate.bottom_margin > 0))
     {
        max = ty->termstate.bottom_margin + 1;
     }
   TERMPTY_RESTRICT_FIELD(arg, 1, max);
   ty->cursor_state.wrapnext = 0;
   ty->cursor_state.cy = arg - 1;
}

static void
_handle_esc_csi_decswbv(Termpty *ty, Eina_Unicode **ptr)
{
   Eina_Unicode *b = *ptr;
   int arg = _csi_arg_get(ty, &b);

   if (arg == -ESC_ARG_ERROR)
     return;
   DBG("DECSWBV - Set Warning Bell Volume: %d", arg);
   switch (arg)
     {
      case 1:
         DBG("Bell is off");
         break;
      case 2:
         EINA_FALLTHROUGH;
      case 3:
         EINA_FALLTHROUGH;
      case 4:
         DBG("Bell volume is low");
         break;
      default:
         DBG("Bell volume is high");
     }
}

static void
_handle_resize_by_chars(Termpty *ty, Eina_Unicode **ptr)
{
   Eina_Unicode *b = *ptr;
   int w, h;

   h = _csi_arg_get(ty, &b);
   w = _csi_arg_get(ty, &b);

   if ((w == -ESC_ARG_ERROR) || (h == -ESC_ARG_ERROR))
     return;
   if (w == -ESC_ARG_NO_VALUE)
     {
        w = ty->w;
     }
   if (h == -ESC_ARG_NO_VALUE)
     {
        h = ty->h;
     }
   if ((w == ty->w) && (h == ty->h))
     {
        return;
     }
   DBG("Window manipulation: resize to %dx%d", w, h);

#if defined(BINARY_TYFUZZ)
   /* sizes a window could have, small enough to keep the fuzzers fast */
   if ((w < 1) || (h < 1) || (w > 300) || (h > 100))
     return;
#endif
#if defined(BINARY_TYTEST) || defined(BINARY_TYFUZZ)
   if (!tytest_resize_budget_take())
     return;
#endif

   /* ONLY FOR TESTING PURPOSE FTM */
#if defined(BINARY_TYTEST) || defined(BINARY_TYFUZZ) || defined(ENABLE_TEST_UI)
     {
#if defined(ENABLE_TEST_UI)
        Evas_Object *wn;
        int step_w = 0, step_h = 0, base_w = 0, base_h = 0;

        wn = termio_win_get(ty->obj);
        elm_win_size_base_get(wn, &base_w, &base_h);
        elm_win_size_step_get(wn, &step_w, &step_h);
        evas_object_resize(wn,
                           base_w + step_w * w,
                           base_h + step_h * h);
#else
        tytest_termio_resize(w, h);
#endif
        termpty_resize(ty, w, h);
     }
#endif
}

struct tag_TitleIconElem {
     const char *title;
     const char *icon;
     struct tag_TitleIconElem *next;
};

/* As in xterm and kitty: a push past the limit drops the oldest entry */
#define TITLE_ICON_STACK_MAX 10

static void _title_icon_elem_free(TitleIconElem *elem);

static void
_title_icon_stack_push(Termpty *ty, Eina_Unicode **p)
{
   int arg = _csi_arg_get(ty, p);
   TitleIconElem *elem = calloc(1, sizeof(*elem));
   int i;

   if (!elem)
     return;


   switch (arg)
     {
      case -ESC_ARG_ERROR:
         free(elem);
         return;
      case -ESC_ARG_NO_VALUE:
         EINA_FALLTHROUGH;
      case 0:
         elem->title = eina_stringshare_ref(ty->prop.title);
         elem->icon = eina_stringshare_ref(ty->prop.icon);
         break;
      case 1:
         elem->icon = eina_stringshare_ref(ty->prop.icon);
         break;
      case 2:
         elem->title = eina_stringshare_ref(ty->prop.title);
         break;
      default:
         break;
     }
   if (!elem->title)
     elem->title = ty->title_icon_stack ?
        eina_stringshare_ref(ty->title_icon_stack->title) :
        eina_stringshare_ref(ty->prop.title);
   if (!elem->icon)
     elem->icon = ty->title_icon_stack ?
        eina_stringshare_ref(ty->title_icon_stack->icon) :
        eina_stringshare_ref(ty->prop.icon);
   elem->next = ty->title_icon_stack;
   ty->title_icon_stack = elem;

   for (i = 1; elem->next && i < TITLE_ICON_STACK_MAX; i++)
     elem = elem->next;
   while (elem->next)
     {
        TitleIconElem *oldest = elem->next;

        elem->next = oldest->next;
        _title_icon_elem_free(oldest);
     }
}

static void
_title_icon_elem_free(TitleIconElem *elem)
{
   eina_stringshare_del(elem->icon);
   eina_stringshare_del(elem->title);
   free(elem);
}

void
termpty_title_icon_stack_free(Termpty *ty)
{
   while (ty->title_icon_stack)
     {
        TitleIconElem *elem = ty->title_icon_stack;

        ty->title_icon_stack = elem->next;
        _title_icon_elem_free(elem);
     }
}

static void
_title_icon_stack_pop(Termpty *ty, Eina_Unicode **p)
{
   int arg = _csi_arg_get(ty, p);
   TitleIconElem *elem = ty->title_icon_stack;

   if (!elem)
     return;

   switch (arg)
     {
      case -ESC_ARG_ERROR:
         return;
      case -ESC_ARG_NO_VALUE:
         EINA_FALLTHROUGH;
      case 0:
         eina_stringshare_del(ty->prop.icon);
         ty->prop.icon = eina_stringshare_ref(elem->icon);
         if (ty->cb.set_icon.func)
           ty->cb.set_icon.func(ty->cb.set_icon.data);
         eina_stringshare_del(ty->prop.title);
         ty->prop.title = eina_stringshare_ref(elem->title);
         if (ty->cb.set_title.func)
           ty->cb.set_title.func(ty->cb.set_title.data);
         break;
      case 1:
         eina_stringshare_del(ty->prop.icon);
         ty->prop.icon = eina_stringshare_ref(elem->icon);
         if (ty->cb.set_icon.func)
           ty->cb.set_icon.func(ty->cb.set_icon.data);
         break;
      case 2:
         eina_stringshare_del(ty->prop.title);
         ty->prop.title = eina_stringshare_ref(elem->title);
         if (ty->cb.set_title.func)
           ty->cb.set_title.func(ty->cb.set_title.data);
         break;
      default:
         break;
     }
   ty->title_icon_stack = elem->next;
   _title_icon_elem_free(elem);
}

/* XTWINOPS CSI 14 t: reply CSI 4 ; height ; width t, Ps=2 for the window */
static void
_report_text_area_pixels(Termpty *ty, Eina_Unicode **ptr)
{
   char bf[64];
   int what = _csi_arg_get(ty, ptr);
   int w = 0, h = 0, len;

   if ((what == -ESC_ARG_NO_VALUE) || (what == 0))
     {
        int64_t wp = (int64_t)ty->w * ty->cell_w;
        int64_t hp = (int64_t)ty->h * ty->cell_h;
        w = (int)MAX(0, MIN(wp, INT32_MAX));
        h = (int)MAX(0, MIN(hp, INT32_MAX));
     }
   else if (what == 2)
     termio_window_size_get(ty->obj, &w, &h);
   else
     return;
   len = snprintf(bf, sizeof(bf), "\033[4;%d;%dt", h, w);
   termpty_write(ty, bf, len);
}

/* XTWINOPS CSI 16 t: reply CSI 6 ; height ; width t */
static void
_report_cell_pixels(Termpty *ty)
{
   char bf[64];
   int len = snprintf(bf, sizeof(bf), "\033[6;%d;%dt", ty->cell_h, ty->cell_w);

   termpty_write(ty, bf, len);
}

/* XTWINOPS CSI 18 t: reply CSI 8 ; height ; width t */
static void
_report_text_area_chars(Termpty *ty)
{
   char bf[64];
   int len = snprintf(bf, sizeof(bf), "\033[8;%d;%dt", ty->h, ty->w);

   termpty_write(ty, bf, len);
}

static void
_handle_window_manipulation(Termpty *ty, Eina_Unicode **ptr)
{
   Eina_Unicode *b = *ptr;
   Eina_Unicode *p;
   int arg;

   /* XTWINOPS is plain CSI Ps ; Ps ; Ps t only (ECMA-48 5.4.1) */
   for (p = b; *p; p++)
     if ((*p == '>') || (*p == '?') || (*p == '=') || (*p == '<'))
       {
          WRN("unhandled window manipulation with a private marker");
          ty->decoding_error = EINA_TRUE;
          return;
       }
   arg = _csi_arg_get(ty, &b);

   if (arg == -ESC_ARG_ERROR)
     return;
   DBG("Window manipulation: %d", arg);
   switch (arg)
     {
      case 8:
         _handle_resize_by_chars(ty, &b);
         break;
      case 14:
         _report_text_area_pixels(ty, &b);
         break;
      case 16:
         _report_cell_pixels(ty);
         break;
      case 18:
         _report_text_area_chars(ty);
         break;
      case 22:
        _title_icon_stack_push(ty, &b);
        break;
      case 23:
        _title_icon_stack_pop(ty, &b);
        break;
      default:
        // many others
        WRN("unhandled window manipulation %d", arg);
        ty->decoding_error = EINA_TRUE;
        break;
     }
}


static Eina_Bool
_xmod_resource_is_valid(int resource)
{
   switch (resource)
     {
      case XMOD_KEYBOARD:
        EINA_FALLTHROUGH;
      case XMOD_CURSOR:
        EINA_FALLTHROUGH;
      case XMOD_FUNCTIONS:
        EINA_FALLTHROUGH;
      case XMOD_KEYPAD:
        EINA_FALLTHROUGH;
      case XMOD_OTHER:
        EINA_FALLTHROUGH;
      case XMOD_STRING:
        EINA_FALLTHROUGH;
      case XMOD_MODIFIERS:
        EINA_FALLTHROUGH;
      case XMOD_SPECIAL:
        return EINA_TRUE;
      default:
        return EINA_FALSE;
     }
}

/* XTMODKEYS: CSI > Pp ; Pv m and CSI > Pp n. XTQMODKEYS: CSI ? Pp m */
static void
_handle_xmodkeys(Termpty *ty,
                 Eina_Unicode cmd, Eina_Unicode **ptr)
{
   Eina_Unicode *b = *ptr;
   Eina_Bool set = (cmd == 'm');
   Eina_Unicode param = *b;
   b++;
   if (param == '?')
     { /* query */
        char bf[32];
        int len;
        int resource = _csi_arg_get(ty, &b);

        if (resource == -ESC_ARG_NO_VALUE)
          return;
        if (!_xmod_resource_is_valid(resource))
          {
             ERR("XTQMODKEYS: Invalid sequence");
             ty->decoding_error = EINA_TRUE;
             return;
          }
        len = snprintf(bf, sizeof(bf), "\033[>%d;%dm",
                       resource, ty->termstate.xmod[resource]);
        termpty_write(ty, bf, len);
        return;
     }
   if (param != '>')
     {
        ERR("XMODKEYS: Invalid sequence");
        ty->decoding_error = EINA_TRUE;
        return;
     }
   if (set)
     {
        int resource = _csi_arg_get(ty, &b);
        int v = _csi_arg_get(ty, &b);

        if (resource == -ESC_ARG_ERROR)
          {
             ERR("XMODKEYS set: Invalid sequence");
             ty->decoding_error = EINA_TRUE;
             return;
          }
        if (resource == -ESC_ARG_NO_VALUE)
          { /* reset all */
             memset(ty->termstate.xmod, 0, sizeof(ty->termstate.xmod));
             return;
          }
        if (!_xmod_resource_is_valid(resource))
          {
             ERR("XMODKEYS set: Invalid sequence");
             ty->decoding_error = EINA_TRUE;
             return;
          }
        if (v < 0)
          v = 0;
        ty->termstate.xmod[resource] = v;
     }
   else
     { /* reset */
        int resource = _csi_arg_get(ty, &b);

        if (!_xmod_resource_is_valid(resource))
          {
             ERR("XMODKEYS reset: Invalid sequence");
             ty->decoding_error = EINA_TRUE;
             return;
          }
        ty->termstate.xmod[resource] = 0;
     }
}

/* For a sequence that is not complete yet: the next read resumes its scan
 * where this one stopped, at cc, rather than rescanning it whole. A scanner
 * clears ty->seq_scanned as it reads it. */
static int
_seq_incomplete(Termpty *ty, const Eina_Unicode *c, const Eina_Unicode *cc)
{
   ty->seq_scanned = cc - c;
   return 0;
}

/* https://sw.kovidgoyal.net/kitty/keyboard-protocol/#progressive-enhancement */
static void
_kitty_kbd_reply(Termpty *ty)
{
   char bf[16];
   int len;

   len = snprintf(bf, sizeof(bf), "\033[?%uu",
                  termpty_kitty_kbd_flags_get(ty));
   termpty_write(ty, bf, len);
}

static void
_handle_esc_csi_kitty_kbd(Termpty *ty, Eina_Unicode **ptr)
{
   Eina_Unicode *b = *ptr;
   Eina_Unicode cmd = *b;
   int flags, arg;

   switch (cmd)
     {
      case '?':
         _kitty_kbd_reply(ty);
         break;
      case '>':
         flags = _csi_arg_get(ty, &b);
         if (flags == -ESC_ARG_ERROR)
           return;
         termpty_kitty_kbd_push(ty, MAX(0, flags)
                                & TERMPTY_KITTY_KBD_SUPPORTED);
         break;
      case '<':
         arg = _csi_arg_get(ty, &b);
         if (arg == -ESC_ARG_ERROR)
           return;
         termpty_kitty_kbd_pop(ty, arg < 0 ? 1 : arg);
         break;
      case '=':
         flags = _csi_arg_get(ty, &b);
         if (flags == -ESC_ARG_ERROR)
           return;
         arg = _csi_arg_get(ty, &b);
         if (arg == -ESC_ARG_ERROR)
           return;
         termpty_kitty_kbd_set(ty, MAX(0, flags)
                               & TERMPTY_KITTY_KBD_SUPPORTED,
                               arg < 0 ? 1 : arg);
         break;
     }
}

/* Returns the codepoints consumed after the CSI introducer, 0 when the CSI
 * is incomplete, or -1 when an ESC right after the introducer aborts it. */
static int
_handle_esc_csi(Termpty *ty, const Eina_Unicode *c, const Eina_Unicode *ce)
{
   const Eina_Unicode *cc, *be;
   Eina_Unicode buf[4096], *b;
   const Eina_Unicode *ccmax = c + sizeof(buf) / sizeof(buf[0]);
   unsigned int scanned = ty->seq_scanned;

   ty->seq_scanned = 0;
   cc = c + scanned;
   b = buf;
   /* C0 controls are executed and are not part of the sequence, as in the
    * DEC parser: https://vt100.net/emu/dec_ansi_parser */
   while ((cc < ce) && (*cc <= '?') && (cc < ccmax))
     {
        if (*cc < ' ')
          {
             /* ESC aborts the CSI to start a new sequence, CAN and SUB cancel
              * it (DEC STD 070 3.5.4.4) */
             if (*cc == ESC)
               return (cc > c) ? cc - c : -1;
             if ((*cc == CAN) || (*cc == SUB))
               return cc + 1 - c;
             _handle_cursor_control(ty, cc);
          }
        else if (!scanned)
          *b++ = *cc;
        cc++;
     }
   if (cc == ccmax)
     {
        ERR("csi parsing overflowed, skipping the whole buffer (binary data?)");
        return cc - c;
     }
   if (cc == ce)
     return _seq_incomplete(ty, c, cc);
   if (scanned)
     {
        const Eina_Unicode *p;

        for (p = c; p < cc; p++)
          if (*p >= ' ')
            *b++ = *p;
     }
   *b = 0;
   be = b;
   b = buf;
   DBG(" CSI: '%s' args '%s'", termptyesc_safechar(*cc), (char *) buf);
   switch (*cc)
     {
        /* sorted by ascii value */
      case '@':
         /* TODO: SL */
         _handle_esc_csi_ich(ty, &b);
        break;
      case 'A':
        /* TODO: SR */
         _handle_esc_csi_cuu(ty, &b);
        break;
      case 'B':
        _handle_esc_csi_cud_or_vpr(ty, &b, cc);
        break;
      case 'C':
        _handle_esc_csi_cuf(ty, &b);
        break;
      case 'D':
        _handle_esc_csi_cub(ty, &b);
        break;
      case 'E':
        _handle_esc_csi_cnl(ty, &b);
        break;
      case 'F':
        _handle_esc_csi_cpl(ty, &b);
        break;
      case 'G':
        _handle_esc_csi_cha(ty, &b, cc);
        break;
      case 'H':
        _handle_esc_csi_cursor_pos_set(ty, &b, cc);
        break;
      case 'I':
        _handle_esc_csi_cht(ty, &b);
        break;
      case 'J':
        if (*b == '?')
          _handle_esc_csi_decsed(ty, &b);
        else
          _handle_esc_csi_ed(ty, &b);
        break;
      case 'K':
        if (*b == '?')
          _handle_esc_csi_decsel(ty, &b);
        else
          _handle_esc_csi_el(ty, &b);
        break;
      case 'L':
        _handle_esc_csi_il(ty, &b);
        break;
      case 'M':
        _handle_esc_csi_dl(ty, &b);
        break;
      case 'P':
        _handle_esc_csi_dch(ty, &b);
        break;
      case 'S':
        if (*b == '?')
          _handle_sixel_regis_graphics_attributes(ty, &b);
        else
          _handle_esc_csi_su(ty, &b);
        break;
      case 'T':
        if (*b == '?')
          _handle_xterm_unset_title_modes(ty, &b, be);
        else
          _handle_esc_csi_sd(ty, &b);
        break;
      case 'W':
        if (*b == '?')
          _handle_esc_csi_decst8c(ty, &b);
        else
          _handle_esc_csi_ctc(ty, &b);
        break;
      case 'X':
        _handle_esc_csi_ech(ty, &b);
        break;
      case 'Z':
        _handle_esc_csi_cbt(ty, &b);
        break;
      case '`':
        _handle_esc_csi_cha(ty, &b, cc);
        break;
      case 'a':
        _handle_esc_csi_cuf(ty, &b);
        break;
      case 'b':
        _handle_esc_csi_rep(ty, &b);
        break;
      case 'c':
        _handle_esc_csi_da(ty, &b);
        break;
      case 'd':
        if (*(cc-1) == ' ')
          _handle_esc_csi_uts(ty, &b);
        else
          _handle_esc_csi_vpa(ty, &b);
        break;
      case 'e':
        _handle_esc_csi_cud_or_vpr(ty, &b, cc);
        break;
      case 'f':
        _handle_esc_csi_cursor_pos_set(ty, &b, cc);
       break;
      case 'g':
        _handle_esc_csi_tbc(ty, &b);
        break;
      case 'h':
        _handle_esc_csi_reset_mode(ty, *cc, b, be);
        break;
      case 'i':
        WRN("TODO: Media Copy (?:%s)", (*b == '?') ? "yes": "no");
        ty->decoding_error = EINA_TRUE;
        break;
      case 'j':
        _handle_esc_csi_cub(ty, &b);
        break;
      case 'k':
        _handle_esc_csi_cuu(ty, &b);
        break;
      case 'l':
        _handle_esc_csi_reset_mode(ty, *cc, b, be);
        break;
      case 'm': // color set
        if (b && (*b == '>' || *b == '?'))
          _handle_xmodkeys(ty, *cc, &b);
        else
          _handle_esc_csi_color_set(ty, &b, be);
        break;
      case 'n':
        if (*b == '>')
          _handle_xmodkeys(ty, *cc, &b);
        else
          _handle_esc_csi_dsr(ty, b);
        break;
      case 'p':
        if (b && *b == '!')
          {
             DBG("soft reset (DECSTR)");
             termpty_soft_reset_state(ty);
          }
        else if (*(cc-1) == '$')
          _handle_esc_csi_decrqm(ty, &b);
        else
          {
             goto unhandled;
          }
        break;
      case 'q':
        if (*(cc-1) == ' ')
          _handle_esc_csi_decscusr(ty, &b);
        else if (*(cc-1) == '"')
          {
             WRN("TODO: select character protection attribute (DECSCA)");
             ty->decoding_error = EINA_TRUE;
          }
        else
          {
             if (*b == '>')
               _handle_esc_csi_term_version(ty, &b);
             else
               {
                  WRN("TODO: Load LEDs (DECLL)");
                  ty->decoding_error = EINA_TRUE;
               }
          }
        break;
      case 'r':
        if (*(cc-1) == '$')
          _handle_esc_csi_deccara(ty, &b, be-1);
        else if (*b == '?')
          /* the '?' makes this XTRESTORE (CSI ? Pm r), not DECSTBM */
          _handle_esc_csi_xtsave(ty, &b, be, EINA_FALSE);
        else
          _handle_esc_csi_decstbm(ty, &b);
        break;
      case 's':
        if (*b == '?')
          /* the '?' makes this XTSAVE (CSI ? Pm s), not SCOSC/DECSLRM */
          _handle_esc_csi_xtsave(ty, &b, be, EINA_TRUE);
        else if (ty->termstate.lr_margins)
          {
            _handle_esc_csi_decslrm(ty, &b);
          }
        else
          {
            DBG("SCOSC: Save Current Cursor Position");
            termpty_cursor_copy(ty, EINA_TRUE);
          }
        break;
      case 't':
        if (*(cc-1) == '$')
          _handle_esc_csi_decrara(ty, &b, be-1);
        else if (*(cc-1) == ' ')
          {
             _handle_esc_csi_decswbv(ty, &b);
          }
        else
          {
             _handle_window_manipulation(ty, &b);
          }
        break;
      case 'u':
        if (cc == c)
          {
             // No parameter. Restore cursor pos
             termpty_cursor_copy(ty, EINA_FALSE);
          }
        else if ((*b == '?') || (*b == '>') || (*b == '<') || (*b == '='))
          {
             _handle_esc_csi_kitty_kbd(ty, &b);
          }
        else
          {
             ERR("unhandled 'u' CSI escape code");
             ty->decoding_error = EINA_TRUE;
          }
        break;
      case 'v':
        if (*(cc-1) == '$')
          _handle_esc_csi_deccra(ty, &b);
        else
          {
             ERR("unhandled 'v' CSI escape code");
             ty->decoding_error = EINA_TRUE;
          }
        break;
      case 'x':
        if (*(cc-1) == '$')
          _handle_esc_csi_decfra(ty, &b);
        else if (*(cc-1) == '*')
          _handle_esc_csi_decsace(ty, &b);
        else
          {
             ERR("unhandled 'x' CSI escape code");
             ty->decoding_error = EINA_TRUE;
          }
        break;
      case 'z':
        if (*(cc-1) == '$')
          _handle_esc_csi_decera(ty, &b);
        else
          {
             ERR("unhandled 'z' CSI escape code");
             ty->decoding_error = EINA_TRUE;
          }
        break;
      case '}':
        if (*(cc-1) == '\'')
          _handle_esc_csi_decic(ty, &b);
        else
          {
             ERR("unhandled '}' CSI escape code");
             ty->decoding_error = EINA_TRUE;
          }
        break;
      case '~':
        if (*(cc-1) == '\'')
          _handle_esc_csi_decdc(ty, &b);
        else
          {
             ERR("unhandled '~' CSI escape code");
             ty->decoding_error = EINA_TRUE;
          }
        break;
      default:
        ERR("unhandled '0x%x' CSI escape code", (int)*cc);
        goto unhandled;
     }
   cc++;
   return cc - c;
unhandled:
#if !defined(BINARY_TYFUZZ) && !defined(BINARY_TYTEST)
   if (eina_log_domain_level_check(_termpty_log_dom, EINA_LOG_LEVEL_WARN))
     {
        int i;
        Eina_Strbuf *bf = eina_strbuf_new();

        for (i = 0; c + i <= cc && i < 100; i++)
          {
             if ((c[i] < ' ') || (c[i] >= 0x7f))
               eina_strbuf_append_printf(bf, "\033[35m%08x\033[0m",
                                         (unsigned int) c[i]);
             else
               eina_strbuf_append_char(bf, c[i]);
          }
        WRN("unhandled CSI '%s': %s", termptyesc_safechar(*cc), eina_strbuf_string_get(bf));
        eina_strbuf_free(bf);
     }
#endif
   ty->decoding_error = EINA_TRUE;
   cc++;
   return cc - c;
}

static int
_osc_arg_get(Termpty *ty, Eina_Unicode **ptr)
{
   Eina_Unicode *b = *ptr;
   int sum = 0;

   if ((b == NULL) || (*b == '\0'))
     {
        *ptr = NULL;
        sum = -ESC_ARG_NO_VALUE;
        goto error;
     }

   while (*b >= '0' && *b <= '9')
     {
        sum *= 10;
        sum += *b - '0';
        b++;
        if (sum >= 65536)
          {
             sum = -ESC_ARG_ERROR;
             goto error;
          }
     }
   if (*b == ';')
     b++;
   else if (*b != '\0')
     {
        sum = -ESC_ARG_ERROR;
        goto error;
     }
   *ptr = b;

   return sum;

error:
   ERR("Invalid OSC argument");
   ty->decoding_error = EINA_TRUE;
   return sum;
}

#if defined(BINARY_TYTEST)
/* 'X' stands for the uninitialised stack past the NUL */
static int
_osc_arg_get_check(Termpty *ty, const char *input,
                   int expected_arg, int expected_offset)
{
   Eina_Unicode buf[4096], *p = buf;
   int i;

   for (i = 0; i < (int)(sizeof(buf) / sizeof(buf[0])); i++)
     buf[i] = 'X';
   for (i = 0; input[i]; i++)
     buf[i] = input[i];
   buf[i] = '\0';

   if (_osc_arg_get(ty, &p) != expected_arg)
     return 0;
   if (expected_offset < 0)
     return p == NULL;
   return p == buf + expected_offset;
}

int
tytest_osc_arg_get(void)
{
   Termpty ty;

   memset(&ty, 0, sizeof(ty));

   assert(_osc_arg_get_check(&ty, "0", 0, 1));
   assert(_osc_arg_get_check(&ty, "4", 4, 1));
   assert(_osc_arg_get_check(&ty, "104", 104, 3));
   assert(_osc_arg_get_check(&ty, "2;title", 2, 2));
   assert(_osc_arg_get_check(&ty, "4;", 4, 2));
   assert(_osc_arg_get_check(&ty, "", -ESC_ARG_NO_VALUE, -1));
   /* an invalid argument leaves *ptr alone */
   assert(_osc_arg_get_check(&ty, "12x", -ESC_ARG_ERROR, 0));
   assert(_osc_arg_get_check(&ty, "70000", -ESC_ARG_ERROR, 0));

     {
        Eina_Unicode *p = NULL;

        assert(_osc_arg_get(&ty, &p) == -ESC_ARG_NO_VALUE);
        assert(p == NULL);
     }

   return 0;
}
#endif

static int
_eina_unicode_to_hex(Eina_Unicode u)
{
   if (u >= '0' && u <= '9')
     return u - '0';
   if (u >= 'a' && u <= 'f')
     return 10 + u - 'a';
   if (u >= 'A' && u <= 'F')
     return 10 + u - 'A';
   return -1;
}

/* reads n hex digits, most significant first, or -1 if any of them is
 * not a hex digit */
static int
_xterm_hex_digits(Eina_Unicode *p, int n)
{
   int v = 0;
   int i;

   for (i = 0; i < n; i++)
     {
        int d;

        d = _eina_unicode_to_hex(p[i]);
        if (d < 0)
          return -1;
        v = v * 16 + d;
     }
   return v;
}

static int
_xterm_parse_color_sharp(Eina_Unicode *p,
                   unsigned char *r, unsigned char *g, unsigned char *b,
                   int len)
{
   int i;

   switch (len)
     {
      case 3*4:
         /* #rrrrggggbbbb: the top byte of each channel */
         i = _xterm_hex_digits(p, 2);
         if (i < 0) return -1;
         *r = i;
         if (_xterm_hex_digits(p + 2, 2) < 0) return -1;
         i = _xterm_hex_digits(p + 4, 2);
         if (i < 0) return -1;
         *g = i;
         if (_xterm_hex_digits(p + 6, 2) < 0) return -1;
         i = _xterm_hex_digits(p + 8, 2);
         if (i < 0) return -1;
         *b = i;
         if (_xterm_hex_digits(p + 10, 2) < 0) return -1;
         break;
      case 3*3:
         /* #rrrgggbbb: XParseColor takes the most significant bits, so
          * the third digit of each channel is checked but dropped */
         i = _xterm_hex_digits(p, 2);
         if (i < 0) return -1;
         *r = i;
         if (_xterm_hex_digits(p + 2, 1) < 0) return -1;
         i = _xterm_hex_digits(p + 3, 2);
         if (i < 0) return -1;
         *g = i;
         if (_xterm_hex_digits(p + 5, 1) < 0) return -1;
         i = _xterm_hex_digits(p + 6, 2);
         if (i < 0) return -1;
         *b = i;
         if (_xterm_hex_digits(p + 8, 1) < 0) return -1;
         break;
      case 3*2:
         i = _xterm_hex_digits(p, 2);
         if (i < 0) return -1;
         *r = i;
         i = _xterm_hex_digits(p + 2, 2);
         if (i < 0) return -1;
         *g = i;
         i = _xterm_hex_digits(p + 4, 2);
         if (i < 0) return -1;
         *b = i;
         break;
      case 3*1:
         /* #rgb: the nibbles are the most significant bits of the channel */
         i = _eina_unicode_to_hex(p[0]);
         if (i < 0) return -1;
         *r = i << 4;
         i = _eina_unicode_to_hex(p[1]);
         if (i < 0) return -1;
         *g = i << 4;
         i = _eina_unicode_to_hex(p[2]);
         if (i < 0) return -1;
         *b = i << 4;
         break;
      default:
         return -1;
     }
   return 0;
}

/* isnan() in musl generates  ' runtime error: negation of 1 cannot be
 * represented in type 'unsigned long long'
 * under ubsan
 */
#if defined(__clang__) && !defined(__GLIBC__)
__attribute__((no_sanitize("unsigned-integer-overflow")))
#endif
/* returns len read or -1 in case of error */
static int
_xterm_parse_intensity(Eina_Unicode *p, unsigned char *c, int len)
{
   int l = 0;
   char buf[64];
   char *endptr_double;
   double d;

   while (l < 63 && len && p[0] && p[0] != '/' && p[0] != '\007' && p[0] < 128)
     {
        buf[l++] = p[0];
        len--;
        p++;
     }
   if (l == 0)
     return -1;
   buf[l] = '\0';

   d = eina_convert_strtod_c(buf, &endptr_double);
   if (endptr_double == buf || d < 0 || d > 1.0 || isnan(d))
       return -1;

   d *= 255.0;
   if (d > 255.0)
     *c = 255;
   else
     *c = round(d);
   return endptr_double - buf;
}

static int
_xterm_parse_color_rgbi(Eina_Unicode *p,
                        unsigned char *r,
                        unsigned char *g,
                        unsigned char *b,
                        int len)
{
   int l;

   /* parse r */
   l = _xterm_parse_intensity(p, r, len);
   if (l <= 0)
     return -1;
   p += l;
   if (p[0] != '/')
     return -1;
   p++;
   /* parse g */
   l = _xterm_parse_intensity(p, g, len);
   if (l <= 0)
     return -1;
   p += l;
   if (p[0] != '/')
     return -1;
   p++;
   /* parse b */
   l = _xterm_parse_intensity(p, b, len);
   if (l <= 0)
     return -1;

   return 0;
}

/* returns len read or -1 in case of error */
static int
_xterm_parse_hex(Eina_Unicode *p, unsigned char *c, int len)
{
   int l = 0;
   int v = 0;
   int i;

   i = _eina_unicode_to_hex(p[0]);
   if (i < 0) return -1;
   p++;
   l++;
   len--;
   if (len <= 0)
     goto end;
   v = i;

   i = _eina_unicode_to_hex(p[0]);
   if (i < 0) goto end;
   p++;
   l++;
   len--;
   if (len <= 0)
     goto end;
   v = v * 16 + i;

   i = _eina_unicode_to_hex(p[0]);
   if (i < 0) goto end;
   p++;
   l++;
   len--;
   if (len <= 0)
     goto end;

   i = _eina_unicode_to_hex(p[0]);
   if (i < 0) goto end;
   p++;
   l++;
   len--;
   if (len <= 0)
     goto end;

end:
   /* rgb: scales the value by digit count, as XParseColor does */
   if (l == 1)
     v = v * 255 / 15;
   *c = v;
   return l;
}

static int
_xterm_parse_color_rgb(Eina_Unicode *p,
                       unsigned char *r, unsigned char *g, unsigned char *b,
                       int len)
{
   int l;

   /* parse r */
   l = _xterm_parse_hex(p, r, len);
   if (l <= 0)
     return -1;
   p += l;
   if (p[0] != '/')
     return -1;
   p++;
   /* parse g */
   l = _xterm_parse_hex(p, g, len);
   if (l <= 0)
     return -1;
   p += l;
   if (p[0] != '/')
     return -1;
   p++;
   /* parse b */
   l = _xterm_parse_hex(p, b, len);
   if (l <= 0)
     return -1;

   return 0;
}


/* kitty accepts a "default" value as a reset of the dynamic colour
 * (window.py, change(): to_color() fails, delattr() restores the
 * configured one); opentui sends it before OSC 112 */
static Eina_Bool
_xterm_color_is_default(const Eina_Unicode *p)
{
   static const char def[] = "default";
   int i;

   for (i = 0; def[i]; i++)
     if (p[i] != def[i])
       return EINA_FALSE;
   return !p[i];
}

static int
_xterm_parse_color(Termpty *ty, Eina_Unicode **ptr,
                   unsigned char *r, unsigned char *g, unsigned char *b,
                   int len)
{
   Eina_Unicode *p = *ptr;

   if (*p == '#')
     {
        p++;
        len--;
        if (_xterm_parse_color_sharp(p, r, g, b, len))
          goto err;
     }
   else if (len > 5 && p[0] == 'r' && p[1] == 'g' && p[2] == 'b')
     {
        if (p[3] == 'i' && p[4] == ':')
          {
             if (_xterm_parse_color_rgbi(p+5, r, g, b, len-5))
               goto err;
          }
        else if (p[3] == ':')
          {
             if (_xterm_parse_color_rgb(p+4, r, g, b, len-4))
               goto err;
          }
        else
          goto err;
     }
   else
     {
        char name[32];
        const struct color_name *e;
        int i;

        if (len <= 0 || len >= (int)sizeof(name))
          goto err;
        for (i = 0; i < len; i++)
          {
             if (p[i] > 0x7f)
               goto err;
             name[i] = p[i];
          }
        name[i] = '\0';
        e = color_name_lookup(name, len);
        if (!e)
          goto err;
        *r = e->r;
        *g = e->g;
        *b = e->b;
     }

   return 0;

err:
   WRN("invalid xterm color");
   ty->decoding_error = EINA_TRUE;
   return -1;
}

#if defined(BINARY_TYTEST)
static int
_xterm_parse_color_check(Termpty *ty, const char *input,
                         int expected, int r, int g, int b)
{
   Eina_Unicode buf[4096], *p = buf;
   unsigned char rr = 0, gg = 0, bb = 0;
   int i, ret;

   for (i = 0; input[i]; i++)
     buf[i] = input[i];
   buf[i] = '\0';

   ret = _xterm_parse_color(ty, &p, &rr, &gg, &bb, i);
   if (ret != expected)
     return 0;
   if (ret != 0)
     return 1;
   return (rr == r) && (gg == g) && (bb == b);
}

int
tytest_osc_color_name(void)
{
   Termpty ty;

   memset(&ty, 0, sizeof(ty));

   /* X11 names, case-insensitive, spaces allowed */
   assert(_xterm_parse_color_check(&ty, "red", 0, 255, 0, 0));
   assert(_xterm_parse_color_check(&ty, "RED", 0, 255, 0, 0));
   assert(_xterm_parse_color_check(&ty, "navy blue", 0, 0, 0, 128));
   assert(_xterm_parse_color_check(&ty, "NavyBlue", 0, 0, 0, 128));
   assert(_xterm_parse_color_check(&ty, "gray42", 0, 107, 107, 107));
   /* the other forms still parse */
   assert(_xterm_parse_color_check(&ty, "#ff0000", 0, 255, 0, 0));
   assert(_xterm_parse_color_check(&ty, "rgb:ff/00/00", 0, 255, 0, 0));
   assert(_xterm_parse_color_check(&ty, "rgbi:1.0/0/0", 0, 255, 0, 0));
   /* not colour names */
   assert(_xterm_parse_color_check(&ty, "default", -1, 0, 0, 0));
   assert(_xterm_parse_color_check(&ty, "notacolor", -1, 0, 0, 0));
   assert(_xterm_parse_color_check(&ty, "reDd", -1, 0, 0, 0));
   assert(ty.decoding_error == EINA_TRUE);

   return 0;
}

int
tytest_xterm_parse_color(void)
{
   Termpty ty;
   char buf[32];
   unsigned int i;

   memset(&ty, 0, sizeof(ty));

   /* every form XParseColor accepts, with the exact spec length */
   assert(_xterm_parse_color_check(&ty, "#f00", 0, 0xf0, 0x00, 0x00));
   assert(_xterm_parse_color_check(&ty, "#ff0000", 0, 255, 0, 0));
   assert(_xterm_parse_color_check(&ty, "#123456789", 0, 0x12, 0x45, 0x78));
   assert(_xterm_parse_color_check(&ty, "#123456789abc", 0, 0x12, 0x56, 0x9a));

   /* every digit position of every form must be a valid hex digit */
   for (i = 1; i < strlen("#123456789abc"); i++)
     {
        strcpy(buf, "#123456789abc");
        buf[i] = 'g';
        assert(_xterm_parse_color_check(&ty, buf, -1, 0, 0, 0));
     }
   for (i = 1; i < strlen("#123456789"); i++)
     {
        strcpy(buf, "#123456789");
        buf[i] = 'g';
        assert(_xterm_parse_color_check(&ty, buf, -1, 0, 0, 0));
     }
   for (i = 1; i < strlen("#123456"); i++)
     {
        strcpy(buf, "#123456");
        buf[i] = 'g';
        assert(_xterm_parse_color_check(&ty, buf, -1, 0, 0, 0));
     }
   for (i = 1; i < strlen("#123"); i++)
     {
        strcpy(buf, "#123");
        buf[i] = 'g';
        assert(_xterm_parse_color_check(&ty, buf, -1, 0, 0, 0));
     }

   /* wrong lengths */
   assert(_xterm_parse_color_check(&ty, "#", -1, 0, 0, 0));
   assert(_xterm_parse_color_check(&ty, "#ff", -1, 0, 0, 0));
   assert(_xterm_parse_color_check(&ty, "#ffff", -1, 0, 0, 0));
   assert(_xterm_parse_color_check(&ty, "#ffffff0", -1, 0, 0, 0));

   /* rgb: forms, scaled by digit count */
   assert(_xterm_parse_color_check(&ty, "rgb:f/0/8", 0, 255, 0, 136));
   assert(_xterm_parse_color_check(&ty, "rgb:12/34/56", 0, 0x12, 0x34, 0x56));
   assert(_xterm_parse_color_check(&ty, "rgb:123/456/789", 0, 0x12, 0x45, 0x78));
   assert(_xterm_parse_color_check(&ty, "rgb:1234/5678/9abc", 0, 0x12, 0x56, 0x9a));
   /* a missing or empty component, and too many digits */
   assert(_xterm_parse_color_check(&ty, "rgb:1/2", -1, 0, 0, 0));
   assert(_xterm_parse_color_check(&ty, "rgb:1//2", -1, 0, 0, 0));
   assert(_xterm_parse_color_check(&ty, "rgb:/1/2", -1, 0, 0, 0));
   assert(_xterm_parse_color_check(&ty, "rgb:12345/0/0", -1, 0, 0, 0));

   /* rgbi: floats, out of range rejected */
   assert(_xterm_parse_color_check(&ty, "rgbi:1/0.5/0", 0, 255, 128, 0));
   assert(_xterm_parse_color_check(&ty, "rgbi:1.5/0/0", -1, 0, 0, 0));
   assert(_xterm_parse_color_check(&ty, "rgbi:-1/0/0", -1, 0, 0, 0));

   return 0;
}
#endif

static void
_handle_hyperlink(Termpty *ty,
                  char *s,
                  int len)
{
    const char *url = NULL;
    const char *key = NULL;
    Term_Link *hl = NULL;
    uint16_t old_id;

    if (!s || len <= 0)
      {
         ERR("invalid hyperlink escape code (len:%d s:%p)",
             len, s);
         ty->decoding_error = EINA_TRUE;
         return;
      }

    if (len == 1 && *s == ';')
      {
         /* Closing escape code */
         if (ty->termstate.att.link_id)
           {
              old_id = ty->termstate.att.link_id;
              ty->termstate.att.link_id = 0;
              term_link_free_if_unused(ty, old_id);
           }
         goto end;
      }

    if (*s != ';')
      {
         /* Parse parameters */
         char *end;

         /* /!\ we expect ';' and ':' to be escaped in params */
         end = memchr(s+1, ';', len);
         if (!end)
           {
              ERR("invalid hyperlink escape code: missing ';'"
                  " (len:%d s:%.*s)", len, len, s);
              ty->decoding_error = EINA_TRUE;
              goto end;
           }
         *end = '\0';
         do
           {
              char *end_param;

              end_param = strchrnul(s, ':');

              if (len > 3 && strncmp(s, "id=", 3) == 0)
                {
                   eina_stringshare_del(key);

                   s += 3;
                   len -= 3;
                   key = eina_stringshare_add_length(s, end_param - s);
                }
              len -= end_param - s;
              s = end_param;
              if (*end_param)
                {
                   s++;
                   len--;
                }
           }
         while (s < end);
         *end = ';';
      }
    s++;
    len--;

    url = eina_stringshare_add_length(s, len);
    if (!url)
      goto end;

    hl = term_link_new(ty);
    if (!hl)
      goto end;
    hl->key = key;
    hl->url = url;
    key = NULL;
    url = NULL;

    old_id = ty->termstate.att.link_id;
    ty->termstate.att.link_id = hl - ty->hl.links;
    hl = NULL;
    term_link_free_if_unused(ty, old_id);

end:
    term_link_free(ty, hl);
    eina_stringshare_del(url);
    eina_stringshare_del(key);
}

static void
_handle_xterm_50_command(Termpty *ty,
                         char *s,
                         int len)
{
  int pattern_len = strlen(":size=");
  while (len > pattern_len)
    {
       if (strncmp(s, ":size=", pattern_len) == 0)
         {
            char *endptr = NULL;
            int size;

            s += pattern_len;
            len -= pattern_len;
            errno = 0;
            size = strtol(s, &endptr, 10);
            if (endptr != s && errno == 0)
               termio_font_size_set(ty->obj, size);
         }
       len--;
       s++;
    }
}

static void
_handle_xterm_777_command(Termpty *ty,
                          char *s, int _len EINA_UNUSED)
{
   char *cmd_end = NULL,
        *title = NULL,
        *title_end = NULL,
        *message = NULL;

   if (strncmp(s, "notify;", strlen("notify;")))
     {
        WRN("unrecognized xterm 777 command %s", s);
        ty->decoding_error = EINA_TRUE;
        return;
     }

   cmd_end = s + strlen("notify");
   if (*cmd_end != ';')
     return;
   *cmd_end = '\0';
   title = cmd_end + 1;
   title_end = strchr(title, ';');
   if (!title_end)
     {
        *cmd_end = ';';
        return;
     }
   *title_end = '\0';
   message = title_end + 1;

   termpty_notify_show(ty, title, message,
                        ELM_SYS_NOTIFY_URGENCY_NORMAL, -1, -1);
   *cmd_end = ';';
   *title_end = ';';
}

/* the reply echoes the request's terminator, as xterm does: BEL in,
 * BEL out, ST in, ST out (ctlseqs.txt, "Terminator") */
static void
_write_xterm_color_response(Termpty *ty, const char *prefix,
                            int r, int g, int b, Eina_Bool bel)
{
   char buf[64];
   int l = snprintf(buf, sizeof(buf),
                    "\033]%s;rgb:%.2x%.2x/%.2x%.2x/%.2x%.2x%s",
                    prefix, r, r, g, g, b, b,
                    bel ? "\007" : "\033\\");
   termpty_write(ty, buf, l);
}

static void
_handle_xterm_10_command(Termpty *ty, Eina_Unicode *p, int len, Eina_Bool bel)
{
   if (!p || !*p)
     goto err;
   if (_xterm_color_is_default(p))
     {
        termio_reset_fg_color(ty->obj);
        return;
     }
   if (*p == '?')
     {
        int r, g, b;

        termio_fg_color_get(ty->obj, &r, &g, &b);
        _write_xterm_color_response(ty, "10", r, g, b, bel);
     }
   else
     {
        unsigned char r, g, b;
        if (_xterm_parse_color(ty, &p, &r, &g, &b, len) < 0)
          goto err;
        termio_fg_color_set(ty->obj, r, g, b);
     }
   return;
err:
   ty->decoding_error = EINA_TRUE;
}

static void
_handle_xterm_set_color_class(Termpty *ty, Eina_Unicode *p, int len,
                              Evas_Object *obj,
                              const char *color_class,
                              uint8_t number,
                              void (*reset)(Evas_Object *termio),
                              Eina_Bool bel)
{
   if (!p || !*p)
     goto err;
   if (_xterm_color_is_default(p))
     {
        reset(ty->obj);
        return;
     }
#if !defined(BINARY_TYFUZZ) && !defined(BINARY_TYTEST)
   if (!obj)
     goto err;
#endif

   if (*p == '?')
     {
        int r = 0, g = 0, b = 0;
        char pfx[8];

        if (edje_object_color_class_get(obj, color_class, &r, &g, &b, NULL,
                                        NULL, NULL, NULL, NULL,
                                        NULL, NULL, NULL, NULL) != EINA_TRUE)
          {
             ERR("error getting color class '%s' on obj %p", color_class, obj);
          }
        snprintf(pfx, sizeof(pfx), "%u", (unsigned int)number);
        _write_xterm_color_response(ty, pfx, r, g, b, bel);
     }
   else
     {
        unsigned char r, g, b;
        if (_xterm_parse_color(ty, &p, &r, &g, &b, len) < 0)
          goto err;
        if (edje_object_color_class_set(obj, color_class,
                                        r, g, b, 0xff,
                                        r, g, b, 0xff,
                                        r, g, b, 0xff) != EINA_TRUE)
          {
             ERR("error setting color class '%s' on obj %p", color_class, obj);
          }
     }

   return;
err:
   ty->decoding_error = EINA_TRUE;
}

static Eina_Bool
_osc52_selection_type_get(Eina_Unicode c, Elm_Sel_Type *type)
{
   switch (c)
     {
      case 'c':
         *type = ELM_SEL_TYPE_CLIPBOARD;
         return EINA_TRUE;
      case 'p':
         EINA_FALLTHROUGH;
      case 's':
         *type = ELM_SEL_TYPE_PRIMARY;
         return EINA_TRUE;
      default:
         return EINA_FALSE;
     }
}

static void
_osc52_reply(Termpty *ty, char letter, const char *data, size_t len)
{
   char head[8];
   int n;

   n = snprintf(head, sizeof(head), "\033]52;%c;", letter);
   termpty_write(ty, head, n);
   if (len > 0)
     {
        Eina_Binbuf *bb;
        Eina_Strbuf *sb = NULL;

        bb = eina_binbuf_manage_new((const unsigned char *)data, len,
                                    EINA_TRUE);
        if (bb)
          sb = emile_base64_encode(bb);
        if (sb)
          termpty_write(ty, eina_strbuf_string_get(sb),
                        eina_strbuf_length_get(sb));
        eina_strbuf_free(sb);
        eina_binbuf_free(bb);
     }
   TERMPTY_WRITE_STR("\033\\");
}

/* len counts the selection's terminating NUL */
static void
_osc52_report(Termpty *ty, char letter, const Elm_Selection_Data *ev)
{
   if (ev && ev->data && ev->len > 1)
     _osc52_reply(ty, letter, ev->data, ev->len - 1);
   else
     _osc52_reply(ty, letter, NULL, 0);
}

/* one callback per letter, so the reply names it without any state */
static Eina_Bool
_osc52_report_clipboard_cb(void *data, Evas_Object *obj EINA_UNUSED,
                           Elm_Selection_Data *ev)
{
   _osc52_report(data, 'c', ev);
   return EINA_TRUE;
}

static Eina_Bool
_osc52_report_primary_cb(void *data, Evas_Object *obj EINA_UNUSED,
                         Elm_Selection_Data *ev)
{
   _osc52_report(data, 'p', ev);
   return EINA_TRUE;
}

static Eina_Bool
_osc52_report_select_cb(void *data, Evas_Object *obj EINA_UNUSED,
                        Elm_Selection_Data *ev)
{
   _osc52_report(data, 's', ev);
   return EINA_TRUE;
}

static Elm_Drop_Cb
_osc52_report_cb_for(Eina_Unicode letter)
{
   switch (letter)
     {
      case 'c':
         return _osc52_report_clipboard_cb;
      case 's':
         return _osc52_report_select_cb;
      default:
         return _osc52_report_primary_cb;
     }
}

/* the distinct letters of [sel, sel_end) that name a selection, in order */
static void
_osc52_letters_get(const Eina_Unicode *sel, const Eina_Unicode *sel_end,
                   char letters[4])
{
   const Eina_Unicode *c;
   Elm_Sel_Type type;
   int n = 0;

   for (c = sel; c < sel_end; c++)
     {
        if (!_osc52_selection_type_get(*c, &type))
          continue;
        if (memchr(letters, *c, n))
          continue;
        letters[n++] = *c;
     }
   letters[n] = '\0';
}

/* the letters of the "Pc;" at p, and where its data starts, or NULL */
static const Eina_Unicode *
_osc52_selector_parse(const Eina_Unicode *p, const Eina_Unicode *end,
                      char letters[4])
{
   static const Eina_Unicode default_sel = 'c';
   const Eina_Unicode *c;

   for (c = p; c < end && *c && *c != ';'; c++)
     ;
   if (c == end || *c != ';')
     return NULL;
   if (c == p)
     _osc52_letters_get(&default_sel, &default_sel + 1, letters);
   else
     _osc52_letters_get(p, c, letters);
   return c + 1;
}

/* EFL never calls back on an empty selection: check before asking */
static void
_handle_osc_selection_query(Termpty *ty, const char *letters)
{
   const char *l;
   Elm_Sel_Type type;

   for (l = letters; *l; l++)
     {
        if (_osc52_selection_type_get(*l, &type) &&
            termio_selection_buffer_exists(ty->obj, type))
          {
             termio_selection_buffer_get_cb(ty->obj, type,
                                            ELM_SEL_FORMAT_TEXT,
                                            _osc52_report_cb_for(*l), ty);
             return;
          }
     }
   _osc52_reply(ty, letters[0], NULL, 0);
}

void
termpty_selection_read_answer(Termpty *ty,
                              Termpty_Selection_Read_Answer answer)
{
   char letters[4];

   if (!ty->selection_read.letters[0])
     return;
   memcpy(letters, ty->selection_read.letters, sizeof(letters));
   ty->selection_read.letters[0] = '\0';
   switch (answer)
     {
      case TERMPTY_SELECTION_READ_ALLOW_UNTIL_CLOSED:
         ty->selection_read.allowed = 1;
         EINA_FALLTHROUGH;
      case TERMPTY_SELECTION_READ_ALLOW:
         _handle_osc_selection_query(ty, letters);
         break;
      default:
         _osc52_reply(ty, letters[0], NULL, 0);
         break;
     }
}

/* text is NULL for invalid data, which clears the selections, as in xterm */
static void
_osc52_selection_set(Termpty *ty, const char *letters, const char *text)
{
   const char *l;
   unsigned int done = 0;
   Elm_Sel_Type type;

   if (!ty->config->selection_escapes_write)
     {
        DBG("OSC 52: changing selections is disabled");
        return;
     }
   for (l = letters; *l; l++)
     {
        if (!_osc52_selection_type_get(*l, &type))
          continue;
        if (done & (1u << type))
          continue;
        done |= 1u << type;
        termio_set_selection_text(ty->obj, type, text ? text : "");
     }
}

static void
_handle_osc_selection(Termpty *ty, Eina_Unicode *p)
{
   const Eina_Unicode *c;
   char letters[4];

   if (!p || !*p)
     goto err;
   c = _osc52_selector_parse(p, p + eina_unicode_strlen(p), letters);
   if (!c)
     goto err;
   if (!letters[0])
     {
        WRN("OSC 52: no supported selection");
        return;
     }
   if (*c == '?')
     {
        switch (ty->config->selection_escapes_read)
          {
           case SELECTION_READ_ALWAYS:
              _handle_osc_selection_query(ty, letters);
              return;
           case SELECTION_READ_ASK:
              if (ty->selection_read.allowed)
                {
                   _handle_osc_selection_query(ty, letters);
                   return;
                }
              /* one question at a time, as kitty */
              if (!ty->selection_read.letters[0] &&
                  termio_selection_read_ask(ty->obj))
                {
                   memcpy(ty->selection_read.letters, letters,
                          sizeof(letters));
                   return;
                }
              break;
           default:
              break;
          }
        /* refused, the same as an empty selection */
        _osc52_reply(ty, letters[0], NULL, 0);
     }
   else
     {
        char *text = ty_eina_unicode_base64_decode((Eina_Unicode *)c);

        _osc52_selection_set(ty, letters, text);
        free(text);
     }
   return;
err:
   ty->decoding_error = EINA_TRUE;
}

/* Only an empty host, "localhost" or our own name names a directory we can
 * actually reach. */
static Eina_Bool
_osc_7_host_is_local(const char *host, size_t len)
{
   static char hostname[256];
   static Eina_Bool hostname_known = EINA_FALSE;

   if (len == 0)
     return EINA_TRUE;
   if ((len == 9) && (strncasecmp(host, "localhost", 9) == 0))
     return EINA_TRUE;

   if (!hostname_known)
     {
        if (gethostname(hostname, sizeof(hostname)) != 0)
          hostname[0] = '\0';
        hostname[sizeof(hostname) - 1] = '\0';
        hostname_known = EINA_TRUE;
     }
   return (hostname[0] != '\0') && (strlen(hostname) == len) &&
          (strncasecmp(host, hostname, len) == 0);
}

/* OSC 7 ; file://<host>/<percent-encoded path> ST
 *
 * Validated here, at the only ingress, because the consumers are spread out
 * and the next one written will not necessarily be careful.
 */
static void
_handle_osc_7_cwd(Termpty *ty, char *uri)
{
   char *path;
   size_t len, i;

   if (strncmp(uri, "file://", 7) != 0)
     {
        WRN("OSC 7: not a file:// URI");
        goto err;
     }
   uri += 7;
   path = strchr(uri, '/');
   if (!path)
     {
        WRN("OSC 7: URI has no path");
        goto err;
     }

   /* A remote shell announcing its own host is behaving correctly. We simply
    * have nothing to do with its paths, so drop it without an error. */
   if (!_osc_7_host_is_local(uri, path - uri))
     return;

   uri_percent_decode_inplace(path);
   len = strlen(path);
   if (len >= PATH_MAX)
     {
        WRN("OSC 7: path too long (%zu bytes)", len);
        goto err;
     }
   for (i = 0; i < len; i++)
     {
        if (((unsigned char)path[i] < 0x20) || (path[i] == 0x7f))
          {
             WRN("OSC 7: control character in path");
             goto err;
          }
     }

   eina_stringshare_replace(&ty->prop.cwd, path);
   return;

err:
   ty->decoding_error = EINA_TRUE;
}

static void
_osc52_long_drop(Termpty *ty)
{
   free(ty->osc52_long.data);
   ty->osc52_long.data = NULL;
   ty->osc52_long.len = 0;
   ty->osc52_long.size = 0;
}

static void
_osc52_long_append(Termpty *ty, const Eina_Unicode *c, const Eina_Unicode *ce)
{
   size_t len = ty->osc52_long.len + (ce - c);

   if (!ty->osc52_long.data)
     return;
   if (len > TERMPTY_OSC52_LONG_MAX)
     {
        WRN("OSC 52 longer than %d bytes, discarding it",
            TERMPTY_OSC52_LONG_MAX);
        _osc52_long_drop(ty);
        return;
     }
   if (len >= ty->osc52_long.size)
     {
        size_t size = MAX(ty->osc52_long.size * 2, len + 1);
        char *data = realloc(ty->osc52_long.data, size);

        if (!data)
          {
             ERR("memerr: %s", strerror(errno));
             _osc52_long_drop(ty);
             return;
          }
        ty->osc52_long.data = data;
        ty->osc52_long.size = size;
     }
   for (; c < ce; c++)
     /* anything but ASCII is invalid base64: keep it invalid */
     ty->osc52_long.data[ty->osc52_long.len++] =
        ((*c > 0) && (*c < 0x80)) ? (char)*c : '!';
}

/* keep the data of an OSC 52 set too long for the OSC buffer */
static void
_osc52_long_start(Termpty *ty, const Eina_Unicode *buf, const Eina_Unicode *be)
{
   const Eina_Unicode *data;

   if (!ty->config->selection_escapes_write)
     return;
   if ((buf[0] != '5') || (buf[1] != '2') || (buf[2] != ';'))
     return;
   data = _osc52_selector_parse(buf + 3, be, ty->osc52_long.letters);
   if (!data || !ty->osc52_long.letters[0])
     return;
   ty->osc52_long.size = 2 * (be - buf);
   ty->osc52_long.data = malloc(ty->osc52_long.size);
   if (!ty->osc52_long.data)
     return;
   _osc52_long_append(ty, data, be);
}

static void
_osc52_long_end(Termpty *ty)
{
   Eina_Strbuf *sb;
   Eina_Binbuf *bb = NULL;
   char *text = NULL;

   if (!ty->osc52_long.data)
     return;
   ty->osc52_long.data[ty->osc52_long.len] = '\0';
   sb = eina_strbuf_manage_new_length(ty->osc52_long.data,
                                      ty->osc52_long.len);
   if (sb)
     {
        ty->osc52_long.data = NULL;
        bb = emile_base64_decode(sb);
        eina_strbuf_free(sb);
     }
   _osc52_long_drop(ty);
   if (bb)
     {
        text = (char *)eina_binbuf_string_steal(bb);
        eina_binbuf_free(bb);
     }
   _osc52_selection_set(ty, ty->osc52_long.letters, text);
   free(text);
}

/* Consume the rest of an OSC too long for its buffer, across reads */
static int
_handle_osc_skip(Termpty *ty, const Eina_Unicode *c, const Eina_Unicode *ce)
{
   const Eina_Unicode *cc;

   for (cc = c; cc < ce; cc++)
     {
        if ((ty->osc_skip_esc) && (*cc == '\\'))
          goto found;
        ty->osc_skip_esc = (*cc == ESC);
        if ((*cc == ST) || (*cc == BEL))
          goto found;
        if ((*cc == CAN) || (*cc == SUB))
          {
             _osc52_long_drop(ty);
             goto found;
          }
     }
   _osc52_long_append(ty, c, cc);
   return cc - c;
found:
   if (*cc != '\\')
     _osc52_long_append(ty, c, cc);
   else if (cc > c)
     _osc52_long_append(ty, c, cc - 1);
   else if (ty->osc52_long.data)
     /* the ESC of ESC \ ended the previous read, and was kept */
     ty->osc52_long.len--;
   ty->osc_skip = 0;
   ty->osc_skip_esc = 0;
   _osc52_long_end(ty);
   return cc + 1 - c;
}

/* OSC 4: entries are "idx;spec"; a bad one stops the parsing, as in xterm */
static void
_handle_osc_palette_set(Termpty *ty, Eina_Unicode *p, Eina_Bool bel)
{
   if (!p || !*p)
     goto err;

   while (*p)
     {
        Eina_Unicode *spec;
        int idx, spec_len;

        idx = _osc_arg_get(ty, &p);
        if (idx < 0)
          return;
        if (idx > 255)
          break;
        spec = p;
        while (*p && (*p != ';'))
          p++;
        spec_len = p - spec;

        if ((spec_len == 1) && (*spec == '?'))
          {
             int r, g, b;
             char pfx[16];

             if (!termio_palette_color_get(ty->obj, idx, &r, &g, &b))
               break;
             snprintf(pfx, sizeof(pfx), "4;%d", idx);
             _write_xterm_color_response(ty, pfx, r, g, b, bel);
          }
        else
          {
             unsigned char cr, cg, cb;

             /* stop on a bad spec; earlier pairs stay applied, as in xterm */
             if (_xterm_parse_color(ty, &spec, &cr, &cg, &cb, spec_len) < 0)
               break;
             termio_palette_color_set(ty->obj, idx, cr, cg, cb);
          }

        if (!*p)
          break;
        p++;
     }
   return;

err:
   ty->decoding_error = EINA_TRUE;
}

/* OSC 104: no parameter resets them all; a non-number stops, as in xterm */
static void
_handle_osc_palette_reset(Termpty *ty, Eina_Unicode *p)
{
   if (!p || !*p)
     {
        termio_palette_reset(ty->obj);
        return;
     }

   while (*p)
     {
        int idx;

        /* _osc_arg_get consumes the ';' separating two indices */
        idx = _osc_arg_get(ty, &p);
        if (idx < 0)
          break;
        if (idx <= 255)
          termio_palette_color_override_clear(ty->obj, idx);
     }
   termio_palette_apply(ty->obj);
}

/* ";<state>[;<progress>]", as tmux's Spb sends it. The value is clamped
 * to 0-100 by termpty_progress_set(). A trailing ';' is accepted;
 * anything else malformed is rejected and changes nothing. */
static void
_handle_osc_9_4_progress(Termpty *ty, const char *s, int len)
{
   Termpty_Progress_State state;
   int value = -1;
   int i;

   /* once a 7501 report was applied, progress comes only from 7501,
    * until RIS (which clears program_status_seen) */
   if (ty->program_status_seen)
     return;
   if ((len < 2) || (s[0] != ';') || (s[1] < '0') || (s[1] > '4'))
     goto bad;
   state = (Termpty_Progress_State)(s[1] - '0');
   i = 2;
   if ((i < len) && (s[i] == ';'))
     {
        i++;
        if ((i < len) && (s[i] >= '0') && (s[i] <= '9'))
          {
             value = 0;
             while ((i < len) && (s[i] >= '0') && (s[i] <= '9'))
               {
                  if (value <= 100)
                    value = value * 10 + (s[i] - '0');
                  i++;
               }
          }
     }
   if ((i < len) && (s[i] != ';'))
     goto bad;
   termpty_progress_set(ty, state, value);
   return;

bad:
   WRN("invalid OSC 9;4 progress report");
   ty->decoding_error = EINA_TRUE;
}

/* ConEmu numbers its OSC 9 extensions; a payload starting with decimal
 * digits followed by ';' or by the end is one of them, never notification
 * text. */
static void
_handle_osc_9(Termpty *ty, const char *s, int len)
{
   int digits = 0;

   while ((digits < len) && (s[digits] >= '0') && (s[digits] <= '9'))
     digits++;
   if ((digits > 0) && ((digits == len) || (s[digits] == ';')))
     {
        if ((digits == 1) && (s[0] == '4'))
          _handle_osc_9_4_progress(ty, s + 1, len - 1);
        else
        DBG("ignoring ConEmu OSC 9;%.*s", digits, s);
        return;
     }
   termpty_notify_show(ty, s, NULL, -1, -1, -1);
}

static int
_handle_esc_osc(Termpty *ty, const Eina_Unicode *c, const Eina_Unicode *ce)
{
   const Eina_Unicode *cc, *be;
   Eina_Unicode buf[4096], *p;
   char *s;
   int len = 0;
   int arg;
   int payload_len; /* the OSC string length, without its terminator */
   Eina_Bool bel;   /* the request was terminated by BEL, not ST */
   unsigned int scanned = ty->seq_scanned;

   ty->seq_scanned = 0;
   cc = c + scanned;
   p = buf + scanned;
   be = buf + sizeof(buf) / sizeof(buf[0]);
   while ((cc < ce) && (*cc != ST) && (*cc != BEL) && (p < be))
     {
        /* As in xterm and ghostty, CAN and SUB cancel the string */
        if ((*cc == CAN) || (*cc == SUB))
          return cc + 1 - c;
        if ((cc < ce - 1) &&
            (((*cc == ESC) && (*(cc + 1) == '\\')) ||
             (*cc == ST)))
          {
             cc++;
             break;
          }
        *p = *cc;
        p++;
        cc++;
     }
   if (cc == ce)
     {
        /* the last codepoint may be the ESC of a split ESC \ */
        if ((cc > c) && (*(cc - 1) == ESC))
          cc--;
        return _seq_incomplete(ty, c, cc);
     }
   if (scanned)
     memcpy(buf, c, scanned * sizeof(Eina_Unicode));
   if (p == be)
     {
        ty->osc_skip = 1;
        ty->osc_skip_esc = 0;
        _osc52_long_start(ty, buf, be);
        if (!ty->osc52_long.data)
          WRN("OSC longer than %d codepoints, discarding it",
              (int)(be - buf) - 1);
        return cc - c;
     }
   payload_len = p - buf;
   *p = '\0';
   p = buf;
   bel = (*cc == BEL);
   if ((*cc == ST) || (*cc == BEL) || (*cc == '\\'))
     cc++;
   else
     return 0;

   arg = _osc_arg_get(ty, &p);
   switch (arg)
     {
      case -ESC_ARG_ERROR:
         goto err;
      case -ESC_ARG_NO_VALUE:
         EINA_FALLTHROUGH;
      case 0:
        // title + icon name
        if (!p)
          goto err;
        s = eina_unicode_unicode_to_utf8(p, &len);
        eina_stringshare_del(ty->prop.title);
        eina_stringshare_del(ty->prop.icon);
        if (s)
          {
             ty->prop.title = eina_stringshare_add(s);
             ty->prop.icon = eina_stringshare_add(s);
             free(s);
          }
        else
          {
             ty->prop.title = NULL;
             ty->prop.icon = NULL;
          }
        if (ty->cb.set_title.func)
          ty->cb.set_title.func(ty->cb.set_title.data);
        if (ty->cb.set_icon.func)
          ty->cb.set_icon.func(ty->cb.set_icon.data);
        break;
      case 1:
        // icon name
        if (!p)
          goto err;
        s = eina_unicode_unicode_to_utf8(p, &len);
        eina_stringshare_del(ty->prop.icon);
        if (s)
          {
             ty->prop.icon = eina_stringshare_add(s);
             free(s);
          }
        else
          {
             ty->prop.icon = NULL;
          }
        if (ty->cb.set_icon.func) ty->cb.set_icon.func(ty->cb.set_icon.data);
        break;
      case 2:
        // Title
        if (!p)
          goto err;
        s = eina_unicode_unicode_to_utf8(p, &len);
        eina_stringshare_del(ty->prop.title);
        if (s)
          {
             ty->prop.title = eina_stringshare_add(s);
             free(s);
          }
        else
          {
             ty->prop.title = NULL;
          }
        if (ty->cb.set_title.func) ty->cb.set_title.func(ty->cb.set_title.data);
        break;
      case 4:
        _handle_osc_palette_set(ty, p, bel);
        break;
      case 7:
        DBG("set working directory");
        if (!p)
          goto err;
        /* tmux re-emits the active pane's path, and sends it empty when the
         * pane has none. That means "forget it", not a malformed sequence. */
        if (!*p)
          {
             eina_stringshare_replace(&ty->prop.cwd, NULL);
             break;
          }
        s = eina_unicode_unicode_to_utf8(p, &len);
        if (s)
          {
             _handle_osc_7_cwd(ty, s);
             free(s);
          }
        break;
      case 8:
        DBG("hyperlink");
        if (!p || !*p)
          goto err;
        s = eina_unicode_unicode_to_utf8(p, &len);
        if (s)
          {
             _handle_hyperlink(ty, s, len);
             free(s);
          }
        break;
      case 9:
        DBG("iTerm2 notification or ConEmu sequence");
        if (!p)
          goto err;
        s = eina_unicode_unicode_to_utf8(p, &len);
        if (s)
          {
             _handle_osc_9(ty, s, len);
             free(s);
          }
        break;
      case 10:
        DBG("Set foreground color");
        _handle_xterm_10_command(ty, p, payload_len - (p - buf), bel);
        break;
      case 11:
        DBG("Set background color");
        _handle_xterm_set_color_class(ty, p, payload_len - (p - buf),
                                      termio_bg_get(ty->obj),
                                      "BG", 11,
                                      termio_reset_bg_color, bel);
        break;
      case 12:
        DBG("Set cursor color");
        _handle_xterm_set_color_class(ty, p, payload_len - (p - buf),
                                      termio_get_cursor(ty->obj),
                                      "CURSOR", 12,
                                      termio_reset_cursor_color, bel);
        break;
      case 22:
        /* pointer shape (ctlseqs OSC 22): set and reset only. Kitty's
         * stack (> / <) and query (?) are not supported. */
        DBG("pointer shape");
        if (!p)
          goto err;
        if (!*p)
          {
             /* an empty payload resets to the default pointer */
             termpty_pointer_shape_reset(ty);
             break;
          }
        if ((*p == '>') || (*p == '<') || (*p == '?'))
          {
             WRN("OSC 22 pointer stack/query not supported");
             ty->decoding_error = EINA_TRUE;
             break;
          }
        s = eina_unicode_unicode_to_utf8(p, &len);
        eina_stringshare_replace(&ty->prop.pointer, s);
        free(s);
        if (ty->cb.set_pointer.func)
          ty->cb.set_pointer.func(ty->cb.set_pointer.data);
        break;
      case 50:
        DBG("xterm font support");
        if (!p || !*p)
          goto err;
        s = eina_unicode_unicode_to_utf8(p, &len);
        if (s)
          {
             _handle_xterm_50_command(ty, s, len);
             free(s);
          }
        break;
      case 52:
        DBG("Manipulate selection data");
        _handle_osc_selection(ty, p);
        break;
      case 104:
        DBG("Reset palette colors");
        _handle_osc_palette_reset(ty, p);
        break;
      case 110:
        DBG("Reset VT100 text foreground color");
        termio_reset_fg_color(ty->obj);
        break;
      case 111:
        DBG("Reset VT100 text background color");
        termio_reset_bg_color(ty->obj);
        break;
      case 112:
        DBG("Reset text cursor color");
        termio_reset_cursor_color(ty->obj);
        break;
      case 113:
        DBG("Reset mouse foreground color");
        break;
      case 114:
        DBG("Reset mouse background color");
        break;
      case 115:
        DBG("Reset Tektronix foreground color");
        break;
      case 116:
        DBG("Reset Tektronix background color");
        break;
      case 117:
        DBG("Reset highlight color");
        break;
      case 118:
        DBG("Reset Tektronix cursor color");
        break;
      case 119:
        DBG("Reset highlight foreground color");
        break;
      case 777:
        DBG("xterm notification support");
        if (!ty->config->notification_escapes)
          break;
        if (!p || !*p)
          goto err;
        s = eina_unicode_unicode_to_utf8(p, &len);
        if (s)
          {
             _handle_xterm_777_command(ty, s, len);
             free(s);
          }
        break;
      case 99:
        DBG("kitty desktop notification");
        if (!p)
          goto err;
        s = eina_unicode_unicode_to_utf8(p, &len);
        if (s)
          {
             termpty_notify_osc99(ty, s, len, bel);
             free(s);
          }
        break;
      case 133:
        DBG("shell integration");
        /* A marks a new prompt: the previous program is no longer running */
        if (p && (*p == 'A'))
          termpty_program_status_drop_transient(ty);
        break;
      case 7501:
        DBG("program status report");
        termpty_program_status_handle(ty, p);
        break;
      default:
        // many others
        WRN("unhandled xterm esc %d", arg);
        ty->decoding_error = EINA_TRUE;
        break;
     }

    return cc - c;
err:
    WRN("invalid xterm sequence");
    ty->decoding_error = EINA_TRUE;
    return cc - c;
}

/* An unterminated APC is consumed as it arrives, with ty->apc_skip set for
 * the next read to resume it: buffered until its ST, it would be rescanned
 * whole on every read. */
static int
_handle_esc_apc(Termpty *ty, const Eina_Unicode *c, const Eina_Unicode *ce)
{
   const Eina_Unicode *cc = c;

   while (cc < ce)
     {
        /* As in xterm, CAN and SUB cancel the string (DEC STD 070 3.5.4.4) */
        if ((*cc == ST) || (*cc == CAN) || (*cc == SUB))
          {
             cc++;
             goto found;
          }
        if (*cc == ESC)
          {
             /* An ESC at the very end may yet become a ST: keep it. */
             if (cc + 1 == ce)
               break;
             if (*(cc + 1) == '\\')
               {
                  cc += 2;
                  goto found;
               }
          }
        cc++;
     }

   if (cc > c)
     ty->apc_skip = 1;
   return cc - c;

found:
   ty->apc_skip = 0;
   WRN("unhandled application program command");
   ty->decoding_error = EINA_TRUE;
   return cc - c;
}

/* Consume the rest of a too long terminology escape, up to its NUL */
static int
_handle_ty_escape_skip(Termpty *ty, const Eina_Unicode *c, const Eina_Unicode *ce)
{
   const Eina_Unicode *cc;

   for (cc = c; cc < ce; cc++)
     {
        if (*cc == 0x0)
          {
             ty->ty_escape_skip = 0;
             return cc + 1 - c;
          }
     }
   return cc - c;
}

static int
_handle_esc_terminology(Termpty *ty, const Eina_Unicode *c, const Eina_Unicode *ce)
{
   Eina_Unicode *cc, *cc_zero = NULL;
   const Eina_Unicode *buf;
   char *cmd;
   size_t blen = 0;
   Config *config;

   if ((!ty->buf_have_zero) && (ce - c <= TERMPTY_TY_ESCAPE_MAX))
     return 0;

   cc = (Eina_Unicode *)c;
   if ((cc < ce) && (*cc == 0x0))
     cc_zero = cc;
   while ((cc < ce) && (*cc != 0x0) && (blen < TERMPTY_TY_ESCAPE_MAX))
     {
        blen++;
        cc++;
     }
   if (blen == TERMPTY_TY_ESCAPE_MAX)
     {
        WRN("terminology escape longer than %d codepoints, discarding it",
            TERMPTY_TY_ESCAPE_MAX);
        ty->ty_escape_skip = 1;
        return cc - c;
     }
   if ((cc < ce) && (*cc == 0x0))
     cc_zero = cc;
   if (!cc_zero)
     return 0;
   buf = (Eina_Unicode *)c;
   cc = cc_zero;
   config = termio_config_get(ty->obj);

   // commands are stored in the buffer, 0 bytes not allowed (end marker)
   cmd = eina_unicode_unicode_to_utf8(buf, NULL);
   ty->cur_cmd = cmd;
   if ((!config->ty_escapes) || (!termpty_ext_handle(ty, buf, blen)))
     {
        if (ty->cb.command.func)
          ty->cb.command.func(ty->cb.command.data);
     }
   ty->cur_cmd = NULL;
   free(cmd);

   assert((size_t)(cc - c) == blen);

   return cc - c;
}

/* DECRQSS: the request is the intermediate and final bytes of the control,
 * without parameters. Match the whole request, as xterm does: "$q\"px" is
 * not DECSCL. */
static Eina_Bool
_dcs_request_is(const Eina_Unicode *request, const char *expected)
{
   while ((*expected) && (*request == (unsigned char)*expected))
     {
        request++;
        expected++;
     }
   return (*request == 0) && (*expected == 0);
}

/* Format one SGR colour parameter; base is 30 for fg, 40 for bg. */
static int
_sgr_color_format(char *buf, size_t size, int base, uint32_t color,
                  Eina_Bool is_rgb, Eina_Bool palette256, Eina_Bool intense)
{
   if (is_rgb)
     return snprintf(buf, size, ";%d:2::%u:%u:%u", base + 8,
                     (color >> 16) & 0xff, (color >> 8) & 0xff, color & 0xff);
   if (palette256)
     return snprintf(buf, size, ";%d:5:%u", base + 8, color);
   if (color == COL_DEF)
     return (intense) ? snprintf(buf, size, ";%d", base + 69) : 0;
   if (color == COL_INVIS)
     return snprintf(buf, size, ";%d:1", base + 8);
   return snprintf(buf, size, ";%d",
                   base + ((intense) ? 60 : 0) + (int)color - COL_BLACK);
}

/* The reply is the SGR that restores the state. */
static void
_decrqss_sgr_reply(Termpty *ty)
{
   const Termatt *att = &ty->termstate.att;
   char bf[128];
   size_t len;

   len = snprintf(bf, sizeof(bf), "\033P1$r0");
#define SGR_FLAG(_flag, _code) \
   if ((att->_flag) && (len < sizeof(bf))) \
     len += snprintf(bf + len, sizeof(bf) - len, ";" _code)
   SGR_FLAG(bold, "1");
   SGR_FLAG(faint, "2");
   SGR_FLAG(italic, "3");
   SGR_FLAG(underline, "4");
   SGR_FLAG(blink, "5");
   SGR_FLAG(blink2, "6");
   SGR_FLAG(inverse, "7");
   SGR_FLAG(invisible, "8");
   SGR_FLAG(strike, "9");
   SGR_FLAG(fraktur, "20");
   SGR_FLAG(framed, "51");
   SGR_FLAG(encircled, "52");
   SGR_FLAG(overlined, "53");
#undef SGR_FLAG
   if (len < sizeof(bf))
     len += _sgr_color_format(bf + len, sizeof(bf) - len, 30, att->fg,
                              att->fgrgb, att->fg256, att->fgintense);
   if (len < sizeof(bf))
     len += _sgr_color_format(bf + len, sizeof(bf) - len, 40, att->bg,
                              att->bgrgb, att->bg256, att->bgintense);
   if (len < sizeof(bf))
     len += snprintf(bf + len, sizeof(bf) - len, "m\033\\");
   if (len >= sizeof(bf))
     {
        ERR("DECRQSS SGR reply does not fit");
        TERMPTY_WRITE_STR("\033P0$r\033\\");
        return;
     }
   termpty_write(ty, bf, len);
}

/* DECSTBM and DECSLRM report the margins 1-based, both always present.
 * A stored margin of 0 means "the last line/column". */
static void
_decrqss_margins_reply(Termpty *ty, Eina_Bool left_right)
{
   char bf[64];
   int len;

   if (left_right)
     len = snprintf(bf, sizeof(bf), "\033P1$r%d;%ds\033\\",
                    ty->termstate.left_margin + 1,
                    (ty->termstate.right_margin) ?
                    ty->termstate.right_margin : ty->w);
   else
     len = snprintf(bf, sizeof(bf), "\033P1$r%d;%dr\033\\",
                    ty->termstate.top_margin + 1,
                    (ty->termstate.bottom_margin) ?
                    ty->termstate.bottom_margin : ty->h);
   termpty_write(ty, bf, len);
}

/* DECSCUSR: the steady code, or the blinking one when the cursor blinks. */
static void
_decrqss_cursor_style_reply(Termpty *ty)
{
   char bf[32];
   int code, len;

   switch (termio_cursor_shape_get(ty->obj))
     {
      case CURSOR_SHAPE_UNDERLINE: code = 4; break;
      case CURSOR_SHAPE_BAR: code = 6; break;
      case CURSOR_SHAPE_BLOCK:
      default: code = 2; break;
     }
   if ((!ty->config) || (!ty->config->disable_cursor_blink))
     code--;
   len = snprintf(bf, sizeof(bf), "\033P1$r%d q\033\\", code);
   termpty_write(ty, bf, len);
}

static void
_handle_decrqss(Termpty *ty, const Eina_Unicode *request)
{
   if (_dcs_request_is(request, "\"p"))
     TERMPTY_WRITE_STR("\033P1$r64;1\"p\033\\");
   else if (_dcs_request_is(request, "m"))
     _decrqss_sgr_reply(ty);
   else if (_dcs_request_is(request, "r"))
     _decrqss_margins_reply(ty, EINA_FALSE);
   else if (_dcs_request_is(request, "s"))
     _decrqss_margins_reply(ty, EINA_TRUE);
   else if (_dcs_request_is(request, " q"))
     _decrqss_cursor_style_reply(ty);
   else if (_dcs_request_is(request, "\"q"))
     {
        /* DECSCA: CSI " q is not implemented, so nothing is ever protected */
        TERMPTY_WRITE_STR("\033P1$r0\"q\033\\");
     }
   else if (_dcs_request_is(request, "*x"))
     {
        /* DECSACE: 0 and 1 both select stream, reported as 0, xterm's
         * initial value */
        if (ty->termstate.sace_rectangular)
          TERMPTY_WRITE_STR("\033P1$r2*x\033\\");
        else
          TERMPTY_WRITE_STR("\033P1$r0*x\033\\");
     }
   else
     {
        DBG("unsupported DECRQSS '%s'", termptyesc_safechar(request[0]));
        TERMPTY_WRITE_STR("\033P0$r\033\\");
     }
}

/* XTGETTCAP: DCS + q Pt ST, hex-encoded names, separated by ';'
 * (xterm ctlseqs.txt), answered from the generated terminfo table. */

/* A name is hex digits and encodes no NUL, so what is echoed back is
 * printable and strcmp cannot be fooled. */
static Eina_Bool
_xtgettcap_name_is_hex(const Eina_Unicode *hex, int len)
{
   int i;

   if ((len <= 0) || (len % 2))
     return EINA_FALSE;
   for (i = 0; i < len; i += 2)
     {
        int hi = _eina_unicode_to_hex(hex[i]);
        int lo = _eina_unicode_to_hex(hex[i + 1]);

        if ((hi < 0) || (lo < 0) || (((hi << 4) | lo) == 0))
          return EINA_FALSE;
     }
   return EINA_TRUE;
}

/* Decode a validated name; fails when it does not fit in out_size. */
static Eina_Bool
_xtgettcap_name_decode(const Eina_Unicode *hex, int len,
                      char *out, size_t out_size)
{
   int i;

   if ((size_t)(len / 2) >= out_size)
     return EINA_FALSE;
   for (i = 0; i < len; i += 2)
     out[i / 2] = (char)((_eina_unicode_to_hex(hex[i]) << 4)
                         | _eina_unicode_to_hex(hex[i + 1]));
   out[len / 2] = '\0';
   return EINA_TRUE;
}

static int
_tcap_cmp(const void *key, const void *elt)
{
   return strcmp(key, ((const Termpty_Tcap *)elt)->name);
}

/* Names too long for name_size answer as unknown, but are echoed. */
static const char *
_xtgettcap_lookup(const Termpty *ty, const Eina_Unicode *hex, int len,
                  char *name, size_t name_size, Eina_Bool *found)
{
   const Termpty_Tcap *tcap;

   *found = EINA_FALSE;
   if (!_xtgettcap_name_decode(hex, len, name, name_size))
     return NULL;
   if ((strcmp(name, "TN") == 0) || (strcmp(name, "name") == 0))
     {
        *found = EINA_TRUE;
        return config_term_type_name(ty->config->term_type);
     }
   tcap = bsearch(name, _termpty_tcaps,
                  EINA_C_ARRAY_LENGTH(_termpty_tcaps),
                  sizeof(_termpty_tcaps[0]), _tcap_cmp);
   if (!tcap)
     return NULL;
   *found = EINA_TRUE;
   return tcap->value;
}

/* The name is echoed whenever it is hex, whatever its length. */
static void
_xtgettcap_reply(Termpty *ty, const Eina_Unicode *hex, int len)
{
   static const char digits[] = "0123456789ABCDEF";
   char name[33], out[64];
   const char *value;
   Eina_Bool found;
   int i, n = 0;

   if (!_xtgettcap_name_is_hex(hex, len))
     {
        TERMPTY_WRITE_STR("\033P0+r\033\\");
        return;
     }
   value = _xtgettcap_lookup(ty, hex, len, name, sizeof(name), &found);
   TERMPTY_WRITE_STR(found ? "\033P1+r" : "\033P0+r");
   for (i = 0; i < len; i++)
     {
        if (n == (int)sizeof(out))
          {
             termpty_write(ty, out, n);
             n = 0;
          }
        out[n++] = (char)hex[i];
     }
   termpty_write(ty, out, n);
   if (value)
     {
        const unsigned char *v;

        n = 0;
        out[n++] = '=';
        for (v = (const unsigned char *)value; *v; v++)
          {
             if (n + 2 > (int)sizeof(out))
               {
                  termpty_write(ty, out, n);
                  n = 0;
               }
             out[n++] = digits[*v >> 4];
             out[n++] = digits[*v & 0x0f];
          }
        termpty_write(ty, out, n);
     }
   TERMPTY_WRITE_STR("\033\\");
}

/* One reply per name, as foot does: opentui rejects combined replies. */
static void
_handle_xtgettcap(Termpty *ty, const Eina_Unicode *list)
{
   const Eina_Unicode *name = list, *end;

   if (!*list)
     {
        TERMPTY_WRITE_STR("\033P0+r\033\\");
        return;
     }
   for (;;)
     {
        for (end = name; *end && (*end != ';'); end++)
          ;
        _xtgettcap_reply(ty, name, end - name);
        if (!*end)
          break;
        name = end + 1;
     }
}

/* Consume the rest of a too long DCS, up to its ST or a CAN or SUB */
static int
_handle_dcs_skip(Termpty *ty, const Eina_Unicode *c, const Eina_Unicode *ce)
{
   const Eina_Unicode *cc;

   for (cc = c; cc < ce; cc++)
     {
        if ((*cc == ST) || (*cc == CAN) || (*cc == SUB))
          {
             ty->dcs_skip = 0;
             return cc + 1 - c;
          }
        if (*cc == ESC)
          {
             /* An ESC at the very end may yet become a ST: keep it. */
             if (cc + 1 == ce)
               break;
             if (*(cc + 1) == '\\')
               {
                  ty->dcs_skip = 0;
                  return cc + 2 - c;
               }
          }
     }
   return cc - c;
}

static int
_handle_esc_dcs(Termpty *ty,
                const Eina_Unicode *c,
                const Eina_Unicode *ce)
{
   const Eina_Unicode *cc, *be;
   Eina_Unicode buf[4096], *b;
   int len = 0;
   unsigned int scanned = ty->seq_scanned;

   ty->seq_scanned = 0;
   cc = c + scanned;
   b = buf + scanned;
   be = buf + sizeof(buf) / sizeof(buf[0]);
   while ((cc < ce) && (*cc != ST) && (b < be))
     {
        /* As in xterm, CAN and SUB cancel the string */
        if ((*cc == CAN) || (*cc == SUB))
          return cc + 1 - c;
        if ((cc < ce - 1) &&
            (((*cc == ESC) && (*(cc + 1) == '\\')) ||
             (*cc == ST)))
          {
             cc++;
             break;
          }
        *b = *cc;
        b++;
        cc++;
     }
   if (cc == ce)
     {
        /* the last codepoint may be the ESC of a split ESC \ */
        if ((cc > c) && (*(cc - 1) == ESC))
          cc--;
        return _seq_incomplete(ty, c, cc);
     }
   if (b == be)
     {
        WRN("DCS longer than %d codepoints, discarding it", (int)(be - buf));
        ty->dcs_skip = 1;
        len = cc - c;
        goto end;
     }
   if (scanned)
     memcpy(buf, c, scanned * sizeof(Eina_Unicode));
   *b = 0;
   if ((*cc == ST) || (*cc == '\\')) cc++;
   else return 0;
   len = cc - c;
   switch (buf[0])
     {
      case '+':
         switch (buf[1])
           {
            case 'q':
              _handle_xtgettcap(ty, buf + 2);
              goto end;
            case 'p':
              WRN("unhandled dsc request to set termcap/terminfo");
              ty->decoding_error = EINA_TRUE;
              goto end;
            default:
              ERR("invalid dsc request about termcap/terminfo");
              ty->decoding_error = EINA_TRUE;
              goto end;
           }
         break;
      case '$':
         /* Request status string */
         if (len > 1 && buf[1] != 'q')
           {
              WRN("invalid/unhandled dsc esc '$%s' (expected '$q')",
                  termptyesc_safechar(buf[1]));
              ty->decoding_error = EINA_TRUE;
              goto end;
           }
         _handle_decrqss(ty, buf + 2);
         break;
      default:
        // many others
        WRN("Unhandled DCS escape '%s'", termptyesc_safechar(buf[0]));
        ty->decoding_error = EINA_TRUE;
        break;
     }
end:
   return len;
}

static void
_handle_decaln(Termpty *ty)
{
   int size;
   Termcell *cells;

   DBG("DECALN - fill screen with E");
   ty->termstate.top_margin = 0;
   ty->termstate.bottom_margin = 0;
   ty->termstate.left_margin = 0;
   ty->termstate.right_margin = 0;
   ty->termstate.had_cr_x = 0;
   ty->termstate.had_cr_y = 0;
   ty->cursor_state.cx = 0;
   ty->cursor_state.cy = 0;
   term_link_free_if_unused(ty, ty->termstate.att.link_id);
   ty->termstate.att.link_id = 0;

   ty->circular_offset = 0;
   if (ty->cb.cancel_sel.func)
     ty->cb.cancel_sel.func(ty->cb.cancel_sel.data);
   cells = ty->screen;
   size = ty->w * ty->h;
   if (cells)
     {
        Termatt att;

        memset((&att), 0, sizeof(att));
        termpty_cell_codepoint_att_fill(ty, 'E', att, cells, size);
     }
}

static void
_handle_decbi(Termpty *ty)
{
   DBG("DECBI - Back Index");
   if (ty->cursor_state.cx == ty->termstate.left_margin)
     {
        Eina_Unicode blank[1] = { ' ' };
        int old_insert = ty->termstate.insert;
        int old_cx = ty->cursor_state.cx;
        int old_cy = ty->cursor_state.cy;
        int y;
        int max = ty->h;

        if (((ty->termstate.lr_margins != 0) && (ty->cursor_state.cx == 0))
            || ((ty->termstate.top_margin != 0)
                && (ty->cursor_state.cy < ty->termstate.top_margin))
            || ((ty->termstate.bottom_margin != 0)
                && (ty->cursor_state.cy >= ty->termstate.bottom_margin)))
          {
             return;
          }
        if (ty->termstate.bottom_margin != 0)
          max = ty->termstate.bottom_margin;
        ty->termstate.insert = 1;
        for (y = ty->termstate.top_margin; y < max; y++)
          {
             /* Insert a left column */
             ty->cursor_state.cy = y;
             ty->cursor_state.cx = old_cx;
             ty->cursor_state.wrapnext = 0;
             termpty_text_append(ty, blank, 1);
          }
        ty->termstate.insert = old_insert;
        ty->cursor_state.cx = old_cx;
        ty->cursor_state.cy = old_cy;
     }
   else
     {
        if ((ty->cursor_state.cx == 0) && (ty->termstate.lr_margins != 0))
          return;
        /* cursor backward */
        ty->cursor_state.cx--;
     }
}

static void
_handle_decfi(Termpty *ty)
{
   DBG("DECFI - Forward Index");
   if ((ty->cursor_state.cx == ty->w - 1)
       || ((ty->termstate.right_margin > 0)
           && (ty->cursor_state.cx == ty->termstate.right_margin - 1)))
     {
        int y;
        int max_x = ty->w - 1;
        int max_y = ty->h;

        if (((ty->termstate.lr_margins != 0)
             && (ty->cursor_state.cx == ty->w - 1))
            || ((ty->termstate.top_margin != 0)
                && (ty->cursor_state.cy < ty->termstate.top_margin))
            || ((ty->termstate.bottom_margin != 0)
                && (ty->cursor_state.cy >= ty->termstate.bottom_margin)))
          {
             return;
          }
        if (ty->termstate.bottom_margin != 0)
          max_y = ty->termstate.bottom_margin;
        if (ty->termstate.right_margin != 0)
          max_x = ty->termstate.right_margin - 1;

        for (y = ty->termstate.top_margin; y < max_y; y++)
          {
             int x;
             Termcell *cells = &(TERMPTY_SCREEN(ty, 0, y));

             x = ty->termstate.left_margin;
             if (x > max_x)
               continue;
             TERMPTY_CELL_MOVE(ty, &(cells[x + 1]), &(cells[x]), max_x - x);
             cells[max_x].codepoint = ' ';
             if (EINA_UNLIKELY(cells[max_x].att.link_id))
               term_link_refcount_dec(ty, cells[max_x].att.link_id, 1);
             cells[max_x].att = ty->termstate.att;
             cells[max_x].att.link_id = 0;
             cells[max_x].att.dblwidth = 0;
          }
     }
   else
     {
        if ((ty->cursor_state.cx == ty->w - 1)
            && (ty->termstate.lr_margins != 0))
          return;
        /* cursor forward */
        ty->cursor_state.cx++;
     }
}

static int
_handle_esc(Termpty *ty, const Eina_Unicode *c, const Eina_Unicode *ce)
{
   int len = ce - c;

   if (len < 1) return 0;
   DBG("ESC: '%s'", termptyesc_safechar(c[0]));
   switch (c[0])
     {
      case '[':
        len = _handle_esc_csi(ty, c + 1, ce);
        if (len == 0) return 0;
        if (len < 0) len = 0;
        return 1 + len;
      case ']':
        len = _handle_esc_osc(ty, c + 1, ce);
        if (len == 0) return 0;
        return 1 + len;
      case '_':
        len = _handle_esc_apc(ty, c + 1, ce);
        if (len == 0) return 0;
        return 1 + len;
      case '}':
        len = _handle_esc_terminology(ty, c + 1, ce);
        if (len == 0) return 0;
        return 1 + len;
      case 'P':
        len =  _handle_esc_dcs(ty, c + 1, ce);
        if (len == 0) return 0;
        return 1 + len;
      case '=': // set alternate keypad mode
        ty->termstate.alt_kp = 1;
        return 1;
      case '>': // set numeric keypad mode
        ty->termstate.alt_kp = 0;
        return 1;
      case 'M': // move to prev line
        DBG("move to prev line");
        ty->cursor_state.wrapnext = 0;
        ty->cursor_state.cy--;
        termpty_text_scroll_rev_test(ty);
        return 1;
      case 'D': // move to next line
        DBG("move to next line");
        ty->cursor_state.wrapnext = 0;
        ty->cursor_state.cy++;
        termpty_text_scroll_test(ty);
        return 1;
      case 'E': // NEL
        DBG("NEL");
        ty->cursor_state.wrapnext = 0;
        _cursor_to_start_of_line(ty);
        ty->cursor_state.cy++;
        termpty_text_scroll_test(ty);
        return 1;
      case 'Z': // same a 'ESC [ Pn c'
        _term_txt_write(ty, "\033[?1;2C");
        return 1;
      case 'c': // reset terminal to initial state
        DBG("reset to init mode and clear");
        termpty_reset_state(ty);
        /* RIS drops every program status record; DECSTR does not */
        termpty_program_status_clear_all(ty);
        termpty_clear_screen(ty, TERMPTY_CLR_ALL);
        /* unless the other screen still shows some */
        term_link_table_drop_if_empty(ty);
        if (ty->cb.cancel_sel.func)
          ty->cb.cancel_sel.func(ty->cb.cancel_sel.data);
        return 1;
      case '"':
        if (len < 2)
          return 0;
        /* Seems like this sequence activates C1... */
        if (c[1] != 'C')
          {
             ERR("invalid 0x1b 0x22 sequence");
             ty->decoding_error = EINA_TRUE;
          }
        return 2;
      case '(': // charset 0
        if (len < 2) return 0;
        ty->termstate.chset[0] = c[1];
        ty->termstate.multibyte = 0;
        ty->termstate.charsetch = c[1];
        return 2;
      case ')': // charset 1
        if (len < 2) return 0;
        ty->termstate.chset[1] = c[1];
        ty->termstate.multibyte = 0;
        return 2;
      case '*': // charset 2
        if (len < 2) return 0;
        ty->termstate.chset[2] = c[1];
        ty->termstate.multibyte = 0;
        return 2;
      case '+': // charset 3
        if (len < 2) return 0;
        ty->termstate.chset[3] = c[1];
        ty->termstate.multibyte = 0;
        return 2;
      case '$': // charset -2
        if (len < 2) return 0;
        ty->termstate.chset[2] = c[1];
        ty->termstate.multibyte = 1;
        return 2;
      case '#': // #8 == test mode -> fill screen with "E";
        if (len < 2) return 0;
        if (c[1] == '8')
          _handle_decaln(ty);
        return 2;
      case '@': // just consume this plus next char
        if (len < 2) return 0;
        return 2;
      case '6':
        _handle_decbi(ty);
        return 1;
      case '7': // save cursor pos
        termpty_cursor_copy(ty, EINA_TRUE);
        return 1;
      case '8': // restore cursor pos
        termpty_cursor_copy(ty, EINA_FALSE);
        return 1;
      case '9':
        _handle_decfi(ty);
        return 1;
      case 'H': // set tab at current column
        DBG("Character Tabulation Set (HTS) at x:%d", ty->cursor_state.cx);
        TAB_SET(ty, ty->cursor_state.cx);
        return 1;
/*
      case 'G': // query gfx mode
        return 2;
      case 'n': // single shift 2
        return 1;
      case 'o': // single shift 3
        return 1;
 */
      default:
        ty->decoding_error = EINA_TRUE;
        WRN("Unhandled escape '%s' (0x%02x)",
            termptyesc_safechar(c[0]), (unsigned int) c[0]);
        return 1;
     }
   return 0;
}


/* XXX: ce is excluded */
int
termpty_handle_seq(Termpty *ty, const Eina_Unicode *c, const Eina_Unicode *ce)
{
   Eina_Unicode *cc;
   Eina_Unicode last_char = 0;
   int len = 0;
   size_t plain_ascii_len;
   ty->decoding_error = EINA_FALSE;

   if (ty->osc_skip)
     {
        len = _handle_osc_skip(ty, c, ce);
        goto end;
     }
   if (ty->dcs_skip)
     {
        len = _handle_dcs_skip(ty, c, ce);
        goto end;
     }
   if (ty->apc_skip)
     {
        len = _handle_esc_apc(ty, c, ce);
        goto end;
     }
   if (ty->ty_escape_skip)
     {
        len = _handle_ty_escape_skip(ty, c, ce);
        goto end;
     }
   if (c[0] < 0x20)
     {
        switch (c[0])
          {
           case 0x07: // BEL '\a' (bell)
           case 0x08: // BS  '\b' (backspace)
           case 0x09: // HT  '\t' (horizontal tab)
           case 0x0a: // LF  '\n' (new line)
           case 0x0b: // VT  '\v' (vertical tab)
           case 0x0c: // FF  '\f' (form feed)
           case 0x0d: // CR  '\r' (carriage ret)
             _handle_cursor_control(ty, c);
             len = 1;
             goto end;

           case 0x0e: // SO  (shift out) // Maps G1 character set into GL.
             _charset_lock(ty, 1);
             len = 1;
             goto end;
           case 0x0f: // SI  (shift in) // Maps G0 character set into GL.
             _charset_lock(ty, 0);
             len = 1;
             goto end;
           case 0x1b: // ESC (escape)
             len = _handle_esc(ty, c + 1, ce);
             if (len == 0)
               goto end;
             len++;
             goto end;
           default:
             //ERR("unhandled char 0x%02x", c[0]);
             len = 1;
             goto end;
          }
     }
   else if (c[0] == DEL)
     {
        WRN("Unhandled char 0x%02x [DEL]", (unsigned int) c[0]);
        ty->decoding_error = EINA_TRUE;
        len = 1;
        goto end;
     }
   else if (c[0] == CSI)
     {
        len = _handle_esc_csi(ty, c + 1, ce);
        if (len == 0)
          goto end;
        if (len < 0)
          len = 0;
        len++;
        goto end;
     }
   else if (c[0] == OSC)
     {
        len = _handle_esc_osc(ty, c + 1, ce);
        if (len == 0)
          goto end;
        len++;
        goto end;
     }
   else if (c[0] == APC)
     {
        len = _handle_esc_apc(ty, c + 1, ce);
        if (len == 0)
          goto end;
        len++;
        goto end;
     }
   else if ((ty->block.expecting) && (ty->block.on))
     {
        Termexp *ex;
        Eina_List *l;

        EINA_LIST_FOREACH(ty->block.expecting, l, ex)
          {
             if (c[0] == ex->ch)
               {
                  Eina_Unicode cp;

                  cp = (1u << 31) | ((ex->id & 0x1fff) << 18) |
                    ((ex->x & 0x1ff) << 9) | (ex->y & 0x1ff);
                  ex->x++;
                  if (ex->x >= ex->w)
                    {
                       ex->x = 0;
                       ex->y++;
                    }
                  ex->left--;
                  termpty_text_append(ty, &cp, 1);
                  if (ex->left <= 0)
                    {
                       ty->block.expecting =
                         eina_list_remove_list(ty->block.expecting, l);
                       free(ex);
                    }
                  else
                    ty->block.expecting =
                    eina_list_promote_list(ty->block.expecting, l);
                  len = 1;
                  goto end;
               }
          }
        termpty_text_append(ty, c, 1);
        len = 1;
        goto end;
     }
   plain_ascii_len = simd_scan_plain_ascii_u32(c, (size_t)(ce - c));
   len = (int)plain_ascii_len;
   cc = (Eina_Unicode *)c + len;

   while ((cc < ce) && (*cc >= 0x20) && (*cc != DEL) && (*cc != CSI)
          && (*cc != OSC) && (*cc != APC))
     {
        cc++;
        len++;
     }
   _log_text_run(c, len);
   termpty_text_append_known_ascii(ty, c, len, plain_ascii_len);
   if (len > 0)
       last_char = c[len-1];

end:
#if !defined(BINARY_TYFUZZ) && !defined(BINARY_TYTEST)
   if (ty->decoding_error)
     {
      int j;
      for (j = 0; c + j < ce && j < len; j++)
        {
           if ((c[j] < ' ') || (c[j] >= 0x7f))
             printf("\033[35m%08x\033[0m", (int)c[j]);
           else
             printf("%s", termptyesc_safechar(c[j]));
        }
      printf("\n");
     }
#endif
   if (ty->decoding_error)
     ty->decoding_errors++;
   ty->decoding_error = EINA_FALSE;
   /* A zero return means incomplete: nothing was consumed, so leave last_char
    * alone or a REP whose escape straddles a read boundary finds nothing. */
   if (len > 0)
     ty->last_char = last_char;
   return len;
}

#if defined(BINARY_TYTEST)
static unsigned int
_decoding_errors_after(const char *seq, int chunk)
{
   int len = strlen(seq);
   int i;

   tytest_common_reset();
   for (i = 0; i < len; i += chunk)
     tytest_common_feed(seq + i, MIN(chunk, len - i));
   return tytest_termpty_get()->decoding_errors;
}

/* A sequence counts as a decoding error only when it was not honoured,
 * whether it comes in one read or one byte at a time. */
int
tytest_decoding_errors(void)
{
   static const struct {
      const char *seq;
      unsigned int errors;
   } cases[] = {
      { "\x1b[0m", 0 },
      { "\x1b]8;;https://example.org\x1b\\link\x1b]8;;\x1b\\", 0 },
      { "\x1b[?2026h", 0 },
      { "\x1b[?1016h", 1 },
      { "\x1b[?1016h\x1b[?1016h", 2 },
      { "\x1b]1337;Capabilities\x1b\\", 1 },
      { "\x1bPzz\x1b\\", 1 },
      { "\x1b\"X", 1 },
      { "\x1b]0;\x07", 0 },
      { "\x1b]1;\x1b\\", 0 },
      { "\x1b]2;\x1b\\", 0 },
      { "\x1b]0\x07", 0 },
      { "\x1b]8;;\x1b\\", 0 },
      /* OSC 22 set and reset are honoured; kitty's stack and query are not */
      { "\x1b]22;pointer\x07", 0 },
      { "\x1b]22;\x1b\\", 0 },
      { "\x1b]22;nosuchname\x1b\\", 0 },
      { "\x1b]22;?pointer\x1b\\", 1 },
      { "\x1b]22;>pointer\x1b\\", 1 },
      { "\x1b]22;<\x1b\\", 1 },
      { "\x1b[0;10m", 0 },
      { "\x1b[11m", 1 },
      { "\x1b[?1016l", 0 },
      { "\x1b[?2048h", 0 },
      { "\x1b[?2048l", 0 },
      /* CSI ? Pm s / r are XTSAVE/XTRESTORE, not SCOSC/DECSTBM/DECSLRM */
      { "\x1b[?1049s", 0 },
      { "\x1b[?1049r", 0 },
      { "\x1b[s", 0 },
      { "\x1b[5;10r", 0 },
      { "\x1b[?2004s", 0 },
      { "\x1b[?2004r", 0 },
      { "\x1b[?s", 0 },
      { "\x1b[?r", 0 },
      /* unrecognized modes flag and do not stop the list; fixed-value
       * modes (2027) are handled, so they do not */
      { "\x1b[?9999s", 1 },
      { "\x1b[?9999r", 1 },
      { "\x1b[?2027s", 0 },
      { "\x1b[?2004;9999s", 1 },
      { "\x1b]8;;https://example.org\x1b\\link\x1b]8;;\x1b\\"
        "\x1b]8;;\x1b\\", 0 },
   };
   size_t i;

   /* the synchronized update arms an ecore timer */
   ecore_init();
   tytest_common_init();
   for (i = 0; i < EINA_C_ARRAY_LENGTH(cases); i++)
     {
        unsigned int whole = _decoding_errors_after(cases[i].seq, 4096);
        unsigned int split = _decoding_errors_after(cases[i].seq, 1);

        if (whole != cases[i].errors || split != cases[i].errors)
          ERR("case %zu: %u errors whole, %u split, %u expected",
              i, whole, split, cases[i].errors);
        assert(whole == cases[i].errors);
        assert(split == cases[i].errors);
     }
   tytest_common_shutdown();
   ecore_shutdown();
   return 0;
}

/* Each step of tests/osc-22.sh, plus the resets: leaving the alternate
 * screen and RIS drop the pointer shape, DECSTR keeps it. Run whole and
 * one byte at a time, so a split sequence behaves the same. */
int
tytest_osc22_pointer(void)
{
   static const struct {
      const char *seq;
      const char *expected; /* NULL for the default pointer */
   } steps[] = {
      { "\x1b]22;pointer\x07", "pointer" },
      { "\x1b]22;text\x1b\\", "text" },
      { "\x1b]22;\x1b\\", NULL },
      { "\x1b]22;nosuchname\x1b\\", "nosuchname" },
      { "\x1b]22;pointer\x07", "pointer" },
      { "\x1b[?1049h", "pointer" },
      { "\x1b[?1049l", NULL },
      { "\x1b]22;text\x07", "text" },
      { "\x1b[?1049h", "text" },
      { "\x1b" "c", NULL }, /* RIS; \x1bc would be one 0x1bc codepoint */
      { "\x1b]22;wait\x07", "wait" },
      { "\x1b[!p", "wait" },
      { "\x1b]22;>pointer\x1b\\", "wait" },
      { "\x1b]22;?pointer\x1b\\", "wait" },
   };
   static const int chunks[] = { 4096, 1 };
   size_t i, c;

   ecore_init();
   tytest_common_init();
   for (c = 0; c < EINA_C_ARRAY_LENGTH(chunks); c++)
     {
        int chunk = chunks[c];
        Termpty *ty;

        tytest_common_reset();
        ty = tytest_termpty_get();
        for (i = 0; i < EINA_C_ARRAY_LENGTH(steps); i++)
          {
             int len = strlen(steps[i].seq);
             int j;

             for (j = 0; j < len; j += chunk)
               tytest_common_feed(steps[i].seq + j, MIN(chunk, len - j));
             if (steps[i].expected)
               {
                  if (!ty->prop.pointer ||
                      strcmp(ty->prop.pointer, steps[i].expected))
                    ERR("step %zu chunk %d: pointer is %s, expected %s",
                        i, chunk,
                        ty->prop.pointer ? ty->prop.pointer : "(NULL)",
                        steps[i].expected);
                  assert(ty->prop.pointer &&
                         !strcmp(ty->prop.pointer, steps[i].expected));
               }
             else
               {
                  if (ty->prop.pointer)
                    ERR("step %zu chunk %d: pointer is %s, expected (NULL)",
                        i, chunk, ty->prop.pointer);
                  assert(ty->prop.pointer == NULL);
               }
          }
     }
   tytest_common_shutdown();
   ecore_shutdown();
   return 0;
}

/* _xtsave_modes[] must match the modes _dec_private_mode_status() can
 * answer SET/RESET for, apart from the slotted ones */
static void
_xtsave_modes_check(const Termpty *ty)
{
   /* modes _xtsave_mode() handles itself; 3 and 40 only join the list in
    * the SUPPORT_80_132_COLUMNS build, where they answer SET/RESET too */
   static const int exempt[] = { 9, 1000, 1002, 1003, 1005, 1006, 1015,
                                 47, 1047, 1048, 1049
#if defined(SUPPORT_80_132_COLUMNS)
                                 , 3, 40
#endif
   };
   int arg;
   size_t i;

   for (arg = 0; arg < 8192; arg++)
     {
        enum decrpm_status st = _dec_private_mode_status(ty, arg);
        Eina_Bool savable = (st == DECRPM_SET) || (st == DECRPM_RESET);
        Eina_Bool is_exempt = EINA_FALSE;
        Eina_Bool in_table = EINA_FALSE;

        for (i = 0; i < EINA_C_ARRAY_LENGTH(exempt); i++)
          if (exempt[i] == arg)
            is_exempt = EINA_TRUE;
        for (i = 0; i < EINA_C_ARRAY_LENGTH(_xtsave_modes); i++)
          if (_xtsave_modes[i] == arg)
            in_table = EINA_TRUE;
        if (!is_exempt && (savable != in_table))
          ERR("mode %i: DECRPM %d, in _xtsave_modes %d", arg, (int)st,
              (int)in_table);
        assert(is_exempt || (savable == in_table));
     }
}

int
tytest_xtsave_modes(void)
{
   static const char * const flips[] = {
      "\x1b[?1;7;25;2004;7727h",
      "\x1b[?5;20;69;2031;7728l",
      "\x1b[?9;1006;1049h",
   };
   size_t i;

   ecore_init();
   tytest_common_init();
   tytest_common_reset();
   _xtsave_modes_check(tytest_termpty_get());
   /* the agreement must hold whatever state the modes are in */
   for (i = 0; i < EINA_C_ARRAY_LENGTH(flips); i++)
     tytest_common_feed(flips[i], strlen(flips[i]));
   _xtsave_modes_check(tytest_termpty_get());
   tytest_common_shutdown();
   ecore_shutdown();
   return 0;
}

int
tytest_tcap_table_sorted(void)
{
   size_t i;

   for (i = 1; i < EINA_C_ARRAY_LENGTH(_termpty_tcaps); i++)
     assert(strcmp(_termpty_tcaps[i - 1].name, _termpty_tcaps[i].name) < 0);
   return 0;
}
#endif
