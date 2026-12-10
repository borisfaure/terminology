#!/bin/sh

# CSI ? Pm s / CSI ? Pm r are XTSAVE / XTRESTORE, not SCOSC / DECSTBM /
# DECSLRM: the '?' must keep them from running as those.
# https://invisible-island.net/xterm/ctlseqs/ctlseqs.html

# scroll region 5-10, then XTRESTORE 1049 and XTRESTORE 2;20 must not
# touch the margins
printf '\033[5;10r'
printf '\033[?1049r'
printf '\033[?2;20r'

# cursor to 5;5, XTSAVE 1049 (was read as SCOSC), move to 1;1, SCORC:
# the cursor must stay at 1;1, the saved cursor was not overwritten
printf '\033[5;5H'
printf '\033[?1049s'
printf '\033[1;1H'
printf '\033[u'

# left/right margins 5-10, XTSAVE 2004 (was read as DECSLRM) must not
# wipe them
printf '\033[?69h'
printf '\033[5;10s'
printf '\033[?2004s'
