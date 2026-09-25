#!/bin/sh
# shellcheck source=tests/utils.sh
. "$(dirname "$0")/utils.sh"

# Terminology's private native tymux hand-off escape ("\033}at[s|r];NAME\0",
# emitted by 'tymux attach'/'tymux new' when run inside Terminology, see
# termtymux_attach_escape_parse() and _termio_tymux_switch() in termio.c).
#
# tytest has no termio object, so ty->cb.command.func is never set and
# these sequences are always swallowed by _handle_esc_terminology() without
# being acted on. This test does not exercise the actual hand-off (that
# needs a live Evas_Object and is unverifiable headlessly); it proves the
# sequences, valid or malformed, are parsed as complete escapes and
# consumed silently: they never leak into the visible screen, corrupt
# parser state, or stop the following text from being drawn normally.

printf '\033[2J\033[0;0H'

# plain (hijack) attach
printf '\033}at;work\000'
printf 'A'

# shared attach
printf '\033}ats;work\000'
printf 'B'

# readonly attach
printf '\033}atr;work\000'
printf 'C'

# empty name — rejected by termsrv_name_check(), still a complete escape
printf '\033}at;\000'
printf 'D'

# invalid name (path traversal) — rejected by termsrv_name_check()
printf '\033}at;../x\000'
printf 'E'

# unknown variant letter
printf '\033}atx;work\000'
printf 'F'

# atn (new-tab) prefix: not a hand-off form, must still be swallowed
# rather than acted on or mis-parsed
printf '\033}atn;work\000'
printf 'G'
