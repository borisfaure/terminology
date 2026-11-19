#ifndef TERMINOLOGY_BACKLOG_WINDOW_H_
#define TERMINOLOGY_BACKLOG_WINDOW_H_ 1

#include <Eina.h>

/*
 * Which backlog pages a client keeps mapped around the viewport.
 *
 * Keeping a couple of pages on each side hides the fetch latency when the
 * user scrolls while still letting the daemon compress everything else.
 * Releases happen one page further out than fetches, and only after the
 * view has moved by BACKLOG_RELEASE_HYSTERESIS pages, so a slow scroll
 * does not bounce a page between mapped and released.
 */
#define BACKLOG_KEEP_BEHIND        2
#define BACKLOG_KEEP_AHEAD         1
#define BACKLOG_RELEASE_HYSTERESIS 2

/* True when page `index` is close enough to the viewport anchor to stay
 * mapped. */
static inline Eina_Bool
backlog_window_keeps(int index, int anchor)
{
   return index >= anchor - BACKLOG_KEEP_BEHIND &&
          index <= anchor + BACKLOG_KEEP_AHEAD;
}

/* True once the viewport has moved far enough since the last release
 * pass to run another one.  A negative release_anchor means none has run
 * yet. */
static inline Eina_Bool
backlog_window_needs_pass(int anchor, int release_anchor)
{
   if (release_anchor < 0)
     return EINA_TRUE;
   return (anchor > release_anchor ? anchor - release_anchor
                                   : release_anchor - anchor)
          >= BACKLOG_RELEASE_HYSTERESIS;
}

#endif
