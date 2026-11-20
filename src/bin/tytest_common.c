#include "private.h"
#include <stdio.h>
#include <limits.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include <sys/stat.h>
#include <fcntl.h>
#include "private.h"
#include <Elementary.h>
#include "termpty.h"
#include "termptynotify.h"
#include "backlog.h"
#include "termptyops.h"
#include "termptyesc.h"
#include "termiointernals.h"
#include "utf8.h"
#include "simd/simd.h"
#include "tytest_common.h"
#if defined(BINARY_TYTEST)
#include "tytest.h"
#endif
#include "colors.h"
#include <assert.h>

static Config *_config = NULL;
static Termpty _ty;
static Termio _sd = {
     .font = {
          .name = "",
          .size = 10,
          .chw = TY_CH_W,
          .chh = TY_CH_H,
     },
     .grid = {
          .w = TY_W,
          .h = TY_H,
     },
     .sel = {},
     .cursor = {
          .obj = NULL,
          .x = 0,
          .y = 0,
          .shape = CURSOR_SHAPE_BLOCK,
     },
     .mouse = {},
     .link = {},
     .pty = &_ty,
     .config = NULL,
};
static Color _bg = { .r = 131, .g = 132, .b = 133, .a = 134 };
static Color _cursor = { .r = 135, .g = 136, .b = 137, .a = 138 };
/* COL_DEF, the first standard palette entry, like config->colors[0] */
static Color _fg = { .r = 0xaa, .g = 0xaa, .b = 0xaa, .a = 0xff };
static const char *_cursor_shape = "undefined";
static Cursor_Shape _cursor_shape_value = CURSOR_SHAPE_BLOCK;
#if defined(BINARY_TYTEST)
static Evas_Textgrid_Cell *_cells;
#if defined(HAVE_TEXTGRID_RGB)
/* Truecolour side of the textgrid, mirroring EFL: allocated with the grid,
 * returned row by row, and only when enabled. */
static Evas_Textgrid_Truecolor *_tc_cells;
static Eina_Bool _tc_enabled = EINA_TRUE;
#endif

const char *
tytest_cursor_shape_get(void)
{
   return _cursor_shape;
}

Evas_Textgrid_Cell *
tytest_textgrid_cellrow_get(Evas_Object *obj EINA_UNUSED, int y)
{
   assert (y >= 0 && y < _sd.pty->h);
   return &_cells[y * _sd.pty->w];
}

#if defined(HAVE_TEXTGRID_RGB)
void
tytest_textgrid_truecolor_set(Evas_Object *obj EINA_UNUSED, Eina_Bool enabled)
{
   _tc_enabled = enabled;
   if (!enabled)
     {
        free(_tc_cells);
        _tc_cells = NULL;
     }
   else if ((_tc_cells == NULL) && (_sd.grid.w > 0))
     {
        _tc_cells = calloc(_sd.grid.w * _sd.grid.h,
                           sizeof(Evas_Textgrid_Truecolor));
        assert(_tc_cells);
     }
}

Evas_Textgrid_Truecolor *
tytest_textgrid_truecolor_cellrow_get(Evas_Object *obj EINA_UNUSED, int y)
{
   /* termio.c is not in the tytest build, so nothing calls
    * tytest_textgrid_truecolor_set(): allocate lazily, like a caller
    * enabling truecolour right after creating the grid would. */
   if (_tc_enabled && (_tc_cells == NULL) &&
       (_sd.grid.w > 0) && (_sd.grid.h > 0))
     {
        _tc_cells = calloc((size_t)_sd.grid.w * _sd.grid.h,
                           sizeof(Evas_Textgrid_Truecolor));
        assert(_tc_cells);
     }
   if ((!_tc_enabled) || (!_tc_cells))
     return NULL;
   assert (y >= 0 && y < _sd.pty->h);
   return &_tc_cells[y * _sd.pty->w];
}
#endif

#endif

/* resizes left for the fuzzer input being fed, -1 for no limit */
static int _resizes_left = -1;

Eina_Bool
tytest_resize_budget_take(void)
{
   if (_resizes_left == 0)
     return EINA_FALSE;
   if (_resizes_left > 0)
     _resizes_left--;
   return EINA_TRUE;
}

void
tytest_termio_resize(int w, int h)
{
#if defined(BINARY_TYTEST)
   Evas_Textgrid_Cell *cells = realloc(_cells,
                                       w * h * sizeof(Evas_Textgrid_Cell));
   assert (cells);
   _cells = cells;
#if defined(HAVE_TEXTGRID_RGB)
   if (_tc_cells)
     {
        Evas_Textgrid_Truecolor *tcs =
           realloc(_tc_cells, w * h * sizeof(Evas_Textgrid_Truecolor));
        assert (tcs);
        _tc_cells = tcs;
     }
#endif
#endif
   _sd.grid.w = w;
   _sd.grid.h = h;
}

#if defined(BINARY_TYTEST)
/* number of cells passed to evas_object_textgrid_update_add() */
static int _updated_cells;

void
tytest_textgrid_update_add(Evas_Object *obj EINA_UNUSED,
                           int x EINA_UNUSED, int y EINA_UNUSED,
                           int w, int h)
{
   _updated_cells += w * h;
}

int
tytest_textgrid_updated_cells_take(void)
{
   int updated = _updated_cells;

   _updated_cells = 0;
   return updated;
}

Termpty *
tytest_termpty_get(void)
{
   return &_ty;
}
#endif


void
main_config_sync(const Config *config EINA_UNUSED)
{
}

Evas_Object *
termio_get_cursor(const Evas_Object *obj EINA_UNUSED)
{
   return NULL;
}

Termio *
termio_get_from_obj(Evas_Object *obj EINA_UNUSED)
{
   return &_sd;
}

Config *
termio_config_get(const Evas_Object *obj EINA_UNUSED)
{
   return _config;
}

void
termio_take_selection_text(Termio *sd EINA_UNUSED,
                           Elm_Sel_Type type EINA_UNUSED,
                           const char *text EINA_UNUSED)
{
}

void
termio_paste_selection(Evas_Object *obj EINA_UNUSED,
                       Elm_Sel_Type type EINA_UNUSED)
{
}

void
termio_smart_update_queue(Termio *sd EINA_UNUSED)
{
}

void
termio_handle_right_click(Evas_Event_Mouse_Down *ev EINA_UNUSED,
                          Termio *sd EINA_UNUSED,
                          int cx EINA_UNUSED, int cy EINA_UNUSED)
{
}

#if defined(BINARY_TYTEST)
static int _mouse_move_jobs;

int
tytest_mouse_move_jobs_take(void)
{
   int jobs = _mouse_move_jobs;

   _mouse_move_jobs = 0;
   return jobs;
}
#endif

void
termio_smart_cb_mouse_move_job(void *data EINA_UNUSED)
{
#if defined(BINARY_TYTEST)
   _mouse_move_jobs++;
#endif
}

void
miniview_position_offset(const Evas_Object *obj EINA_UNUSED,
                         int by EINA_UNUSED,
                         Eina_Bool sanitize EINA_UNUSED)
{
}

Evas_Object *
term_miniview_get(const Term *term EINA_UNUSED)
{
   return NULL;
}

int
termio_scroll_get(const Evas_Object *obj EINA_UNUSED)
{
   return _sd.scroll;
}

void
termio_size_get(const Evas_Object *obj EINA_UNUSED,
                int *w, int *h)
{
   if (w) *w = _sd.grid.w;
   if (h) *h = _sd.grid.h;
}

/* text area plus a one-pixel frame per side, distinct from the 14;0 reply */
void
termio_window_size_get(const Evas_Object *obj EINA_UNUSED,
                       int *w, int *h)
{
   if (w) *w = 2 * TY_OFFSET_X + _sd.grid.w * _sd.font.chw;
   if (h) *h = 2 * TY_OFFSET_Y + _sd.grid.h * _sd.font.chh;
}

Termpty *
termio_pty_get(const Evas_Object *obj EINA_UNUSED)
{
   return &_ty;
}

Eina_Bool
termio_cwd_get(const Evas_Object *obj EINA_UNUSED,
               char *buf,
               size_t size)
{
   assert (size >= 2);

   buf[0] = '\0';
   buf[1] = '\0';

   return EINA_TRUE;
}

void
termio_sel_set(Termio *sd, Eina_Bool enable)
{
   sd->pty->selection.is_active = enable;
   if (!enable)
     {
        sd->pty->selection.by_word = EINA_FALSE;
        sd->pty->selection.by_line = EINA_FALSE;
        free(sd->pty->selection.codepoints);
        sd->pty->selection.codepoints = NULL;
     }
}
void
termio_object_geometry_get(Termio *sd,
                           Evas_Coord *x, Evas_Coord *y,
                           Evas_Coord *w, Evas_Coord *h)
{
     if (x)
       *x = TY_OFFSET_X;
     if (y)
       *y = TY_OFFSET_Y;
     if (w)
       *w = TY_OFFSET_X + sd->font.chw * sd->grid.w;
     if (h)
       *h = TY_OFFSET_Y + sd->font.chh * sd->grid.h;
}

void
termio_font_size_set(Evas_Object *obj EINA_UNUSED,
                     int size)
{
   _sd.font.size = size;
}

const char *
term_preedit_str_get(Term *term EINA_UNUSED)
{
   return NULL;
}

void
termio_block_activate(Evas_Object *obj EINA_UNUSED,
                      Termblock *blk EINA_UNUSED)
{
}

Eina_Bool
termio_take_selection(Evas_Object *obj,
                      Elm_Sel_Type type EINA_UNUSED)
{
   Termio *sd;
   const char *s;
   size_t len;

   sd = termio_get_from_obj(obj);
   s = termio_internal_get_selection(sd, &len);
   if (s)
     {
        eina_stringshare_del(s);
        return EINA_TRUE;
     }
   return EINA_FALSE;
}

void
termio_remove_links(Termio *sd)
{
   sd->link.string = NULL;
   sd->link.x1 = -1;
   sd->link.y1 = -1;
   sd->link.x2 = -1;
   sd->link.y2 = -1;
   sd->link.suspend = EINA_FALSE;
   sd->link.id = 0;
   sd->link.objs = 0;
}

void
termio_set_cursor_shape(Evas_Object *obj EINA_UNUSED,
                        Cursor_Shape shape)
{
   _cursor_shape_value = shape;
   switch (shape)
     {
      case CURSOR_SHAPE_UNDERLINE:
         _cursor_shape = "underline";
         break;
      case CURSOR_SHAPE_BAR:
         _cursor_shape = "bar";
         break;
      default:
      case CURSOR_SHAPE_BLOCK:
         _cursor_shape = "block";
     }
}

Cursor_Shape
termio_cursor_shape_get(const Evas_Object *obj EINA_UNUSED)
{
   return _cursor_shape_value;
}


Eina_Bool
tytest_edje_object_color_class_get(Evas_Object *termio EINA_UNUSED, const char *key,
                        int *r, int *g, int *b, int *a,
                        int *r1 EINA_UNUSED, int *g1 EINA_UNUSED, int *b1 EINA_UNUSED, int *a1 EINA_UNUSED,
                        int *r2 EINA_UNUSED, int *g2 EINA_UNUSED, int *b2 EINA_UNUSED, int *a2 EINA_UNUSED)
{
   if (strncmp(key, "BG", strlen("BG")) == 0)
     {
        if (r)
          *r = _bg.r;
        if (g)
          *g = _bg.g;
        if (b)
          *b = _bg.b;
        if (a)
          *a = _bg.a;
        return EINA_TRUE;
     }
   if (strncmp(key, "CURSOR", strlen("CURSOR")) == 0)
     {
        if (r)
          *r = _cursor.r;
        if (g)
          *g = _cursor.g;
        if (b)
          *b = _cursor.b;
        if (a)
          *a = _cursor.a;
        return EINA_TRUE;
     }
   return EINA_FALSE;
}

Eina_Bool
tytest_edje_object_color_class_set(Evas_Object *termio EINA_UNUSED, const char *key,
                                 int r, int g, int b, int a,
                                 int r1 EINA_UNUSED, int g1 EINA_UNUSED, int b1 EINA_UNUSED, int a1 EINA_UNUSED,
                                 int r2 EINA_UNUSED, int g2 EINA_UNUSED, int b2 EINA_UNUSED, int a2 EINA_UNUSED)
{
   if (strncmp(key, "BG", strlen("BG")) == 0)
     {
        _bg.r = r;
        _bg.g = g;
        _bg.b = b;
        _bg.a = a;
        return EINA_TRUE;
     }
   if (strncmp(key, "CURSOR", strlen("CURSOR")) == 0)
     {
        _cursor.r = r;
        _cursor.g = g;
        _cursor.b = b;
        _cursor.a = a;
        return EINA_TRUE;
     }
   return EINA_FALSE;
}

void
termio_reset_bg_color(Evas_Object *termio EINA_UNUSED)
{
   _bg.r = 131;
   _bg.g = 132;
   _bg.b = 133;
   _bg.a = 134;
}

void
termio_reset_cursor_color(Evas_Object *termio EINA_UNUSED)
{
   _cursor.r = 135;
   _cursor.g = 136;
   _cursor.b = 137;
   _cursor.a = 138;
}

void
termio_reset_fg_color(Evas_Object *termio EINA_UNUSED)
{
   _fg.r = 0xaa;
   _fg.g = 0xaa;
   _fg.b = 0xaa;
   _fg.a = 0xff;
}

void
termio_fg_color_get(const Evas_Object *obj EINA_UNUSED,
                    int *r, int *g, int *b)
{
   *r = _fg.r;
   *g = _fg.g;
   *b = _fg.b;
}

void
termio_fg_color_set(Evas_Object *obj EINA_UNUSED, int r, int g, int b)
{
   _fg.r = r;
   _fg.g = g;
   _fg.b = b;
   _fg.a = 0xff;
}

void
termio_reset_main_colors(Evas_Object *termio)
{
   termio_reset_bg_color(termio);
   termio_reset_cursor_color(termio);
   termio_reset_fg_color(termio);
}

/* the palette the application sets with OSC 4, on top of the default
 * colours; the real textgrid would hold it, but there is none here */
static Color _palette[256];
static uint32_t _palette_overridden[256 / 32];
static Eina_Bool _palette_ready = EINA_FALSE;

static void
_palette_init_defaults(void)
{
   int i;

   for (i = 0; i < 256; i++)
     colors_256_get(i, &_palette[i].r, &_palette[i].g, &_palette[i].b,
                    &_palette[i].a);
   _palette_ready = EINA_TRUE;
}

Eina_Bool
termio_palette_color_get(const Evas_Object *obj EINA_UNUSED, int idx,
                         int *r, int *g, int *b)
{
   if ((idx < 0) || (idx > 255))
     return EINA_FALSE;
   if (!_palette_ready)
     _palette_init_defaults();
   *r = _palette[idx].r;
   *g = _palette[idx].g;
   *b = _palette[idx].b;
   return EINA_TRUE;
}

void
termio_palette_color_set(Evas_Object *obj EINA_UNUSED, int idx,
                         int r, int g, int b)
{
   if ((idx < 0) || (idx > 255))
     return;
   if (!_palette_ready)
     _palette_init_defaults();
   _palette[idx].r = r;
   _palette[idx].g = g;
   _palette[idx].b = b;
   _palette[idx].a = 0xff;
   _palette_overridden[idx / 32] |= 1u << (idx % 32);
}

/* a scheme rewrite restores the entries the application did not override */
void
termio_palette_apply(Evas_Object *obj EINA_UNUSED)
{
   int i;

   if (!_palette_ready)
     _palette_init_defaults();
   for (i = 0; i < 256; i++)
     {
        if (!(_palette_overridden[i / 32] & (1u << (i % 32))))
          colors_256_get(i, &_palette[i].r, &_palette[i].g, &_palette[i].b,
                         &_palette[i].a);
     }
}

void
termio_palette_color_override_clear(Evas_Object *obj EINA_UNUSED, int idx)
{
   if ((idx < 0) || (idx > 255))
     return;
   _palette_overridden[idx / 32] &= ~(1u << (idx % 32));
}

void
termio_palette_reset(Evas_Object *obj EINA_UNUSED)
{
   memset(_palette_overridden, 0, sizeof(_palette_overridden));
   termio_palette_apply(obj);
}

Eina_Bool
termio_bg_is_dark(const Evas_Object *obj EINA_UNUSED)
{
   return colors_is_dark(_bg.r, _bg.g, _bg.b);
}

Evas_Object *
termio_textgrid_get(const Evas_Object *obj EINA_UNUSED)
{
   return NULL;
}

Evas_Object *
termio_bg_get(const Evas_Object *obj EINA_UNUSED)
{
   return NULL;
}

static char *_sel_primary = NULL;
static char *_sel_clipboard = NULL;

void termio_selection_buffer_get_cb(Evas_Object *obj,
                                    Elm_Sel_Type type,
                                    Elm_Sel_Format format EINA_UNUSED,
                                    Elm_Drop_Cb cb,
                                    void *data)
{
   Elm_Selection_Data ev = {};
   switch (type)
     {
      case ELM_SEL_TYPE_PRIMARY:
         ev.data = _sel_primary;
         break;
      case ELM_SEL_TYPE_CLIPBOARD:
         ev.data = _sel_clipboard;
         break;
      default:
         break;
     }
   /* EFL does not call back when there is nothing to get */
   if (!ev.data)
     return;
   ev.len = strlen(ev.data) + 1;
   cb(data, obj, &ev);
}

/* the test answers through termpty_selection_read_answer() */
Eina_Bool
termio_selection_read_ask(Evas_Object *obj EINA_UNUSED)
{
   return EINA_TRUE;
}

Eina_Bool
termio_selection_buffer_exists(const Evas_Object *obj EINA_UNUSED,
                               Elm_Sel_Type type)
{
   switch (type)
     {
      case ELM_SEL_TYPE_PRIMARY:
         return _sel_primary != NULL;
      case ELM_SEL_TYPE_CLIPBOARD:
         return _sel_clipboard != NULL;
      default:
         return EINA_FALSE;
     }
}

void
termio_set_selection_text(Evas_Object *obj EINA_UNUSED,
                          Elm_Sel_Type type, const char *text)
{
   switch (type)
     {
      case ELM_SEL_TYPE_PRIMARY:
         free(_sel_primary);
         if (text[0])
           _sel_primary = strdup(text);
         else
           _sel_primary = NULL;
         break;
      case ELM_SEL_TYPE_CLIPBOARD:
         free(_sel_clipboard);
         if (text[0])
           _sel_clipboard = strdup(text);
         else
           _sel_clipboard = NULL;
         break;
      default:
         break;
     }
}


#if defined(BINARY_TYTEST)
void
test_textgrid_palette_get(const Evas_Object *obj EINA_UNUSED,
                          Evas_Textgrid_Palette pal,
                          int idx,
                          int *r,
                          int *g,
                          int *b,
                          int *a)
{
   /* The colors_*_get() helpers hand back single bytes: copy them through
    * local unsigned char variables rather than punning the int pointers,
    * which would write the value into the wrong byte on big-endian
    * machines. */
   unsigned char cr = 0, cg = 0, cb = 0, ca = 0;

   if (pal == EVAS_TEXTGRID_PALETTE_EXTENDED)
     {
        /* the live palette, so that OSC 4 sets are seen the way the
         * real textgrid would show them */
        if (!_palette_ready)
          _palette_init_defaults();
        cr = _palette[idx].r;
        cg = _palette[idx].g;
        cb = _palette[idx].b;
        ca = _palette[idx].a;
     }
   else
     {
        int set = idx / 12;
        int col = idx % 12;

        colors_standard_get(set, col, &cr, &cg, &cb, &ca);
     }
   *r = cr;
   *g = cg;
   *b = cb;
   *a = ca;
}
#endif

Eina_Bool
termio_is_focused(const Evas_Object *obj EINA_UNUSED)
{
   return EINA_FALSE;
}

Eina_Bool
termio_is_in_focused_view(const Evas_Object *obj EINA_UNUSED)
{
   return EINA_TRUE;
}

#if defined(HAVE_TYMUX) && !defined(BINARY_TYTEST)
/* tytest links termtymux.c, the other tools only termiointernals.c, which
 * never has a tymux session there */
void
termtymux_viewport_set(TermTymux *ts EINA_UNUSED, int scroll EINA_UNUSED)
{
}
#endif

#if defined(BINARY_TYTEST)
static Eina_Strbuf *_notifications = NULL;
#endif

void
termio_notification_send(Evas_Object *obj EINA_UNUSED,
                         const char *title, const char *body,
                         Elm_Sys_Notify_Urgency urgency, int timeout_ms)
{
#if defined(BINARY_TYTEST)
   if (!_notifications)
     _notifications = eina_strbuf_new();
   eina_strbuf_append_printf(_notifications,
                             "notify urgency=%d timeout=%d title=%s body=%s\n",
                             (int)urgency, timeout_ms,
                             title ? title : "", body ? body : "");
#else
   (void)title; (void)body; (void)urgency; (void)timeout_ms;
#endif
}

#if defined(BINARY_TYTEST)
const char *
tytest_notifications_get(void)
{
   return _notifications ? eina_strbuf_string_get(_notifications) : NULL;
}

void
tytest_notifications_clear(void)
{
   if (_notifications)
     eina_strbuf_reset(_notifications);
}
#endif

static void
_termpty_init(Termpty *ty, Config *config)
{
   memset(ty, '\0', sizeof(*ty));
   ty->config = config;
   ty->w = TY_W;
   ty->h = TY_H;
   ty->cell_w = TY_CH_W;
   ty->cell_h = TY_CH_H;
   ty->backlog_scrollback = TY_BACKSIZE;
   termpty_resize_tabs(ty, 0, ty->w);
   termpty_reset_state(ty);
   ty->screen = calloc(1, sizeof(Termcell) * ty->w * ty->h);
   ty->screen2 = calloc(1, sizeof(Termcell) * ty->w * ty->h);
   assert(ty->screen);
   assert(ty->screen2);
   ty->circular_offset = 0;
   ty->fd = STDIN_FILENO;
   ty->hl.bitmap = calloc(1, HL_LINKS_MAX / 8); /* bit map for 1 << 16 elements */
   assert(ty->hl.bitmap);
   /* Mark id 0 as set */
   ty->hl.bitmap[0] = 1;
   ty->backlog_beacon.backlog_y = 0;
   ty->backlog_beacon.screen_y = 0;
}

/* Scratch buffers for the feed path. Grown on demand and kept between calls so
 * that a benchmark measures the parser rather than the allocator. */
static char *_feed_buf = NULL;
static Eina_Unicode *_feed_codepoint = NULL;
static int _feed_size = 0;

static Eina_Bool
_feed_reserve(int len)
{
   char *buf;
   Eina_Unicode *codepoint;
   int size;

   /* Room for the bytes themselves, a multibyte sequence carried over from the
    * previous chunk, and the NUL that utf8_to_codepoints() expects. */
   size = len + UTF8_CARRY_MAX + 1;
   if (size <= _feed_size) return EINA_TRUE;

   buf = realloc(_feed_buf, size);
   if (!buf) return EINA_FALSE;
   _feed_buf = buf;

   codepoint = realloc(_feed_codepoint, size * sizeof(Eina_Unicode));
   if (!codepoint) return EINA_FALSE;
   _feed_codepoint = codepoint;

   _feed_size = size;
   return EINA_TRUE;
}

/* Feed one chunk of raw pty bytes, exactly as if read() had just returned them.
 * A multibyte sequence left dangling at the end of the chunk is retained and
 * completed by the next call, so callers are free to split the stream anywhere. */
void
tytest_common_feed(const char *data, int datalen)
{
   char *rbuf;
   int i, j, len, consumed;

   if (datalen <= 0) return;
   if (!_feed_reserve(datalen))
     {
        ERR("memerr: cannot grow feed buffer to %d bytes", datalen);
        return;
     }

   rbuf = _feed_buf;
   for (i = 0; i < (int)sizeof(_ty.oldbuf) && _ty.oldbuf[i] & 0x80; i++)
     {
        *rbuf = _ty.oldbuf[i];
        rbuf++;
     }
   memcpy(rbuf, data, datalen);
   len = (rbuf - _feed_buf) + datalen;

   for (i = 0; i < (int)sizeof(_ty.oldbuf); i++)
     _ty.oldbuf[i] = 0;

   _feed_buf[len] = 0;
   // convert UTF8 to codepoint integers
   j = utf8_to_codepoints(_feed_buf, len, _feed_codepoint, &consumed);
   /* Retain a multibyte sequence cut in half by the chunk boundary; it gets put
    * back in front of the next chunk. */
   for (i = 0; (i < len - consumed) && (i < (int)sizeof(_ty.oldbuf)); i++)
     _ty.oldbuf[i] = _feed_buf[consumed + i];
   _feed_codepoint[j] = 0;
   termpty_handle_buf(&_ty, _feed_codepoint, j);
}

/* How much to take from the fd at a time.
 *
 * Adjustable so the suite can replay the same input at different chunk sizes.
 * Feeding one byte at a time is a brutal test of the carry-over logic: every
 * escape sequence and every multibyte character then straddles a boundary, and
 * the result must still be identical to reading in big blocks. */
static int _read_chunk = 4096;

void
tytest_common_set_chunk(int chunk)
{
   if (chunk > 0) _read_chunk = chunk;
}

/* Test case format for the fuzzers: a 3-byte header, then the body.
 *
 * byte 0, low nibble: how the body is split into reads, an index into
 *   _chunk_sizes. 4096 takes several entries because it is what Terminology
 *   really reads; index 12 is "the whole body in one read", which is what a
 *   64-read burst approximates. High nibble: reserved for a SIMD path
 *   switch.
 * byte 1: repeat exponent k: the span from byte 2's offset to the end of
 *   the body is fed 2^(k mod 21) times. A small test case, ESC ] 0 ; once
 *   then A a million times, thereby expands into the megabyte the
 *   buffering paths need, a size mutators do not grow inputs to by
 *   themselves.
 * byte 2: start of the span, as byte * body_len / 256.
 *
 * The header is three plain bytes, so CmpLog and the mutators reach every
 * value. Seeds from the escape-codes runs carry 0x07 0x00 0x00: 4096-byte
 * reads, no repeat. The persistent and one-shot fuzzers share the format,
 * so a crash file replays through the non-persistent build as-is. */

static const int _chunk_sizes[16] = {
   1, 2, 3, 7, 64, 1024, 4095, 4096, 4097, 8192, 65536, 262144,
   0 /* whole body in one read */, 4096, 4096, 4096
};

/* The expanded stream. Grown once and kept across persistent iterations:
 * expanding into a fresh allocation per input would put the allocator back
 * on the fuzzer's critical path. */
static char *_stream = NULL;
static int _stream_len = 0;

/* Expand data (header + body) into the _stream buffer. */
static void
_stream_expand(const unsigned char *data, int len)
{
   const char *body = (const char *)data + TY_FUZZ_HEADER_SIZE;
   int body_len = len - TY_FUZZ_HEADER_SIZE;
   int start = ((int)data[2] * body_len) / 256;
   int span_len = body_len - start;
   int repeat = 1 << (data[1] % 21);
   int stream_len, i, room;

   if (_stream == NULL)
     {
        _stream = malloc(TY_FUZZ_STREAM_MAX + 1);
        assert(_stream);
     }

   memcpy(_stream, body, start);
   stream_len = start;
   for (i = 0; (i < repeat) && (stream_len < TY_FUZZ_STREAM_MAX); i++)
     {
        int add = span_len;

        room = TY_FUZZ_STREAM_MAX - stream_len;
        if (add > room) add = room;
        memcpy(_stream + stream_len, body + start, add);
        stream_len += add;
     }
   _stream_len = stream_len;
}

/* Feed one fuzzing test case: expand the header'd body, then hand it to the
 * parser in the reads the header asks for. */
void
tytest_common_feed_input(const unsigned char *data, int len)
{
   int chunk;

   if (len <= TY_FUZZ_HEADER_SIZE) return;

   _resizes_left = TY_FUZZ_RESIZE_MAX;
   _stream_expand(data, len);
   if (_stream_len <= 0) return;

   chunk = _chunk_sizes[data[0] & 0x0f];
   tytest_common_feed_chunked(_stream, _stream_len, chunk);
}

#if defined(BINARY_TYTEST)
/* The expanded stream, for the fuzz-header unit test. */
const char *
tytest_common_stream_get(int *len)
{
   if (len) *len = _stream_len;
   return _stream;
}
#endif

/* Feed len bytes in chunks of chunk bytes, as if read() kept returning that
 * size. chunk <= 0 hands everything over in one call, which is what a burst
 * of up to 64 reads in one wakeup approximates. */
void
tytest_common_feed_chunked(const char *data, int len, int chunk)
{
   int i;

   if (chunk <= 0)
     {
        tytest_common_feed(data, len);
        return;
     }
   for (i = 0; i < len; i += chunk)
     tytest_common_feed(data + i, MIN(chunk, len - i));
}

void
tytest_common_main_loop(void)
{
   char *buf;
   int len;

   /* Sized to the whole read: a chunk larger than 4096 is the point, not the
    * exception -- _handle_read() reads 4096 bytes per read() and the buffer
    * must let --chunk explore beyond it. */
   buf = malloc(_read_chunk);
   assert(buf);

   do
     {
        len = read(_ty.fd, buf, _read_chunk);
        if (len < 0 && errno != EAGAIN)
          {
             ERR("error while reading from tty slave fd");
             break;
          }
        if (len <= 0) break;

        tytest_common_feed(buf, len);
     }
   while (1);
   free(buf);
}

/* Restore every piece of state the parser reaches through the termio_* stubs,
 * outside the Termpty: the palette OSC 4 overrides, the colours OSC 10/11/12
 * set, DECSCUSR's shape and OSC 52's selections. tytest_common_init() starts
 * from this state, so tytest_common_reset() ends there too and one fed input
 * cannot colour the next. */
static void
_termio_state_reset(void)
{
   termio_reset_main_colors(NULL);
   termio_palette_reset(NULL);
   termio_remove_links(&_sd);
   _cursor_shape = "undefined";
   _cursor_shape_value = CURSOR_SHAPE_BLOCK;
   free(_sel_primary);
   _sel_primary = NULL;
   free(_sel_clipboard);
   _sel_clipboard = NULL;
#if defined(BINARY_TYTEST)
   tytest_notifications_clear();
#endif
}

void
tytest_common_init(void)
{
   simd_init();
   _resizes_left = -1;
   _config = config_new();
   _config->selection_escapes_read = SELECTION_READ_ALWAYS;
   _sd.config = _config;
   _termpty_init(&_ty, _config);
   _termio_state_reset();
#if defined(BINARY_TYTEST)
   _cells = calloc(TY_H * TY_W, sizeof(Evas_Textgrid_Cell));
   assert(_cells != NULL);
#endif
}

/* Free what _termpty_init() and the feeds allocated in the shared Termpty.
 *
 * This must NOT be termpty_free(): after _termpty_init()'s memset, ty->pid is
 * 0, and termpty_free() would kill(0, SIGHUP) - the whole process group, the
 * fuzzer included - and close ty->fd. It also frees the Termpty itself, which
 * is a static of this module. Free by hand instead, in termpty_free()'s
 * order. termpty_save_unregister() is skipped on purpose: _termpty_init()
 * never registered the pty, unlike termpty_init() which only serves the real
 * binary. */
static void
_termpty_release(Termpty *ty)
{
   Termexp *ex;

   termpty_notify_free(ty);
   free(ty->osc52_long.data);
   EINA_LIST_FREE(ty->block.expecting, ex) free(ex);
   if (ty->block.blocks) eina_hash_free(ty->block.blocks);
   /* so that the backlog, freed below, has no block left to release */
   ty->block.blocks = NULL;
   if (ty->block.chid_map) eina_hash_free(ty->block.chid_map);
   if (ty->block.active) eina_list_free(ty->block.active);
   termpty_sync_output_reset(ty);
   termpty_title_icon_stack_free(ty);
   eina_stringshare_del(ty->prop.title);
   eina_stringshare_del(ty->prop.user_title);
   eina_stringshare_del(ty->prop.icon);
   eina_stringshare_del(ty->prop.cwd);
   eina_stringshare_del(ty->prop.pointer);
   termpty_backlog_free(ty);
   free(ty->screen);
   free(ty->screen2);
   if (ty->hl.links)
     {
        uint32_t i;

        for (i = 0; i < ty->hl.size; i++)
          term_link_free(ty, ty->hl.links + i);
        free(ty->hl.links);
     }
   free(ty->hl.bitmap);
   free(ty->buf);
   free(ty->tabs);
   ty_sb_free(&ty->write_buffer);
}

/* Bring the shared Termpty back to the state tytest_common_init() leaves it
 * in, keeping ty->fd: a fuzzing loop must pay for the parser's work, not for
 * execve() and eina_init() per input. */
void
tytest_common_reset(void)
{
   _termpty_release(&_ty);
   _termpty_init(&_ty, _config);
   _termio_state_reset();
   tytest_termio_resize(TY_W, TY_H);
}

void
tytest_common_scrollback_set(size_t lines)
{
   /* through none: a resized scrollback keeps the rows it holds */
   termpty_backlog_size_set(&_ty, 0);
   termpty_backlog_size_set(&_ty, lines);
}

void
tytest_common_shutdown(void)
{
   _termpty_release(&_ty);
   free(_feed_buf);
   _feed_buf = NULL;
   free(_stream);
   _stream = NULL;
   free(_feed_codepoint);
   _feed_codepoint = NULL;
   _feed_size = 0;
   config_del(_config);
#if defined(BINARY_TYTEST)
   free(_cells);
   if (_notifications)
     {
        eina_strbuf_free(_notifications);
        _notifications = NULL;
     }
#endif
}

void
tytest_common_set_fd(int fd)
{
   _ty.fd = fd;
   assert(_ty.fd >= 0);
}

/* dummy unit test */
int
tytest_dummy(void)
{
   return 0;
}
