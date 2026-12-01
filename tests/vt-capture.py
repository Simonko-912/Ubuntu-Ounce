#!/usr/bin/env python3
"""Captures what a program writes to a 120x40 terminal (TERM=xterm-256color),
for tests/vt-test.c's real-output cases (tests/vt-data/*.out):

    python3 -I tests/vt-capture.py OUT [--keys 'T:BYTES' ...] -- COMMAND...

Runs COMMAND on a pseudo-terminal of 120 columns and 40 rows, types each
--keys entry (after T seconds, Python escapes allowed in BYTES), and writes
everything COMMAND printed to OUT until it exits (or 30 s pass). Where a
key was typed, OUT gets the marker MARK (C0 controls a terminal ignores),
so that a test can look at the screen as it was before the key.

The data in tests/vt-data came from the ubuntu-ounce rootfs (hostname ubuntu,
user root) under the PC loader, and from the build PC for fastfetch's
logo and color blocks only (--structure Colors) and an ncurses screen
drawn by this file (--htop-like), so they hold nothing of the PC's.
"""
import fcntl, os, pty, select, struct, sys, termios, time

MARK = b"\x00\x01\x02\x01\x00"


def htop_like():
    """An htop-shaped ncurses screen: meters, a header bar, a list, boxes."""
    import curses

    def draw(scr):
        curses.start_color()
        curses.use_default_colors()
        curses.init_pair(1, curses.COLOR_GREEN, -1)
        curses.init_pair(2, curses.COLOR_RED, -1)
        curses.init_pair(3, curses.COLOR_BLACK, curses.COLOR_GREEN)
        curses.init_pair(4, curses.COLOR_CYAN, -1)
        curses.init_pair(5, 208, -1)
        scr.erase()
        for i in range(4):
            scr.addstr(i, 1, "%d" % i, curses.color_pair(4))
            scr.addstr(i, 3, "[", curses.A_BOLD)
            scr.addstr("|" * (8 + 6 * i), curses.color_pair(1))
            scr.addstr("|" * 3, curses.color_pair(2))
            scr.addstr(i, 50, "%4.1f%%]" % (10.5 * (i + 1)), curses.A_BOLD)
        scr.addstr(4, 1, "Mem", curses.color_pair(4))
        scr.addstr(4, 4, "[" + "|" * 20 + " " * 22 + "512M/7.6G]")
        scr.addstr(6, 0, "  PID USER      PRI  NI  VIRT   RES S CPU% MEM%   TIME+  Command".ljust(120),
                   curses.color_pair(3))
        rows = [(1, "bash"), (42, "htop"), (77, "sleep 100")]
        for i, (pid, cmd) in enumerate(rows):
            attr = curses.A_REVERSE if i == 1 else 0
            scr.addstr(7 + i, 0, ("%5d root       20   0  8604  4096 S  0.0  0.1  0:00.%02d %s" % (pid, i, cmd)).ljust(120),
                       attr)
        win = curses.newwin(8, 40, 20, 40)
        win.box()
        win.addstr(0, 2, " Setup ", curses.A_BOLD)
        win.addstr(2, 2, "Colors", curses.color_pair(5))
        win.addstr(3, 2, "← → ↑ ↓  █▓▒░  éèü")
        scr.addstr(39, 0, "F1", curses.A_NORMAL)
        scr.addstr(39, 2, "Help  ", curses.color_pair(3))
        scr.addstr(39, 8, "F10", curses.A_NORMAL)
        scr.addstr(39, 11, "Quit  ", curses.color_pair(3))
        scr.refresh()   # the screen first, then the box over it
        win.refresh()
        win.getch()

    curses.wrapper(draw)


def main():
    if len(sys.argv) > 1 and sys.argv[1] == "--htop-like":
        htop_like()
        return
    out = sys.argv[1]
    args = sys.argv[2:]
    keys = []
    while args and args[0] == "--keys":
        t, _, b = args[1].partition(":")
        keys.append((float(t), b.encode().decode("unicode_escape").encode("latin-1")))
        args = args[2:]
    if args and args[0] == "--":
        args = args[1:]
    pid, fd = pty.fork()
    if pid == 0:
        os.environ["TERM"] = "xterm-256color"
        os.environ["COLUMNS"] = "120"
        os.environ["LINES"] = "40"
        os.execvp(args[0], args)
    fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", 40, 120, 1920, 1080))
    start = time.time()
    data = b""
    while time.time() - start < 30:
        now = time.time() - start
        while keys and keys[0][0] <= now:
            data += MARK
            os.write(fd, keys.pop(0)[1])
        r, _, _ = select.select([fd], [], [], 0.05)
        if r:
            try:
                chunk = os.read(fd, 65536)
            except OSError:
                break
            if not chunk:
                break
            data += chunk
        if not keys:
            done, _ = os.waitpid(pid, os.WNOHANG)
            if done:
                # what is still buffered
                while select.select([fd], [], [], 0.2)[0]:
                    try:
                        chunk = os.read(fd, 65536)
                    except OSError:
                        break
                    if not chunk:
                        break
                    data += chunk
                break
    open(out, "wb").write(data)


if __name__ == "__main__":
    main()
