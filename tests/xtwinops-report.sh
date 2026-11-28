#!/bin/sh
# shellcheck source=tests/utils.sh
. "$(dirname "$0")/utils.sh"

# cell 7x15, grid 80x24 in tytest
printf '\033[18t'
printf '\033[16t'
printf '\033[14t'
printf '\033[14;0t'
printf '\033[14;2t'
# unknown second parameter: no reply
printf '\033[14;1t'
# after a resize the reports follow
printf '\033[8;30;100t'
printf '\033[18t\033[14t'
# still unanswered
printf '\033[11t\033[13t\033[15t\033[19t\033[20t\033[21t'
# the title stack still works without a marker: ends as "before"
printf '\033]2;before\007\033[22;2t\033]2;after\007\033[23;2t'
# private marker: no reply
printf '\033[>14t'
# a marker after the first parameter is private too: no reply
printf '\033[14>2t'
# a private marker does not push the stack, wherever it stands: the pop
# below finds nothing to restore, so the title stays "after"
printf '\033]2;before\007\033[>22;2t\033]2;after\007\033[23;2t'
printf '\033]2;before\007\033[22>2t\033]2;after\007\033[23;2t'
