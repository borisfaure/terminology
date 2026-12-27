#!/bin/sh
# shellcheck source=tests/utils.sh
. "$(dirname "$0")/utils.sh"

# Terminology's private native tymux hand-off escape
# ("\033}at[n][s|r];NAME\0", emitted by 'tymux attach' and, without 'n',
# by 'tymux new' when run inside Terminology, see
# termtymux_attach_escape_parse() and
# _termio_tymux_switch()/_termio_tymux_newtab() in termio.c). The 'n'
# variants (atn;/atns;/atnr;) ask for a new tab instead of switching the
# current terminal (see 'tymux attach --new-tab' in tymux(1)).
#
# tytest has no termio object, so ty->cb.command.func is never set and
# these sequences are always swallowed by _handle_esc_terminology() without
# being acted on. The actual tab creation and attach failure paths are
# covered by tymux_newtab_ui.py; this test proves the sequences, valid or
# malformed, are parsed as complete escapes and consumed silently: they
# never leak into the visible screen, corrupt parser state, or stop the
# following text from being drawn normally.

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

# new-tab, hijack
printf '\033}atn;work\000'
printf 'G'

# new-tab, shared
printf '\033}atns;work\000'
printf 'H'

# new-tab, readonly
printf '\033}atnr;work\000'
printf 'I'

# new-tab, empty name
printf '\033}atn;\000'
printf 'J'

# new-tab, unknown variant letter after 'n'
printf '\033}atnx;work\000'
printf 'K'
