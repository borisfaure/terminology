#!/bin/sh

# SGR 10 selects the primary font, the only one: it changes nothing else

# bold red, then the sgr0 of terminfo entries such as linux
printf '\033[1;31mbold red\033[0;10m plain\r\n'
# bold red, then SGR 10 alone: still bold red
printf '\033[1;31mbold red\033[10m still bold red\033[0m\r\n'
# and the same with a plain SGR 0 for comparison
printf '\033[1;31mbold red\033[0m plain\r\n'
