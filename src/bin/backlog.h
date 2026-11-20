#ifndef TERMINOLOGY_BACKLOG_H_
#define TERMINOLOGY_BACKLOG_H_ 1

void termpty_save_register(Termpty *ty);
void termpty_save_unregister(Termpty *ty);
Termsave *termpty_save_extract(Termsave *ts);
Termsave *termpty_save_new(Termpty *ty, Termsave *ts, int w);
void termpty_save_free(Termpty *ty, Termsave *ts);
Termsave *termpty_save_expand(Termpty *ty, Termsave *ts,
                              Termcell *cells, size_t delta);

void
termpty_clear_backlog(Termpty *ty);
void
termpty_backlog_free(Termpty *ty);
void
termpty_backlog_size_set(Termpty *ty, size_t size);
ssize_t
termpty_backlog_length(Termpty *ty);

int64_t
termpty_backlog_memory_get(void);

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
