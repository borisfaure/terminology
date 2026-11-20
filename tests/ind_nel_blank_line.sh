#!/bin/sh

# IND and NEL at the bottom margin scroll up: the line that comes in is
# blank, it is not a copy of a line that was already there.
#
# on the whole screen the old top line goes to the backlog
printf '\033c\033[2J\033[Htop1\033[24;1H\033DX'
printf '\033[H\033[2Jtop2\033[24;1H\033EY'
# in a scroll region
printf '\033[5;10r'
printf '\033[5;1Hr5\033[6;1Hr6\033[7;1Hr7\033[8;1Hr8\033[9;1Hr9'
printf '\033[10;1Hr10\033[10;1H\033D\033[10;1HA'
printf '\033[10;1H\033E\033[10;1HB'
# and the blank line takes the current background colour
printf '\033[r\033[44m\033[24;1H\033D\033[0m'
