#!/bin/sh
# shellcheck source=tests/utils.sh
. "$(dirname "$0")/utils.sh"

# set pointer with BEL, text with ST, an empty reset, a > push and a ?
# query (no reply), then RIS. None of these changes the screen or writes
# a reply, so the checksum equals that of an empty script.
printf '\033]22;pointer\007'
printf '\033]22;text\033\\'
printf '\033]22;\033\\'
printf '\033]22;>pointer\033\\'
printf '\033]22;?pointer\033\\'
printf '\033c'
