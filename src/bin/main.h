#ifndef TERMINOLOGY_MAIN_H_
#define TERMINOLOGY_MAIN_H_ 1

#include "config.h"
/* EFL-free (see its own header comment), so safe to include here even in
 * a build without HAVE_TYMUX, just for the TermSrvAttachMode type below. */
#include "termsrv.h"

Config * main_config_get(void);
void main_new(Evas_Object *term);
void main_new_with_dir(Evas_Object *win, Evas_Object *term, const char *wdir);
/* See win.c's main_new_tymux(). */
void main_new_tymux(Evas_Object *term, const char *tymux_name,
                    TermSrvAttachMode tymux_mode);
void main_split_h(Evas_Object *win, Evas_Object *term, const char *cmd);
void main_split_v(Evas_Object *win, Evas_Object *term, const char *cmd);
void term_close(Evas_Object *win, Evas_Object *term,
                Eina_Bool hold_if_requested);

void main_media_update(const Config *config);
void main_media_mute_update(const Config *config);
void main_media_visualize_update(const Config *config);
void main_config_sync(const Config *config);

void change_theme(Evas_Object *win, Config *config);
#endif
