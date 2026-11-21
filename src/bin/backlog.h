#ifndef TERMINOLOGY_BACKLOG_H_
#define TERMINOLOGY_BACKLOG_H_ 1

#include "termsrv.h"
#include "backlog_store.h"

void termpty_save_register(Termpty *ty);
void termpty_save_unregister(Termpty *ty);

void
termpty_clear_backlog(Termpty *ty);
void
termpty_backlog_free(Termpty *ty);
/* Keep size lines of scrollback, rounded up to whole pages of the store:
 * a running store keeps its page size, and drops its oldest pages at once.
 * 0 frees the store and the ring. A pty with backlog_external_only set has
 * no store: its ring is sized to size once, and keeps that size. */
void
termpty_backlog_size_set(Termpty *ty, size_t size);
/* The backing of the store that the next termpty_backlog_size_set() makes,
 * BACKLOG_STORE_ANON unless set. Call it before the store exists: a store
 * keeps the backing it was made with. */
void
termpty_backlog_store_backing_set(Termpty *ty, BacklogStoreBacking backing);
ssize_t
termpty_backlog_length(Termpty *ty);

/* The bytes the stores of the registered ptys use. */
int64_t
termpty_backlog_memory_get(void);

/* Whether a timer compresses the hidden pages of the stores of the
 * registered ptys, which it does only while some page may need it. */
void
termpty_backlog_maintain_set(Eina_Bool enabled);
/* Some page may need compressing: start the timer again if it stopped. */
void
termpty_backlog_maintain_wake(void);
#if defined(BINARY_TYTEST)
Eina_Bool
termpty_backlog_maintain_armed(void);
#endif

/* Bring the ring up to date with the rows saved into the store since it was
 * last read: what reads the ring through termpty does it already. */
void
termpty_backlog_follow(Termpty *ty);

/* Tells ty how far back, in rows, the terminal is scrolled, after
 * termpty_backscroll_adjust() clamped it: the pages around what is shown
 * are kept mapped, and the others let go of. */
void
termpty_backlog_viewport_set(Termpty *ty, int scroll);

/* Whether the terminal of ty has the focus: while it does, its backlog
 * keeps the newest page mapped, and gets it back at once if it was
 * compressed (see backlog_view_focus_set()). Kept for the views made
 * later, when the scrollback is cleared or resized. */
void
termpty_backlog_focus_set(Termpty *ty, Eina_Bool focus);

/* Point a new newest entry at w cells, of page_id of the store. */
void
termpty_backlog_push(Termpty *ty, Termcell *cells, ssize_t w,
                     uint32_t page_id);
/* Take the newest entry back from the store and the ring. Its cells stay
 * readable until the next row is saved. Returns EINA_FALSE, and changes
 * nothing, if there is no store or the store could not take it back. */
Eina_Bool
termpty_backlog_pop(Termpty *ty);

/* Rows an entry of w cells takes on a screen ty->w wide. */
static inline int
termpty_backlog_entry_rows(const Termpty *ty, size_t w)
{
   return (w == 0) ? 1 : DIV_ROUND_UP(w, ty->w);
}

/* Entries over cells the caller owns, such as a read-only mapping. They have
 * to stay valid and unchanged while an entry points at them, and until the
 * entry is replaced, dropped or the backlog freed: termpty never frees them.
 * cells must not be NULL, even for w == 0, as NULL marks an empty entry. */
void
termpty_backlog_external_push(Termpty *ty, Termcell *cells, ssize_t w);
/* backlog_y is 1 for the newest entry. */
void
termpty_backlog_external_set(Termpty *ty, int backlog_y,
                             Termcell *cells, ssize_t w);
void
termpty_backlog_external_drop_oldest(Termpty *ty, size_t count);
/* Returns how many entries were dropped, fewer than count if the backlog
 * holds fewer. */
size_t
termpty_backlog_external_drop_newest(Termpty *ty, size_t count);

#define BACKLOG_ROW_GET(Ty, Y) \
   (&(Ty)->back[((Ty)->backsize - 1 + (Ty)->backpos - (Y)) % (Ty)->backsize])

#endif
