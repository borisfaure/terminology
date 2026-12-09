#!/bin/sh

# DECSET 2048: in-band resize reports
# https://gist.github.com/rockorager/e695fb2924d36b2bcf1fff4a3704bd83

# fill space with E
printf '\033#8'

# off at start
printf '\033[?2048$p'
# enabling sends a report at once
printf '\033[?2048h'
printf '\033[?2048$p'
# a resize sends one
printf '\033[8;10;40t'
# the same size again does not
printf '\033[8;10;40t'
# setting it again sends one more
printf '\033[?2048h'
# reset: no report on resize
printf '\033[?2048l'
printf '\033[8;24;80t'
printf '\033[?2048$p'
# RIS turns it off
printf '\033[?2048h'
printf '\033c'
printf '\033[?2048$p'
printf '\033[8;10;40t'
