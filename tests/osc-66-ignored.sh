#!/bin/sh
# shellcheck source=tests/utils.sh
. "$(dirname "$0")/utils.sh"

printf '\033[H\033[6n'
printf '\033]66;w=1; \033\\'
printf '\033[6n'
printf '\033[H'
printf '\033]66;s=2; \033\\'
printf '\033[6n'
# with BEL, and with text that would show if printed
printf '\033]66;w=2;XY\007'
printf '\033[6n'
