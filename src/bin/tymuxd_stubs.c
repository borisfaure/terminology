/* The pty code calls back into the termio widget, which tymuxd does not
 * have: ty->obj is always NULL there. These take its place. */

#include "private.h"
#include <Elementary.h>
#include "config.h"
#include "colors.h"
#include "termio.h"
#include "termptynotify.h"

/* The build of tymuxd renames evas_object_textgrid_palette_get() to this:
 * give the default palette. */
void
tymuxd_textgrid_palette_get(const Evas_Object *obj EINA_UNUSED,
                            Evas_Textgrid_Palette pal, int idx,
                            int *r, int *g, int *b, int *a)
{
   unsigned char cr, cg, cb, ca;

   if (pal == EVAS_TEXTGRID_PALETTE_EXTENDED)
     colors_256_get(idx, &cr, &cg, &cb, &ca);
   else
     colors_standard_get(idx / 12, idx % 12, &cr, &cg, &cb, &ca);
   if (r) *r = cr;
   if (g) *g = cg;
   if (b) *b = cb;
   if (a) *a = ca;
}

/* The config is only read here: there is no window to tell about a save. */
void
main_config_sync(const Config *config EINA_UNUSED)
{
}

void
termio_scroll(Evas_Object *obj EINA_UNUSED, int direction EINA_UNUSED,
              int start_y EINA_UNUSED, int end_y EINA_UNUSED)
{
}

/* Terminology's own escape sequences drive the widget: turn them off. */
Config *
termio_config_get(const Evas_Object *obj EINA_UNUSED)
{
   static Config config;

   return &config;
}

Evas_Object *
termio_textgrid_get(const Evas_Object *obj EINA_UNUSED)
{
   return NULL;
}

/* No window in a headless daemon: CSI 14;2 t reports 0x0. */
void
termio_window_size_get(const Evas_Object *obj EINA_UNUSED, int *w, int *h)
{
   if (w) *w = 0;
   if (h) *h = 0;
}

/* The parser only hands these to edje_object_color_class_get() and
 * edje_object_color_class_set(), which the build of tymuxd renames to the
 * functions below: any non-NULL pointer does. */
static char _color_holder;

Evas_Object *
termio_bg_get(const Evas_Object *obj EINA_UNUSED)
{
   return (Evas_Object *)&_color_holder;
}

Evas_Object *
termio_get_cursor(const Evas_Object *obj EINA_UNUSED)
{
   return (Evas_Object *)&_color_holder;
}

/* The colors of the default theme (data/themes/default/colors.edc). */
Eina_Bool
tymuxd_edje_object_color_class_get(const Evas_Object *obj EINA_UNUSED,
                                   const char *color_class,
                                   int *r, int *g, int *b, int *a,
                                   int *r2 EINA_UNUSED, int *g2 EINA_UNUSED,
                                   int *b2 EINA_UNUSED, int *a2 EINA_UNUSED,
                                   int *r3 EINA_UNUSED, int *g3 EINA_UNUSED,
                                   int *b3 EINA_UNUSED, int *a3 EINA_UNUSED)
{
   int gray;

   if (!strcmp(color_class, "BG"))
     gray = 32;
   else if (!strcmp(color_class, "CURSOR"))
     gray = 255;
   else
     return EINA_FALSE;
   if (r) *r = gray;
   if (g) *g = gray;
   if (b) *b = gray;
   if (a) *a = 255;
   return EINA_TRUE;
}

Eina_Bool
tymuxd_edje_object_color_class_set(Evas_Object *obj EINA_UNUSED,
                                   const char *color_class EINA_UNUSED,
                                   int r EINA_UNUSED, int g EINA_UNUSED,
                                   int b EINA_UNUSED, int a EINA_UNUSED,
                                   int r2 EINA_UNUSED, int g2 EINA_UNUSED,
                                   int b2 EINA_UNUSED, int a2 EINA_UNUSED,
                                   int r3 EINA_UNUSED, int g3 EINA_UNUSED,
                                   int b3 EINA_UNUSED, int a3 EINA_UNUSED)
{
   return EINA_TRUE;
}

void
termio_set_cursor_shape(Evas_Object *obj EINA_UNUSED,
                        Cursor_Shape shape EINA_UNUSED)
{
}

void
termio_font_size_set(Evas_Object *obj EINA_UNUSED, int size EINA_UNUSED)
{
}

void
termio_reset_main_colors(Evas_Object *termio EINA_UNUSED)
{
}

Eina_Bool
termio_is_focused(const Evas_Object *obj EINA_UNUSED)
{
   return EINA_FALSE;
}

void
termio_set_selection_text(Evas_Object *obj EINA_UNUSED,
                          Elm_Sel_Type type EINA_UNUSED,
                          const char *text EINA_UNUSED)
{
}

void
termio_selection_buffer_get_cb(Evas_Object *obj EINA_UNUSED,
                               Elm_Sel_Type type EINA_UNUSED,
                               Elm_Sel_Format format EINA_UNUSED,
                               Elm_Drop_Cb cb EINA_UNUSED,
                               void *data EINA_UNUSED)
{
}

Cursor_Shape
termio_cursor_shape_get(const Evas_Object *obj EINA_UNUSED)
{
   return CURSOR_SHAPE_BLOCK;
}

Eina_Bool
termio_bg_is_dark(const Evas_Object *obj EINA_UNUSED)
{
   return EINA_TRUE;
}

void
termio_fg_color_get(const Evas_Object *obj EINA_UNUSED,
                    int *r, int *g, int *b)
{
   *r = 0xaa;
   *g = 0xaa;
   *b = 0xaa;
}

void
termio_fg_color_set(Evas_Object *obj EINA_UNUSED,
                    int r EINA_UNUSED, int g EINA_UNUSED, int b EINA_UNUSED)
{
}

void
termio_reset_fg_color(Evas_Object *termio EINA_UNUSED)
{
}

void
termio_reset_bg_color(Evas_Object *termio EINA_UNUSED)
{
}

void
termio_reset_cursor_color(Evas_Object *termio EINA_UNUSED)
{
}

Eina_Bool
termio_palette_color_get(const Evas_Object *obj EINA_UNUSED, int idx,
                         int *r, int *g, int *b)
{
   unsigned char cr, cg, cb, ca;

   if ((idx < 0) || (idx > 255))
     return EINA_FALSE;
   colors_256_get(idx, &cr, &cg, &cb, &ca);
   *r = cr;
   *g = cg;
   *b = cb;
   return EINA_TRUE;
}

void
termio_palette_color_set(Evas_Object *obj EINA_UNUSED, int idx EINA_UNUSED,
                         int r EINA_UNUSED, int g EINA_UNUSED,
                         int b EINA_UNUSED)
{
}

void
termio_palette_color_override_clear(Evas_Object *obj EINA_UNUSED,
                                    int idx EINA_UNUSED)
{
}

void
termio_palette_apply(Evas_Object *obj EINA_UNUSED)
{
}

void
termio_palette_reset(Evas_Object *obj EINA_UNUSED)
{
}

Eina_Bool
termio_selection_buffer_exists(const Evas_Object *obj EINA_UNUSED,
                               Elm_Sel_Type type EINA_UNUSED)
{
   return EINA_FALSE;
}

Eina_Bool
termio_selection_read_ask(Evas_Object *obj EINA_UNUSED)
{
   return EINA_FALSE;
}

/* Notifications are off in the zeroed Config, and Elementary's
 * sys_notify has no place in the daemon: drop them, queries included,
 * as Terminology does when notification_escapes is 0. */
void
termpty_notify_osc99(Termpty *ty EINA_UNUSED, const char *s EINA_UNUSED,
                     size_t len EINA_UNUSED, Eina_Bool bel EINA_UNUSED)
{
}

void
termpty_notify_show(Termpty *ty EINA_UNUSED, const char *title EINA_UNUSED,
                    const char *body EINA_UNUSED, int urgency EINA_UNUSED,
                    int timeout_ms EINA_UNUSED, int occasion EINA_UNUSED)
{
}

void
termpty_notify_free(Termpty *ty EINA_UNUSED)
{
}
