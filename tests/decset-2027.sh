#!/bin/sh
# shellcheck source=tests/utils.sh
. "$(dirname "$0")/utils.sh"

printf '\033[?2027\044p'
printf '\033[?2027h'
printf '\033[?2027\044p'
# a ZWJ sequence still takes its per-codepoint widths
printf '\360\237\221\250\342\200\215\360\237\221\251\n'
printf '\033[?2027l'
printf '\033[?2027\044p'
