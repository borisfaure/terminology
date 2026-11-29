#!/bin/sh
# shellcheck source=tests/utils.sh
. "$(dirname "$0")/utils.sh"

printf '\033[?1049h'
printf '\033[?1007\044p'
# default: the wheel sends cursor keys
printf '\033}tw;10;10;1;1;0\0'
printf '\033}tw;10;10;0;1;0\0'
printf '\033[?1h'
printf '\033}tw;10;10;1;1;0\0'
printf '\033[?1l'
# off: no cursor keys
printf '\033[?1007l'
printf '\033[?1007\044p'
printf '\033}tw;10;10;1;1;0\0'
printf '\033[?1007h'
printf '\033[?1007\044p'
