# ubuntu-ounce: what graphical programs need here (startx; /etc/X11/xorg.conf).
export NO_AT_BRIDGE=1             # no accessibility bus (no D-Bus session)
export GTK_A11Y=none
export GSETTINGS_BACKEND=memory   # no dconf service
export GLYCIN_DISABLE_SANDBOX=i-know-the-risks   # no namespaces for its bwrap sandbox
export LIBGL_ALWAYS_SOFTWARE=1
export GALLIUM_DRIVER=softpipe    # llvmpipe's JIT cannot run here
export XDG_RUNTIME_DIR=/run/user/$(id -u)
[ -d "$XDG_RUNTIME_DIR" ] || mkdir -p -m 0700 "$XDG_RUNTIME_DIR" 2>/dev/null
