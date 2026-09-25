#ifndef TERMINOLOGY_TERMIOINTERNALS_H_
#define TERMINOLOGY_TERMIOINTERNALS_H_ 1

#ifdef HAVE_TYMUX
#include "termtymux.h"
#endif

#if defined(BINARY_TYFUZZ) || defined(BINARY_TYTEST)
typedef void Term;
#endif

/* textgrid cells only gained an overline field in efl 1.29 */
#ifdef HAVE_TEXTGRID_OVERLINE
# define TC_OVERLINE_SET(_tc, _v) ((_tc).overline = (_v))
# define TC_OVERLINE_DIFFERS(_tc, _v) ((_tc).overline != (_v))
#else
# define TC_OVERLINE_SET(_tc, _v) ((void)0)
# define TC_OVERLINE_DIFFERS(_tc, _v) (0)
#endif

/* textgrid cells only gained truecolour in efl 1.29; _tr is the row's
 * Evas_Textgrid_Truecolor array, NULL when unavailable */
#ifdef HAVE_TEXTGRID_RGB
# define TC_TRUECOLOR_CLEAR(_tc, _tr, _x)            \
   do                                                \
     {                                               \
        (_tc).fg_truecolor = 0;                      \
        (_tc).bg_truecolor = 0;                      \
        if (_tr)                                     \
          memset(&(_tr)[_x], 0, sizeof((_tr)[_x]));  \
     }                                               \
   while (0)
# define TC_TRUECOLOR_IS_SET(_tc) ((_tc).fg_truecolor || (_tc).bg_truecolor)
#else
# define TC_TRUECOLOR_CLEAR(_tc, _tr, _x) ((void)0)
# define TC_TRUECOLOR_IS_SET(_tc) (0)
#endif

typedef struct tag_Termio Termio;

struct tag_Termio
{
   Evas_Object_Smart_Clipped_Data __clipped_data;
   struct {
      const char *name;
      int size;
      int chw, chh;
   } font;
   struct {
      int w, h;
      Evas_Object *obj;
   } grid;
   struct {
        Evas_Object *top, *bottom, *theme;
   } sel;
   struct {
      Evas_Object *obj;
      int x, y;
      Cursor_Shape shape;
      Ecore_Timer *blink_timer;
      double last_key;
      Eina_Bool force : 1;
      Eina_Bool blink_expired : 1;
   } cursor;
   struct {
      int cx, cy;
      int button;
   } mouse;
   struct {
      const char *string;
      int x1, y1, x2, y2;
      Eina_Bool is_color;
      int suspend;
      uint16_t id;
      Eina_List *objs;
      struct {
           uint8_t r;
           uint8_t g;
           uint8_t b;
           uint8_t a;
      } color;
      struct {
         Evas_Object *dndobj;
         Evas_Coord x, y;
         unsigned char down : 1;
         unsigned char dnd : 1;
         unsigned char dndobjdel : 1;
      } down;
   } link;
   struct {
      const char *file;
      FILE *f;
      double progress;
      unsigned long long total, size;
      Eina_Bool active : 1;
   } sendfile;
   struct {
      unsigned char state; /* a Termpty_Progress_State, as last shown */
      unsigned char value;
   } progress;
   Ecore_Timer *progress_stale_timer;
   struct {
        int r;
        int g;
        int b;
        int a;
   } saved_bg, saved_fg, saved_cursor;
   /* palette colours set by the application with OSC 4, re-applied when
    * the scheme is re-written */
   struct {
      Color colors[256];
      uint32_t overridden[256 / 32];
   } palette;
   Evas_Object *ctxpopup;
   int zoom_fontsize_start;
   int scroll;
   int font_size_scale;
   Evas_Object *self;
   Evas_Object *event;
   Term *term;

   Termpty *pty;
#ifdef HAVE_TYMUX
   TermTymux *tymux; /* set when pty is a shadow pty mirroring a tymux session */
   const char *tymux_pending;      /* eina_stringshare; deferred switch target */
   TermSrvAttachMode tymux_pending_mode;
   Ecore_Job *tymux_switch_job;
   const char *tymux_newtab_pending; /* eina_stringshare; deferred new-tab target */
   TermSrvAttachMode tymux_newtab_pending_mode;
   Ecore_Job *tymux_newtab_job;
   /* Set only while sd->tymux replaced a local shell (the escape hand-off,
    * _termio_tymux_switch_job()): tymux_launch_cwd is that shell's cwd,
    * snapshotted before its pty was freed, so leaving the session can
    * start a fresh shell right back where the user was. Unset for a
    * terminal created directly on a session (termio_add()'s tymux_name,
    * or a new tab), which has no such shell to return to. */
   Eina_Bool tymux_switched_in;
   const char *tymux_launch_cwd; /* eina_stringshare */
#endif
   Ecore_Animator *anim;
   Ecore_Timer *delayed_size_timer;
   Ecore_Timer *link_do_timer;
   Ecore_Timer *mouse_selection_scroll_timer;
   double mouse_selection_scroll_start;
   double mouse_selection_scroll_accum;
   int mouse_selection_scroll_cells;
   Ecore_Job *mouse_move_job;
   Ecore_Timer *mouseover_delay;
   Evas_Object *win, *theme, *glayer;
   Ecore_Timer *paste_sel_timeout_timer;
   Elm_Sel_Type paste_sel_type;
   Config *config;
   const char *sel_str;
   Eina_List *cur_chids;
   Ecore_Job *sel_reset_job;
   double set_sel_at;
   Elm_Sel_Type sel_type;
   unsigned char jump_on_change : 1;
   unsigned char jump_on_keypress : 1;
   unsigned char have_sel : 1;
   unsigned char noreqsize : 1;
   unsigned char didclick : 1;
   unsigned char moved : 1;
   unsigned char bottom_right : 1;
   unsigned char top_left : 1;
   unsigned char reset_sel : 1;
   unsigned char cb_added : 1;
   double gesture_zoom_start_size;
};

typedef struct tag_Termio_Modifiers Termio_Modifiers;
struct tag_Termio_Modifiers
{
   unsigned char alt              : 1;
   unsigned char shift            : 1;
   unsigned char ctrl             : 1;
   unsigned char super            : 1;
   unsigned char meta             : 1;
   unsigned char hyper            : 1;
   unsigned char iso_level3_shift : 1;
   unsigned char altgr            : 1;
};


#define INT_SWAP(_a, _b) do {    \
    int _swap = _a; _a = _b; _b = _swap; \
} while (0)



void
termio_internal_mouse_down(Termio *sd,
                           Evas_Event_Mouse_Down *ev,
                           Termio_Modifiers modifiers);

void
termio_internal_mouse_up(Termio *sd,
                         Evas_Event_Mouse_Up *ev,
                         Termio_Modifiers modifiers);
void
termio_internal_mouse_move(Termio *sd,
                           Evas_Event_Mouse_Move *ev,
                           Termio_Modifiers modifiers);
void
termio_internal_mouse_wheel(Termio *sd,
                           Evas_Event_Mouse_Wheel *ev,
                           Termio_Modifiers modifiers);

void
termio_selection_dbl_fix(Termio *sd);
void
termio_selection_get(Termio *sd,
                     int c1x, int c1y, int c2x, int c2y,
                     struct ty_sb *sb,
                     Eina_Bool rtrim);
void
termio_scroll(Evas_Object *obj, int direction, int start_y, int end_y);
void
termio_cursor_to_xy(Termio *sd, Evas_Coord x, Evas_Coord y,
                    int *cx, int *cy);
void
termio_internal_render(Termio *sd,
                       Evas_Coord ox, Evas_Coord oy,
                       int *preedit_xp, int *preedit_yp);
const char *
termio_internal_get_selection(Termio *sd, size_t *lenp);
/* Fills signals[] with what to emit to the cursor on a focus change,
 * returns how many. */
int
termio_cursor_focus_signals_get(Eina_Bool focused, Eina_Bool blink,
                                Eina_Bool focus_visuals,
                                const char *signals[2]);
/* Seconds the cursor keeps blinking, since_key seconds after the last key
 * press: 0 once it must stop, negative when timeout is 0, blinking
 * forever. */
double
termio_cursor_blink_left(int timeout, double since_key);
#endif
