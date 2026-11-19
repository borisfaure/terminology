#if defined(BINARY_TYTEST)

#include <assert.h>

#include "backlog_window.h"
#include "unit_tests.h"

int
tytest_backlog_window(void)
{
   int anchor = 10;

   /* The viewport page and its neighbours stay mapped. */
   assert(backlog_window_keeps(anchor, anchor));
   assert(backlog_window_keeps(anchor - BACKLOG_KEEP_BEHIND, anchor));
   assert(backlog_window_keeps(anchor + BACKLOG_KEEP_AHEAD, anchor));

   /* One page further out is released. */
   assert(!backlog_window_keeps(anchor - BACKLOG_KEEP_BEHIND - 1, anchor));
   assert(!backlog_window_keeps(anchor + BACKLOG_KEEP_AHEAD + 1, anchor));
   assert(!backlog_window_keeps(0, anchor));

   /* Hysteresis: the first pass always runs, then the viewport has to
    * move two pages either way. */
   assert(backlog_window_needs_pass(anchor, -1));
   assert(!backlog_window_needs_pass(anchor, anchor));
   assert(!backlog_window_needs_pass(anchor + 1, anchor));
   assert(backlog_window_needs_pass(anchor + BACKLOG_RELEASE_HYSTERESIS,
                                    anchor));
   assert(!backlog_window_needs_pass(anchor - 1, anchor));
   assert(backlog_window_needs_pass(anchor - BACKLOG_RELEASE_HYSTERESIS,
                                    anchor));

   return 0;
}

#endif
