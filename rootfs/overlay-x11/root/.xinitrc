#!/bin/sh
# ubuntu-ounce: the session startx starts (see /etc/X11/xorg.conf). Leaving the
# window manager (its menu: tap the desktop, then Exit X) ends X.
/usr/local/bin/ubuntu-ounce-x11-setup
xsetroot -solid '#2b4155' -cursor_name left_ptr
xterm -geometry 90x26+24+24 -fa Monospace -fs 11 &
command -v fluxbox >/dev/null && exec fluxbox
exec twm
