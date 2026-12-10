#ifndef TERMINOLOGY_TERMPTY_ESC_H_
#define TERMINOLOGY_TERMPTY_ESC_H_ 1

int termpty_handle_seq(Termpty *ty, const Eina_Unicode *c, const Eina_Unicode *ce);
const char * EINA_PURE termptyesc_safechar(const unsigned int c);
void termpty_title_icon_stack_free(Termpty *ty);
/* restart the XTSAVE/XTRESTORE cache from the mode defaults; called from
 * termpty_reset_state() so init and RIS both do it */
void termpty_xtsave_reset(Termpty *ty);

#endif
