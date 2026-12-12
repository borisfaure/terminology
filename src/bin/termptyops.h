#ifndef TERMINOLOGY_TERMPTY_OPS_H_
#define TERMINOLOGY_TERMPTY_OPS_H_ 1

typedef enum tag_Termpty_Clear
{
   TERMPTY_CLR_END = 0,
   TERMPTY_CLR_BEGIN = 1,
   TERMPTY_CLR_ALL = 2
} Termpty_Clear;

void termpty_text_save_top(Termpty *ty, Termcell *cells, ssize_t w_max);
void termpty_cells_copy(Termpty *ty, const Termcell *cells, Termcell *dest, int count);
void termpty_cells_clear(Termpty *ty, Termcell *cells, int count);
void termpty_cells_att_fill_preserve_colors(Termpty *ty, Termcell *cells,
                                       Eina_Unicode codepoint, int count);
void termpty_text_scroll(Termpty *ty);
void termpty_text_scroll_rev(Termpty *ty);
void termpty_text_scroll_lines(Termpty *ty, int n);
void termpty_text_scroll_rev_lines(Termpty *ty, int n);
void termpty_text_scroll_test(Termpty *ty);
void termpty_text_scroll_rev_test(Termpty *ty);
void termpty_text_append(Termpty *ty, const Eina_Unicode *codepoints, int len);
/* Same, for a caller that already scanned the run: 'plain_ascii_len' must not
 * exceed the length of the plain ASCII (0x20..0x7e) run at codepoints[0]. A
 * smaller value is fine, the rest is rescanned. */
void termpty_text_append_known_ascii(Termpty *ty,
                                     const Eina_Unicode *codepoints, int len,
                                     size_t plain_ascii_len);
/* A count no larger than 'count' leaving the same screen and cursor. */
int termpty_text_repeat_count(const Termpty *ty, Eina_Unicode codepoint,
                              int count);
void termpty_clear_line(Termpty *ty, Termpty_Clear mode, int limit);
void termpty_clear_screen(Termpty *ty, Termpty_Clear mode);
void termpty_clear_all(Termpty *ty);
void termpty_reset_att(Termatt *att);
void termpty_reset_state(Termpty *ty);
void termpty_soft_reset_state(Termpty *ty);
/* Forget the OSC 22 pointer shape (back to the default) and fire
 * cb.set_pointer. RIS and leaving the alternate screen do this; DECSTR
 * does not. */
void termpty_pointer_shape_reset(Termpty *ty);

/* kitty keyboard protocol: the flags implemented so far */
#define TERMPTY_KITTY_KBD_SUPPORTED \
   (TERMPTY_KITTY_KBD_DISAMBIGUATE | TERMPTY_KITTY_KBD_REPORT_EVENTS | \
    TERMPTY_KITTY_KBD_REPORT_ALTERNATES | TERMPTY_KITTY_KBD_REPORT_ALL | \
    TERMPTY_KITTY_KBD_REPORT_TEXT)

unsigned int termpty_kitty_kbd_flags_get(const Termpty *ty);
void termpty_kitty_kbd_set(Termpty *ty, unsigned int flags, int mode);
void termpty_kitty_kbd_push(Termpty *ty, unsigned int flags);
void termpty_kitty_kbd_pop(Termpty *ty, unsigned int count);
void termpty_kitty_kbd_reset(Termpty *ty);
void termpty_cursor_copy(Termpty *ty, Eina_Bool save);
void termpty_clear_tabs_on_screen(Termpty *ty);
void termpty_clear_backlog(Termpty *ty);

void termpty_move_cursor(Termpty *ty, int cx, int cy);

#define _term_txt_write(ty, txt) termpty_write(ty, txt, sizeof(txt) - 1)

#define TAB_WIDTH 8u

#define  TAB_SET(ty, col) \
   do { \
        ty->tabs[col / sizeof(unsigned int) / 8] |= \
            1u << (col % (sizeof(unsigned int) * 8)); \
   } while (0)

#define  TAB_UNSET(ty, col) \
   do { \
        ty->tabs[col / sizeof(unsigned int) / 8] &= \
            ~(1u << (col % (sizeof(unsigned int) * 8))); \
   } while (0)

#define  TAB_TEST(ty, col) \
   (ty->tabs[col / sizeof(unsigned int) / 8] & \
    (1u << (col % (sizeof(unsigned int) * 8))))

#endif
