#!/bin/sh

# XTSAVE / XTRESTORE (CSI ? Pm s / CSI ? Pm r): save the listed DEC
# private modes and put them back. One-level cache, only the listed modes.
# https://invisible-island.net/xterm/ctlseqs/ctlseqs.html
# (ctlseqs.txt:1573-1581 for XTSAVE, :1616-1623 for XTRESTORE)
#
# The DECRQM replies accumulate in the write buffer, so they pin the
# scenarios that end in a reply. The cursor, margins and screen content
# only show in the final state, so their scenarios run last.

# 1. save 2004;7, change both, restore both
printf '\033[?2004h\033[?7l'
printf '\033[?2004;7s'
printf '\033[?2004l\033[?7h'
printf '\033[?2004;7r'
printf '\033[?2004$p\033[?7$p'   # replies: 2004;1 7;2

# 2. only the listed modes come back: save 2004, change 2004 and 25,
#    restore 2004, 25 keeps its new value
printf '\033[?2004s'
printf '\033[?2004l\033[?25l'
printf '\033[?2004r'
printf '\033[?2004$p\033[?25$p'   # replies: 2004;1 25;2

# 3. restore without a save goes back to the default: RIS first, so
#    nothing was saved since
printf '\033c'
printf '\033[?7l'
printf '\033[?7r'
printf '\033[?7$p'                # reply: 7;1 (wrap defaults to on)

# 4. the mouse modes save the whole tracking mode in one slot:
#    1003 on, save 1000, 1000 on (which turns 1003 off), restore 1000
printf '\033[?1003h'
printf '\033[?1000s'
printf '\033[?1000h'
printf '\033[?1000r'
printf '\033[?1003$p'             # reply: 1003;1

# 5. a mode restored to the value it already has does not run its setter
#    again: 2048 on sends one size report, the restore sends none
printf '\033[?2048h'
printf '\033[?2048s'
printf '\033[?2048r'
printf '\033[?2048$p'             # reply: 2048;1 (one 8;...t report before it)

# 6. RIS clears the cache: save 2004 on, RIS (default off), restore
printf '\033[?2004h'
printf '\033[?2004s'
printf '\033c'
printf '\033[?2004r'
printf '\033[?2004$p'             # reply: 2004;2

# 7. one-level cache: a second save overwrites the first
printf '\033[?2004h'
printf '\033[?2004s'              # saved: on
printf '\033[?2004l'
printf '\033[?2004s'              # saved: off
printf '\033[?2004h'
printf '\033[?2004r'              # restore: off
printf '\033[?2004$p'             # reply: 2004;2

# 8. XTSAVE/XTRESTORE do not touch the margins: they are not DECSTBM
#    (CSI Pt ; Pb r) nor DECSLRM (CSI Pl ; Pr s). Runs before the alt
#    screen scenarios so the margins are still set at the end.
printf '\033[5;10r'
printf '\033[?1049r\033[?2;20r'   # margins stay 5-10
printf '\033[?69h\033[5;10s\033[?2004s' # left/right margins stay 5-10

# 9. 47/1047/1049 save "on the alternate screen"; restoring switches the
#    buffer only, without the clear and cursor save of DECSET 1049
printf '\033[?1049h'
printf 'ALT'
printf '\033[?1049s'
printf '\033[?47l'                # leave the alt screen without clearing it
printf 'NORM'
printf '\033[?1049r'              # back on the alt screen, ALT still there
printf '\033[?1049$p'             # reply: 1049;1

# 10. 1048 saves and restores the cursor, and CSI ? 1049 s (XTSAVE) does
#     not overwrite the cursor SCOSC saved; runs last so the final cursor
#     shows both
printf '\033[6;6H'
printf '\033[?1048s'              # cursor_save = 6;6
printf '\033[9;9H'
printf '\033[?1049s'              # XTSAVE: must not touch cursor_save
printf '\033[1;1H'
printf '\033[u'                   # SCORC: back to 6;6
printf '\033[?1048r'              # XTRESTORE 1048: back to 6;6
