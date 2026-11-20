#ifndef TERMINOLOGY_TERMPTY_H_
#define TERMINOLOGY_TERMPTY_H_ 1

#include "config.h"
#include "media.h"
#include "sb.h"

typedef struct tag_Termcell      Termcell;
typedef struct tag_Termatt       Termatt;
typedef struct tag_Termsave      Termsave;
typedef struct tag_Termblock     Termblock;
typedef struct tag_Termexp       Termexp;
typedef struct tag_Termpty       Termpty;
typedef struct tag_Termlink      Term_Link;
typedef struct tag_TitleIconElem TitleIconElem;

#define COL_DEF        0
#define COL_BLACK      1
#define COL_RED        2
#define COL_GREEN      3
#define COL_YELLOW     4
#define COL_BLUE       5
#define COL_MAGENTA    6
#define COL_CYAN       7
#define COL_WHITE      8
#define COL_INVIS      9

#define COL_INVERSE   10
#define COL_INVERSEBG 11

#define MOUSE_OFF              0
#define MOUSE_X10              1 // Press only
#define MOUSE_NORMAL           2 // Press+release only
#define MOUSE_NORMAL_BTN_MOVE  3 // Press+release+motion while pressed
#define MOUSE_NORMAL_ALL_MOVE  4 // Press+release+all motion

#define MOUSE_EXT_NONE         0
#define MOUSE_EXT_UTF8         1
#define MOUSE_EXT_SGR          2
#define MOUSE_EXT_URXVT        3

// Only for testing purpose
//#define SUPPORT_80_132_COLUMNS 1

#define MOVIE_STATE_PLAY   0
#define MOVIE_STATE_PAUSE  1
#define MOVIE_STATE_STOP   2

#define HL_LINKS_MAX  (1 << 16)

struct tag_Termlink
{
    const char *key;
    const char *url;
    unsigned int refcount;
};




struct tag_Termatt
{
   /* A colour is RGB, 0xRRGGBB, iff fgrgb/bgrgb is set; otherwise fg/bg is
    * a palette index. RGB black (0x000000) is numerically COL_DEF, so any
    * fg/bg comparison against a COL_* constant must also exclude the RGB
    * flag. */
   uint32_t       fg : 24;
   uint32_t       fgrgb : 1;
   uint32_t       bold : 1;
   uint32_t       faint : 1;
   uint32_t       italic : 1;
   uint32_t       dblwidth : 1;
   uint32_t       underline : 1;
   uint32_t       blink : 1; // don't intend to support this currently
   uint32_t       blink2 : 1; // don't intend to support this currently
   uint32_t       bg : 24;
   uint32_t       bgrgb : 1;
   uint32_t       inverse : 1;
   uint32_t       invisible : 1;
   uint32_t       strike : 1;
   uint32_t       fg256 : 1;
   uint32_t       bg256 : 1;
   uint32_t       fgintense : 1;
   uint32_t       bgintense : 1;
   // below used for working out text from selections
   unsigned short autowrapped : 1;
   unsigned short newline : 1;
   unsigned short fraktur : 1;
   unsigned short framed : 1;
   unsigned short encircled : 1;
   unsigned short overlined : 1; // TODO: support it
   unsigned short tab_inserted : 1;
   unsigned short tab_last : 1;
#if defined(SUPPORT_80_132_COLUMNS)
   unsigned short is_80_132_mode_allowed : 1;
   unsigned short bit_padding :  7;
#else
   unsigned short bit_padding : 8;
#endif
   uint16_t       link_id;
};

_Static_assert(sizeof(Termatt) == 12, "Termatt is expected to be 12 bytes");

typedef struct tag_Backlog_Beacon{
    int screen_y;
    int backlog_y;
} Backlog_Beacon;

typedef enum exmod {
     XMOD_KEYBOARD = 0,
     XMOD_CURSOR = 1,
     XMOD_FUNCTIONS= 2,
     XMOD_KEYPAD = 3,
     XMOD_OTHER = 4,
     XMOD_STRING = 5,
     XMOD_MODIFIERS = 6,
     XMOD_SPECIAL = 7,
     XMOD_LAST = 8,
} XMod;

/* longest OSC 52 base64 kept past the OSC buffer, as in ghostty */
#define TERMPTY_OSC52_LONG_MAX (8 * 1024 * 1024)

/* longest terminology escape: twice tysend's largest data packet */
#define TERMPTY_TY_ESCAPE_MAX (128 * 1024)

typedef enum _Termpty_Selection_Read_Answer {
     TERMPTY_SELECTION_READ_DENY = 0,
     TERMPTY_SELECTION_READ_ALLOW = 1,
     TERMPTY_SELECTION_READ_ALLOW_UNTIL_CLOSED = 2,
} Termpty_Selection_Read_Answer;

/* The state of the progress indicator requested by OSC 9;4 (ConEmu).
 * The values match ConEmu's states and tmux's enum progress_bar_state. */
typedef enum tag_Termpty_Progress_State
{
   TERMPTY_PROGRESS_NONE = 0,   /* remove the indicator */
   TERMPTY_PROGRESS_NORMAL = 1, /* set a value */
   TERMPTY_PROGRESS_ERROR,      /* error; keep the value */
   TERMPTY_PROGRESS_INDETERMINATE, /* busy, no value */
   TERMPTY_PROGRESS_PAUSED      /* paused; keep the value */
} Termpty_Progress_State;

typedef struct tag_Term_State {
    Termatt       att;
    unsigned char charset;
    unsigned char charsetch;
    unsigned char chset[4];
    int           top_margin, bottom_margin;
    int           left_margin, right_margin;
    int           had_cr_x, had_cr_y;
    unsigned int  lr_margins : 1;
    unsigned int  restrict_cursor : 1;
    unsigned int  multibyte : 1;
    unsigned int  alt_kp : 1;
    unsigned int  numlock_mode : 1;
    unsigned int  insert : 1;
    unsigned int  appcursor : 1;
    unsigned int  alternate_scroll : 1;
    unsigned int  wrap : 1;
    unsigned int  crlf : 1;
    unsigned int  send_bs : 1;
    unsigned int  kbd_lock : 1;
    unsigned int  reverse : 1;
    unsigned int  no_autorepeat : 1;
    unsigned int  cjk_ambiguous_wide : 1;
    unsigned int  hide_cursor : 1;
    unsigned int  combining_strike : 1;
    unsigned int  sace_rectangular : 1;
    unsigned int  esc_keycode : 1;
    unsigned int  alternate_esc : 1;
    int xmod[XMOD_LAST];
} Term_State;

typedef struct tag_Term_Cursor {
    int cx;
    int cy;
    unsigned char wrapnext : 1;
} Term_Cursor;

/* kitty keyboard protocol, https://sw.kovidgoyal.net/kitty/keyboard-protocol/ */
#define TERMPTY_KITTY_KBD_DISAMBIGUATE       (1 << 0)
#define TERMPTY_KITTY_KBD_REPORT_EVENTS      (1 << 1)
#define TERMPTY_KITTY_KBD_REPORT_ALTERNATES  (1 << 2)
#define TERMPTY_KITTY_KBD_REPORT_ALL         (1 << 3)
#define TERMPTY_KITTY_KBD_REPORT_TEXT        (1 << 4)
#define TERMPTY_KITTY_KBD_STACK_SIZE 8

typedef struct tag_Termpty_Kitty_Kbd
{
   uint8_t flags[TERMPTY_KITTY_KBD_STACK_SIZE];
   uint8_t depth;
} Termpty_Kitty_Kbd;

struct tag_Termpty
{
   Evas_Object *obj;
   Config *config;
   Ecore_Event_Handler *hand_exe_exit;
   Ecore_Fd_Handler *hand_fd;
   struct {
      struct {
         void (*func) (void *data);
         void *data;
      } change, set_title, set_icon, cancel_sel, exited, bell, command,
        progress, program_status, set_pointer;
   } cb;
   struct {
      Ecore_Timer *watchdog;
      Termcell   **shadow_rows;     /* size shadow_h, each entry NULL or malloc'd row copy */
      int          shadow_h;
      int          shadow_w;
      int          shadow_cur_x, shadow_cur_y;
      Eina_Bool    shadow_cur_hidden : 1;
      Eina_Bool    active : 1;
   } sync_output;
   struct {
      const char *icon;
      /* dynamic title set by xterm, keep it in case user don't want a
       * title any more by setting a empty title
       */
      const char *title;
      /* set by user */
      const char *user_title;
      /* working directory reported by the shell through OSC 7 */
      const char *cwd;
      /* pointer shape set through OSC 22, NULL for the default */
      const char *pointer;
   } prop;
   const char *cur_cmd;
   Termcell *screen, *screen2;
   unsigned int *tabs;
   int circular_offset;
   int circular_offset2;
   Eina_Unicode *buf;
   size_t buflen;
   size_t bufsize; /* allocated codepoints of buf */
   Eina_Unicode last_char;
   Eina_Bool buf_have_zero;
   unsigned char oldbuf[4];
   /* The scrollback: ring entries pointing into the store's pages. A pty
    * without a store, such as the shadow pty of a tymux client, holds
    * the entries termpty_backlog_external_*() put in its ring. */
   struct tag_BacklogStore *backlog_store;
   /* the window of mapped pages that the entries point into: owned with
    * the store, set by the client of a tymux session otherwise */
   struct tag_BacklogView *backlog_view;
   Termsave *back;
   size_t backsize, backpos;
   /* the scrollback asked for, in lines, which the store rounds up */
   size_t backlog_scrollback;
   /* this beacon in the backlog tells about the top line in screen
    * coordinates that maps to a line in the backlog */
   Backlog_Beacon backlog_beacon;
   int w, h;
   /* size of one character cell in pixels, 0 until termio reports it */
   int cell_w, cell_h;
   Eina_Bool winsize_pending;
   int fd, slavefd;
   struct ty_sb write_buffer;
   struct {
      Eina_Bool (*func) (void *data, Termpty *ty, const char *input, int len);
      void *data;
   } write_hook;
   struct {
      void (*func) (void *data, Termpty *ty, const Termcell *cells, ssize_t w, Eina_Bool extends);
      void *data;
   } backlog_hook;
   struct {
      int curid;
      Eina_Hash *blocks;
      Eina_Hash *chid_map;
      Eina_List *active;
      Eina_List *expecting;
      unsigned char on : 1;
   } block;
   struct {
      /* start is always the start of the selection
       * so end.y can be < start.y */
      struct {
         int x, y;
      } start, end, orig;
      Eina_Unicode *codepoints;
      time_t last_click;
      unsigned char is_box    : 1;
      unsigned char is_active : 1; // there is a visible selection
      unsigned char makesel   : 1; // selection is being worked on
      unsigned char by_word   : 1;
      unsigned char by_line   : 1;
      unsigned char is_top_to_bottom : 1;
   } selection;
   struct {
      char letters[4]; /* of the OSC 52 query waiting for the user */
      unsigned char allowed : 1;
   } selection_read;
   struct {
      char *data; /* base64 of an OSC 52 set past the OSC buffer */
      size_t len, size;
      char letters[4];
   } osc52_long;
   /* OSC 9;4 progress report: state and, when it has one, its value.
      Kept outside Term_State, which the test checksum covers raw, so
      reporting progress does not shift any existing checksum. */
   struct {
      unsigned char state; /* a Termpty_Progress_State */
      unsigned char value; /* 0-100 */
   } progress;
   /* OSC 7501 program status records, from the least to the most
      recently updated. Kept outside Term_State for the same reason as
      the progress report above. The type lives in termptystatus.h. */
   Eina_Inlist *program_records;
   unsigned short program_records_count;
   Eina_Bool program_status_seen; /* a 7501 report was applied since RIS */
   Term_State termstate;
   Term_Cursor cursor_state;
   Term_Cursor cursor_save[2];
   Termpty_Kitty_Kbd kitty_kbd[2]; /* indexed by altbuf */
   /* Column/row of the cell written by the last text codepoint appended by
    * termpty_text_append(), or -1 when there is none. Used to validate
    * VS16 (U+FE0F) retro-widen: a cursor move that lands anywhere else
    * fails the match automatically, so escape sequences that reposition
    * the cursor (DECSTBM, DECSLRM, DECOM, HT, DECRC, ...) need no explicit
    * invalidation. Kept on Termpty rather than Term_Cursor so DECRC's
    * wholesale cursor_state assignment does not resurrect a stale value.
    * Reset to -1 in termpty_soft_reset_state() (also reached via
    * termpty_reset_state()) and on resize. */
   int vs16_base_x, vs16_base_y;
   int exit_code;
   pid_t pid;
   unsigned int altbuf     : 1;
   unsigned int mouse_mode : 3;
   unsigned int mouse_ext  : 2;
   unsigned int bracketed_paste : 1;
   /* Set by termio.c around a termpty_write() carrying pasted or dropped
    * text, so a tymux write hook can tell that input apart from a single
    * typed key: the native detach chord (Ctrl+b d) must not fire from
    * text a paste happens to contain. */
   unsigned int paste_active : 1;
   unsigned int decoding_error : 1;
   unsigned int focus_reporting : 1;
   unsigned int color_scheme_reporting : 1;
   unsigned int in_band_resize : 1; /* DECSET 2048 */
   /* XTSAVE/XTRESTORE cache, one level; not mode state, so not in Term_State */
   unsigned int saved_mouse_mode : 3;
   unsigned int saved_mouse_ext  : 2;
   unsigned int saved_altbuf     : 1;
   unsigned int osc_skip : 1; /* discarding an OSC too long for the buffer */
   unsigned int osc_skip_esc : 1; /* and the last codepoint was ESC */
   unsigned int dcs_skip : 1; /* discarding a DCS too long for the buffer */
   unsigned int apc_skip : 1; /* inside an APC split across reads */
   unsigned int ty_escape_skip : 1; /* discarding a too long ESC } */
   uint64_t saved_modes; /* one bit per entry of _xtsave_modes[] */
   /* The pty never has a store: its backlog only holds the entries
    * termpty_backlog_external_*() put in it, as in a tymux shadow pty
    * mirroring the daemon's. Once sized, it keeps its size. */
   unsigned int backlog_external_only : 1;
   /* Nothing renders the pty, as in tymuxd: its view keeps only the head
    * mapped, with no window around a viewport. */
   unsigned int backlog_head_only : 1;
   /* how far the scan of the incomplete sequence at the head of buf went */
   unsigned int seq_scanned;
   /* sequences that set decoding_error; a diagnostic, kept across resets */
   unsigned int decoding_errors;
   /* bumped on each palette rewrite (OSC 4); scopes the truecolour cache */
   unsigned int palette_generation;
   struct {
       Term_Link *links;
       uint8_t *bitmap;
       uint32_t size;
   } hl;
   TitleIconElem *title_icon_stack;
   /* OSC 99 notifications still waiting for their last chunk, oldest first */
   Eina_List *notify_pending;
};

struct tag_Termcell
{
   Eina_Unicode   codepoint;
   Termatt        att;
};

_Static_assert(sizeof(Termcell) == 16, "Termcell is expected to be 16 bytes");

/* A line of the scrollback. termpty never frees the cells: they are in a
 * page of the store, or belong to the caller of
 * termpty_backlog_external_push(). */
struct tag_Termsave
{
   unsigned int   gen  : 8;
   unsigned int   w    : 22;
   uint32_t       page_id; /* the store's page holding the cells */
   Termcell       *cells;
};

struct tag_Termblock
{
   Termpty     *pty;
   const char  *path, *link, *chid;
   Evas_Object *obj;
   Eina_List   *cmds;
   int          id;
   Media_Type   type;
   int          refs;
   short        w, h;
   short        x, y;
   unsigned char scale_stretch : 1;
   unsigned char scale_center : 1;
   unsigned char scale_fill : 1;
   unsigned char thumb : 1;
   unsigned char edje : 1;

   unsigned char no_listen : 1;

   unsigned char active : 1;
   unsigned char was_active : 1;
   unsigned char was_active_before : 1;

   unsigned char mov_state : 2;  // movie state marker
};

struct tag_Termexp
{
   Eina_Unicode ch;
   int left, id;
   int x, y, w, h;
};


void       termpty_init(void);
void       termpty_shutdown(void);

Termpty   *termpty_new(const char *cmd, Eina_Bool login_shell, const char *cd,
                       int w, int h, int cell_w, int cell_h,
                       Config *config, const char *title,
                       Ecore_Window window_id);
void       termpty_free(Termpty *ty);
void       termpty_sync_output_reset(Termpty *ty);
/* private — called from termptyesc.c _sync_output_end only */
void       termpty_sync_output_snapshot_free(Termpty *ty);
void       termpty_config_update(Termpty *ty, Config *config);
/* the application rewrote the palette; invalidates the truecolour cache */
void       termpty_palette_changed(Termpty *ty);

/* The cells of row y, negative in the backlog. A backlog row of a pty with
 * a store is read from its page, mapped for it if it was not: the cells are
 * valid until the main loop runs again. */
const Termcell *termpty_cellrow_get(Termpty *ty, int y, ssize_t *wret);
/* The same, to be written to. The writer must not change the link_id of
 * backlog cells: the store counts the references of its pages from the
 * ids it was given. */
Termcell       *termpty_cellrow_get_writeable(Termpty *ty, int y, ssize_t *wret);
Termcell       *termpty_cell_get(Termpty *ty, int y_requested, int x_requested);
ssize_t         termpty_row_length(Termpty *ty, int y);

#define TERMPTY_WRITE_STR(S_) \
   termpty_write(ty, S_, strlen(S_))
void       termpty_write(Termpty *ty, const char *input, int len);
/* Sanitize selection text for a paste into the pty and write it, wrapped in
 * bracketed paste markers when the mode is on. Returns the payload length. */
int        termpty_paste_write(Termpty *ty, const char *s, int len);
/* Bytes queued for the pty that the child has not read yet. */
static inline size_t
termpty_write_buffer_len(const Termpty *ty)
{
   return ty->write_buffer.len;
}

/* Redirect termpty_write() through FUNC instead of the real pty fd.
 * FUNC returns EINA_TRUE when it consumed the write, EINA_FALSE to fall
 * through to the normal pty write buffer. A NULL FUNC clears the hook. */
void       termpty_write_hook_set(Termpty *ty,
                                   Eina_Bool (*func) (void *data, Termpty *ty, const char *input, int len),
                                   void *data);

/* Called every time termpty_text_save_top() saves a row into the backlog,
 * whether it starts a new backlog entry or extends the wrapped entry
 * already at its top. CELLS/W are the row exactly as passed to
 * termpty_text_save_top() (after autowrap marking), not the possibly wider
 * merged Termsave it ends up part of: replaying every call through
 * termpty_text_save_top() again reproduces the same backlog, and each call
 * is at most the screen width wide. EXTENDS tells which of the two it was:
 * EINA_TRUE when the row was merged into the entry already at the top,
 * EINA_FALSE when it started a new entry. Also called once with
 * CELLS == NULL from termpty_clear_backlog(), after the backlog has been
 * emptied: a listener that replayed the previous calls must drop what it
 * built. A NULL FUNC clears the hook. */
void       termpty_backlog_hook_set(Termpty *ty,
                                    void (*func) (void *data, Termpty *ty, const Termcell *cells, ssize_t w, Eina_Bool extends),
                                    void *data);

void       termpty_resize(Termpty *ty, int new_w, int new_h);
/* store the cell size in pixels; the winsize follows on the next resize */
void       termpty_cell_size_set(Termpty *ty, int cell_w, int cell_h);
void       termpty_resize_tabs(Termpty *ty, int old_w, int new_w);
void       termpty_backscroll_adjust(Termpty *ty, int *scroll);

pid_t      termpty_pid_get(const Termpty *ty);
void       termpty_block_free(Termblock *tb);
Termblock *termpty_block_new(Termpty *ty, int w, int h, const char *path, const char *link);
void       termpty_block_insert(Termpty *ty, int ch, Termblock *blk);
static inline int
termpty_block_id_get(const Termcell *cell, int *x, int *y)
{
   int id;

   if (!(cell->codepoint & 0x80000000)) return -1;
   id = (cell->codepoint >> 18) & 0x1fff;
   *x = (cell->codepoint >> 9) & 0x1ff;
   *y = cell->codepoint & 0x1ff;
   return id;
}
Termblock *termpty_block_get(const Termpty *ty, int id);
void       termpty_block_chid_update(Termpty *ty, Termblock *blk);
Termblock *termpty_block_chid_get(const Termpty *ty, const char *chid);

void       termpty_cell_codepoint_att_fill(Termpty *ty, Eina_Unicode codepoint, Termatt att, Termcell *dst, int n);
void       termpty_cells_set_content(Termpty *ty, Termcell *cells,
                          Eina_Unicode codepoint, int count);
void       termpty_screen_swap(Termpty *ty);

ssize_t termpty_line_length(const Termcell *cells, ssize_t nb_cells);

void termpty_handle_buf(Termpty *ty, const Eina_Unicode *codepoints, int len);
void termpty_handle_block_codepoint_overwrite_heavy(Termpty *ty, int oldc, int newc);
/* Gives back count of the references that cells hold on the block id, as
 * overwriting that many of its cells does. */
void termpty_block_refs_release(Termpty *ty, int id, int count);

Term_Link * term_link_new(Termpty *ty);
void term_link_free(Termpty *ty, Term_Link *link);
void term_link_free_if_unused(Termpty *ty, uint16_t link_id);
/* Drops the whole link table once no link is left in it, as after a reset,
 * so that the paths that keep links counted are skipped again. */
void term_link_table_drop_if_empty(Termpty *ty);

/* The link link_id, NULL for none, or for an id the table, dropped since,
 * no longer holds. */
static inline Term_Link *
term_link_get(Termpty *ty, uint16_t link_id)
{
   if (!link_id || (link_id >= ty->hl.size))
     return NULL;
   return &ty->hl.links[link_id];
}

int
termpty_color_class_get(Termpty *ty, const char *key,
                        int *r, int *g, int *b, int *a);
void
termpty_focus_report(Termpty *ty, Eina_Bool focus);
void
termpty_color_scheme_report(Termpty *ty);
void
termpty_color_scheme_notify(Termpty *ty);
/* CSI 48 ; rows ; cols ; height px ; width px t, the size TIOCSWINSZ gets */
void
termpty_size_report(Termpty *ty);
/* ConEmu progress report, OSC 9;4;<state>[;<progress>]. A negative value
 * keeps the current one where the state allows it; see termpty_progress_set().
 * Fires ty->cb.progress on every well-formed report; the caller compares
 * against the state it last showed to detect changes. */
void termpty_progress_set(Termpty *ty, Termpty_Progress_State state,
                          int value);
/* Remove the indicator and forget its value. */
void termpty_progress_reset(Termpty *ty);
void
termpty_selection_read_answer(Termpty *ty,
                              Termpty_Selection_Read_Answer answer);

extern int _termpty_log_dom;

/* Debug logging for the parser. EINA_LOG_DOM_DBG() evaluates its arguments
 * before the level is checked, which is too expensive for the hot paths, so
 * check the level first. */
#if defined(EINA_LOG_LEVEL_MAXIMUM)
/* Compiled out already; a level check would only add a call. */
# define TERMPTY_DBG(...) EINA_LOG_DOM_DBG(_termpty_log_dom, __VA_ARGS__)
#else
# define TERMPTY_DBG(...)                                                     \
   do                                                                         \
     {                                                                        \
        if (EINA_UNLIKELY(eina_log_domain_level_check(_termpty_log_dom,       \
                                                      EINA_LOG_LEVEL_DBG)))   \
          EINA_LOG_DOM_DBG(_termpty_log_dom, __VA_ARGS__);                    \
     }                                                                        \
   while (0)
#endif

#define TERMPTY_SCREEN(Tpty, X, Y) \
  Tpty->screen[X + (((Y + Tpty->circular_offset) % Tpty->h) * Tpty->w)]

#define TERMPTY_RESTRICT_FIELD(Field, Min, Max) \
   do {                                         \
   if (Field >= Max)                            \
     Field = Max - 1;                           \
   else if (Field < Min)                        \
     Field = Min;                               \
   } while (0)

/* Try to trick the compiler into inlining the first test */
#define HANDLE_BLOCK_CODEPOINT_OVERWRITE(Tpty, OLDC, NEWC)                   \
do {                                                                         \
   if (EINA_UNLIKELY((OLDC | NEWC) & 0x80000000))                            \
       termpty_handle_block_codepoint_overwrite_heavy(Tpty, OLDC, NEWC);     \
} while (0)

/* No cell can carry a link id or a bit-31 block codepoint unless one was ever
 * created, so the bookkeeping loop is skippable. block.blocks only ever goes
 * from unset to set; hl.size goes back to 0 only once no cell holds a link
 * id, as term_link_table_drop_if_empty() drops the table. */
#define TERMPTY_CELL_COPY(Tpty, Tsrc, Tdst, N)                               \
do {                                                                         \
   if (EINA_UNLIKELY(((Tpty)->hl.size != 0) || ((Tpty)->block.blocks)))      \
     termpty_cells_copy_refs(Tpty, Tsrc, Tdst, N);                           \
   memcpy(Tdst, Tsrc, N * sizeof(Termcell));                                 \
} while (0)

/* As TERMPTY_CELL_COPY(), for ranges of one row that may overlap */
#define TERMPTY_CELL_MOVE(Tpty, Tsrc, Tdst, N)                               \
do {                                                                         \
   if (EINA_UNLIKELY(((Tpty)->hl.size != 0) || ((Tpty)->block.blocks)))      \
     termpty_cells_move_refs(Tpty, Tsrc, Tdst, N);                           \
   memmove(Tdst, Tsrc, (N) * sizeof(Termcell));                              \
} while (0)


static inline void
term_link_refcount_inc(Termpty *ty, uint16_t link_id, uint16_t count)
{
   Term_Link *link;

   link = &ty->hl.links[link_id];
   link->refcount += count;
}

static inline void
term_link_refcount_dec(Termpty *ty, uint16_t link_id, uint16_t count)
{
   Term_Link *link;

   link = &ty->hl.links[link_id];
   link->refcount -= count;
   if (EINA_UNLIKELY(link->refcount == 0))
     term_link_free(ty, link);
}

/* The link references of n cells copied from src over dst, counted per run
 * of one id: a per-cell update chains every cell on the same refcount. */
static inline void
termpty_cells_link_refs(Termpty *ty, const Termcell *src, const Termcell *dst,
                        int n)
{
   int i, j;

   if (ty->hl.size == 0)
     return;
   for (i = 0; i < n; i = j)
     {
        uint16_t link_id = src[i].att.link_id;

        j = i + 1;
        while ((j < n) && (src[j].att.link_id == link_id))
          j++;
        if (link_id)
          term_link_refcount_inc(ty, link_id, j - i);
     }
   for (i = 0; i < n; i = j)
     {
        uint16_t link_id = dst[i].att.link_id;

        j = i + 1;
        while ((j < n) && (dst[j].att.link_id == link_id))
          j++;
        if (link_id)
          term_link_refcount_dec(ty, link_id, j - i);
     }
}

/* The block and link references of n cells copied from src over dst. */
static inline void
termpty_cells_copy_refs(Termpty *ty, const Termcell *src, const Termcell *dst,
                        int n)
{
   int i;

   if (ty->block.blocks)
     for (i = 0; i < n; i++)
       HANDLE_BLOCK_CODEPOINT_OVERWRITE(ty, dst[i].codepoint, src[i].codepoint);
   termpty_cells_link_refs(ty, src, dst, n);
}

/* Take or give back the block and link references n cells hold, as when
 * cells are copied with memcpy() or freed. */
static inline void
termpty_cells_refs_adjust(Termpty *ty, const Termcell *cells, int n,
                          Eina_Bool take)
{
   int i, j;

   if (ty->block.blocks)
     {
        for (i = 0; i < n; i++)
          {
             if (take)
               HANDLE_BLOCK_CODEPOINT_OVERWRITE(ty, 0, cells[i].codepoint);
             else
               HANDLE_BLOCK_CODEPOINT_OVERWRITE(ty, cells[i].codepoint, 0);
          }
     }
   if (EINA_LIKELY(ty->hl.size == 0))
     return;
   for (i = 0; i < n; i = j)
     {
        uint16_t link_id = cells[i].att.link_id;

        j = i + 1;
        while ((j < n) && (j - i < UINT16_MAX) &&
               (cells[j].att.link_id == link_id))
          j++;
        if (!link_id)
          continue;
        if (take)
          term_link_refcount_inc(ty, link_id, j - i);
        else
          term_link_refcount_dec(ty, link_id, j - i);
     }
}

static inline void
termpty_cells_refs_take(Termpty *ty, const Termcell *cells, int n)
{
   termpty_cells_refs_adjust(ty, cells, n, EINA_TRUE);
}

static inline void
termpty_cells_refs_release(Termpty *ty, const Termcell *cells, int n)
{
   termpty_cells_refs_adjust(ty, cells, n, EINA_FALSE);
}

/* As termpty_cells_copy_refs(), for overlapping ranges: blocks are walked
 * so that a cell gains its new reference before losing its old one. */
static inline void
termpty_cells_move_refs(Termpty *ty, const Termcell *src, const Termcell *dst,
                        int n)
{
   int i;

   if (ty->block.blocks)
     {
        if (dst > src)
          for (i = n - 1; i >= 0; i--)
            HANDLE_BLOCK_CODEPOINT_OVERWRITE(ty, dst[i].codepoint, src[i].codepoint);
        else
          for (i = 0; i < n; i++)
            HANDLE_BLOCK_CODEPOINT_OVERWRITE(ty, dst[i].codepoint, src[i].codepoint);
     }
   termpty_cells_link_refs(ty, src, dst, n);
}

static inline Eina_Bool
term_link_eq(Termpty *ty, Term_Link *hl, uint16_t link_id)
{
    Term_Link *hl2;
    uint16_t hl_id;

    if (link_id == 0)
        return EINA_FALSE;

    hl_id = hl - ty->hl.links;
    if (hl_id == link_id)
        return EINA_TRUE;
    hl2 = &ty->hl.links[link_id];
    if (!hl->key || !hl2->key ||
        strcmp(hl->key, hl2->key) != 0)
        return EINA_FALSE;
    return (strcmp(hl->url, hl2->url) == 0);
}

/* Copy dst[0] over dst[1] to dst[n - 1], doubling the copied span: a
 * per-cell struct assignment loop is compiled into a store-forwarding
 * stall per cell. */
static inline void
termpty_cells_replicate(Termcell *dst, int n)
{
   int done;

   for (done = 1; done < n; done *= 2)
     memcpy(dst + done, dst,
            (size_t)MIN(n - done, done) * sizeof(*dst));
}

static inline void
termpty_cell_fill(Termpty *ty, const Termcell *src, Termcell *dst, int n)
{
   int i;

   /* No hyperlink or block was ever created, so no cell carries a link id
    * or a block codepoint: the bookkeeping below has nothing to do. Same
    * invariant as TERMPTY_CELL_COPY()'s fast path. */
   if (EINA_LIKELY((ty->hl.size == 0) && (ty->block.blocks == NULL)))
     {
        if (src)
          {
             if (n <= 0) return;
             dst[0] = src[0];
             termpty_cells_replicate(dst, n);
          }
        else
          {
             memset(dst, 0, (size_t)n * sizeof(*dst));
          }
        return;
     }

   if (src)
     {
        for (i = 0; i < n; i++)
          {
             HANDLE_BLOCK_CODEPOINT_OVERWRITE(ty, dst[i].codepoint, src[0].codepoint);
             if (EINA_UNLIKELY(dst[i].att.link_id))
               term_link_refcount_dec(ty, dst[i].att.link_id, 1);

             dst[i] = src[0];
          }
        if (src[0].att.link_id)
          term_link_refcount_inc(ty, src[0].att.link_id, n);
     }
   else
     {
        for (i = 0; i < n; i++)
          {
             HANDLE_BLOCK_CODEPOINT_OVERWRITE(ty, dst[i].codepoint, 0);
             if (EINA_UNLIKELY(dst[i].att.link_id))
               term_link_refcount_dec(ty, dst[i].att.link_id, 1);

             memset(&(dst[i]), 0, sizeof(*dst));
          }
     }
}
#endif
