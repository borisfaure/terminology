#ifndef TERMINOLOGY_TERMIO_H_
#define TERMINOLOGY_TERMIO_H_ 1

#include "config.h"
#include "main.h"
#include "colors.h"
#include "termpty.h"
#if !defined(BINARY_TYFUZZ) && !defined(BINARY_TYTEST)
#include "win.h"
#endif
#include "termiointernals.h"
#include "termsrv_types.h"

/* tymux_name, when set, attaches to that tymux session instead of spawning
 * cmd: a shadow pty mirrors the session's screen and forwards input to it.
 * NULL for a normal terminal, in which case tymux_mode is ignored. */
Evas_Object *termio_add(Evas_Object *parent, Config *config, const char *cmd,
                        Eina_Bool login_shell, const char *cd, int w, int h,
                        Term *term, const char *title, const char *tymux_name,
                        TermSrvAttachMode tymux_mode);

/* Whether obj's pty is a tymux shadow pty currently hijacked by another
 * client. Always EINA_FALSE for a normal terminal or when built without
 * HAVE_TYMUX. */
Eina_Bool termio_tymux_paused_get(const Evas_Object *obj);

/* obj's tymux session name, or NULL for a normal terminal, a terminal
 * whose hand-off is still pending, or a build without HAVE_TYMUX. */
const char *termio_tymux_name_get(const Evas_Object *obj);

/* Composes the title to display for obj given its own title: "[session]
 * title" when obj is attached to a tymux session, NULL otherwise (the
 * caller then keeps using title unchanged). See termtymux_title_compose()
 * for how title is folded in. Returned string is an Eina_Stringshare the
 * caller must release with eina_stringshare_del(). */
Eina_Stringshare *termio_tymux_title_get(const Evas_Object *obj,
                                         const char *title);

Termio *termio_get_from_obj(Evas_Object *obj);
void         termio_win_set(Evas_Object *obj, Evas_Object *win);
void         termio_theme_set(Evas_Object *obj, Evas_Object *theme);
Eina_Bool    termio_selection_exists(const Evas_Object *obj);
void termio_set_selection_text(Evas_Object *obj, Elm_Sel_Type type, const char *text);
void termio_selection_buffer_get_cb(Evas_Object *obj,
                                    Elm_Sel_Type type,
                                    Elm_Sel_Format format,
                                    Elm_Drop_Cb cb,
                                    void *data);
Eina_Bool termio_selection_buffer_exists(const Evas_Object *obj,
                                         Elm_Sel_Type type);
Eina_Bool termio_selection_read_ask(Evas_Object *obj);
void termio_scroll_top_backlog(Evas_Object *obj);
void termio_scroll_delta(Evas_Object *obj, int delta, int by_page);
void termio_scroll_set(Evas_Object *obj, int scroll);
void termio_content_change(Evas_Object *obj, Evas_Coord x, Evas_Coord y, int n);

void
termio_handle_right_click(Evas_Event_Mouse_Down *ev, Termio *sd,
                          int cx, int cy);
void         termio_config_update(Evas_Object *obj);
void         termio_font_update(Evas_Object *obj);
Config      *termio_config_get(const Evas_Object *obj);
Eina_Bool    termio_take_selection(Evas_Object *obj, Elm_Sel_Type);
void         termio_paste_selection(Evas_Object *obj, Elm_Sel_Type);
const char  *termio_link_get(const Evas_Object *obj,
                             Eina_Bool *from_escape_code);
void termio_remove_links(Termio *sd);
void         termio_mouseover_suspend_pushpop(Evas_Object *obj, int dir);
void         termio_event_feed_mouse_in(Evas_Object *obj);
void         termio_size_get(const Evas_Object *obj, int *w, int *h);
void         termio_character_size_get(const Evas_Object *obj, int *w, int *h);
void         termio_window_size_get(const Evas_Object *obj, int *w, int *h);
int          termio_scroll_get(const Evas_Object *obj);
void         termio_font_size_set(Evas_Object *obj, int size);
void         termio_grid_size_set(Evas_Object *obj, int w, int h);
pid_t        termio_pid_get(const Evas_Object *obj);
Eina_Bool    termio_cwd_get(const Evas_Object *obj, char *buf, size_t size);
Evas_Object *termio_textgrid_get(const Evas_Object *obj);
Evas_Object *termio_win_get(const Evas_Object *obj);
Evas_Object *termio_get_cursor(const Evas_Object *obj);
const char  *termio_title_get(const Evas_Object *obj);
const char  *termio_user_title_get(const Evas_Object *obj);
void         termio_user_title_set(Evas_Object *obj, const char *title);
const char  *termio_icon_name_get(const Evas_Object *obj);
void         termio_media_mute_set(Evas_Object *obj, Eina_Bool mute);
void         termio_media_visualize_set(Evas_Object *obj, Eina_Bool visualize);
void         termio_config_set(Evas_Object *obj, Config *config);
void         termio_set_cursor_shape(Evas_Object *obj, Cursor_Shape shape);
Cursor_Shape termio_cursor_shape_get(const Evas_Object *obj);
Config      *termio_config_get(const Evas_Object *obj);
Eina_Bool    termio_file_send_ok(const Evas_Object *obj, const char *file);
void         termio_file_send_cancel(const Evas_Object *obj);
double       termio_file_send_progress_get(const Evas_Object *obj);
Termpty_Progress_State termio_progress_get(const Evas_Object *obj,
                                           int *value);

void
termio_imf_cursor_set(Evas_Object *obj, Ecore_IMF_Context *imf);

Termpty *termio_pty_get(const Evas_Object *obj);
Evas_Object * termio_miniview_get(const Evas_Object *obj);
Term* termio_term_get(const Evas_Object *obj);
Eina_Bool termio_is_focused(const Evas_Object *obj);
Eina_Bool termio_is_in_focused_view(const Evas_Object *obj);
void termio_notification_send(Evas_Object *obj, const char *title,
                              const char *body,
                              Elm_Sys_Notify_Urgency urgency, int timeout_ms);
Evas_Object *termio_bg_get(const Evas_Object *obj);
Eina_Bool termio_bg_is_dark(const Evas_Object *obj);
void termio_color_scheme_changed(Evas_Object *obj);

void termio_key_down(Evas_Object *termio,
                     Evas_Event_Key_Down *ev,
                     Eina_Bool action_handled);
void termio_focus_in(Evas_Object *termio);
void termio_focus_out(Evas_Object *termio);
void termio_smart_update_queue(Termio *sd);
void termio_object_geometry_get(Termio *sd,
                                Evas_Coord *x, Evas_Coord *y,
                                Evas_Coord *w, Evas_Coord *h);
void
termio_sel_set(Termio *sd, Eina_Bool enable);
void
termio_smart_cb_mouse_move_job(void *data);

void
termio_block_activate(Evas_Object *obj, Termblock *blk);
const char *
term_preedit_str_get(Term *term);
void
termio_fg_color_get(const Evas_Object *obj, int *r, int *g, int *b);
void
termio_fg_color_set(Evas_Object *obj, int r, int g, int b);
void
termio_reset_fg_color(Evas_Object *termio);
void
termio_reset_bg_color(Evas_Object *termio);
void
termio_reset_cursor_color(Evas_Object *termio);
void
termio_reset_main_colors(Evas_Object *termio);
Eina_Bool
termio_palette_color_get(const Evas_Object *obj, int idx,
                         int *r, int *g, int *b);
void
termio_palette_color_set(Evas_Object *obj, int idx, int r, int g, int b);
void
termio_palette_color_override_clear(Evas_Object *obj, int idx);
void
termio_palette_reset(Evas_Object *obj);
void
termio_palette_apply(Evas_Object *obj);
#endif
