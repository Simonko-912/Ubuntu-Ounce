# Checking the input devices and the + menu on the console

What the PC's tests (`tests/input-test.sh`, `tests/menu-test.sh`) cannot
show: what hid really reports on a Switch 2. Each step says what to look for;
send back `sdmc:/switch/ubuntu-ounce/ubuntu-ounce.log` after the run, and note
any step that did not do what it says.

## Before

- The NRO from `loader/` (`make`), and an image with evtest and xinput:
  `tools/build-rootfs.sh rootfs/packages-full.txt build/rootfs-full.lximg`
  (it needs `gpu/build.sh` first, for `#overlay gpu`).
- `tests/input-edge.c` built for the console's SD card, for the rumble and
  js steps (the NDK, as `tests/input-test.sh` builds it), copied to
  `sdmc:/input-edge` (it shows up as `/mnt/sd/input-edge`).
- A USB keyboard and a USB mouse (through the dock, or a USB-C adapter),
  and if possible a Pro Controller.
- No `usb_keyboard`, `usb_mouse`, `controllers`, `rumble` or
  `resume_terminal` lines in `ubuntu-ounce.cfg` (all on by default).

## 1. The start

1. Open ubuntu-ounce. The log has one line
   `input: 8 player(s) and the handheld Joy-Cons as gamepads (event3 and up);
   USB keyboard on, mouse on, rumble on`.
   - `hid takes one player only (...)`, `hid refused the USB keyboard (...)`
     or `hid refused the USB mouse (...)`: report the code. The device stays
     off; nothing else changes.
2. The log says `input: the handheld controller (Joy-Cons (handheld))
   connected: /dev/input/event3 and /dev/input/js0` (with the Joy-Cons on
   the console).

## 2. The + menu

1. Press **+**. A box opens over the terminal: Resume (chosen), Quit and
   save, Save now, Switch to the desktop (VT 7), Software keyboard, and the
   line "HOME pauses ubuntu-ounce with everything still running".
2. Press A, B, X, the D-pad, type on the USB keyboard, tap the terminal
   behind the box: nothing reaches the shell. The D-pad (and the left
   stick, and the keyboard's arrows) moves the choice.
3. **B** closes the menu. Nothing typed while it was open appears, and the
   B does not erase a character.
4. **+**, Down, **A** on Quit and save: the line below asks "Quit and save?
   Press A again to quit, B to go back." **B**: the question goes, the menu
   stays. **+** closes it.
5. **+**, Save now, **A**: "Saving..." then "Saved (N s)." The log has
   `menu: Saved (N s).`
6. **+**, Switch to the desktop: with X not running, "The desktop is not
   running: startx starts it." Run `startx`, then **+**, Switch: X's screen.
   The menu draws over X too; **+**, Switch to the terminal (VT 1): back.
7. **+**, Software keyboard: the system keyboard opens; what is typed goes
   to the shell; closing it with + does not open the menu.
8. A tap outside the box closes it; a tap on a line chooses it.
9. A hung program: `while :; do :; done` (no system calls), then **+**: the
   menu opens and works. Quit from there (step 4 with two A's) ends it
   (the log: `quit: ... still running after 3.0 s`, then the SIGKILL and,
   for the busy loop, the freeze).
10. **HOME**, then back into the game: everything still runs.
11. Held across the menu: hold Shift on the USB keyboard, press **+**, let
    Shift go, **B**: `echo abc` comes out in lower case. The same with
    Ctrl (no `^`-letters after the menu). Hold the D-pad's Down in `cat -v`
    (it repeats `^[[B`), press **+**: the repeating stops at once and does
    not start again after **B**. With a finger on the screen press **+**,
    lift it, **B**: no software keyboard comes up.
12. Busy programs: `seq 2 | xargs -P2 -n1 sh -c 'cat /dev/zero > /dev/null'`
    (two programs that make system calls back to back), then Ctrl-C (L for
    Ctrl, then the keyboard's C, or the USB keyboard): the prompt comes back
    within a second or two, and what is typed meanwhile appears in order.
    Start them again with `&` and quit (step 4): the log has `quit: SIGHUP to
    N of N process(es)` and the shell's directory, not `no hang-up`. (The
    console's mutex hands itself from holder to waiter, so these go through
    the k_lock agent, `src/kagent.c`; the PC shows it only with
    AO_KLOCK_TRY=0.)

## 3. Quit and save, and the next start

1. In the shell: `cd /usr/share`, then a few commands (`echo one`, `ls`).
   Start `nano /tmp/x`, type a line, leave nano open.
2. **+**, Quit and save, **A**, **A**. The box says "Quitting: ..." for up to
   three seconds, then the homebrew menu comes back. The log has
   `quit: VT 1 (N bytes) and the shell's directory (/usr/share) are kept for
   the next start`, `quit: SIGHUP to N of N process(es)`, `quit: SIGTERM to
   ...`.
   - With the signals work merged, bash and nano end within the three
     seconds (`every program ended by itself`), and nano leaves
     `/tmp/x.save`.
3. Open ubuntu-ounce again. Before the shell starts, the box asks: "ubuntu-ounce
   kept the last session's terminal. Its shell was in /usr/share." with
   Show it again (chosen) and Start fresh. **A**: VT 1 shows the last
   session's lines (scroll back with the left stick), then "ubuntu-ounce
   restarted: the programs from last time were closed. The shell starts in
   /usr/share". The prompt is `[root@ubuntu share]#`; `pwd` says
   `/usr/share`. (Left alone for 30 s, the question answers itself with
   Show it again.)
4. Quit again the same way, open ubuntu-ounce, and press **B** at the
   question: nothing of the last session, the shell in `/`.
5. `history | tail`: the commands of the last sessions are there (bash
   writes them as they run: `/etc/profile.d/ubuntu-ounce-history.sh`).
6. Close the game from the HOME menu while ubuntu-ounce runs: the system's
   exit request ends the main loop, and ubuntu-ounce quits as Quit and save
   does if the system gives it the time (the log: `quitting: ending the
   Linux programs` and the lines above). Report whether it got that far:
   if it did, the next start shows the screen again. Either way bash's
   history has every command.

## 4. The USB keyboard

1. Plug it in: the log says `input: USB keyboard connected` once. Unplug,
   plug again: one `disconnected`, one `connected`.
   - If keys work but neither line appears, hid's connected flag is not
     where libounce's layout puts it: report it (the keys do not depend on
     it; the LEDs do).
   - The keyboard's and mouse's rings of samples are read every frame
     with `src/input_ring.c`, which stops at a gap in their sampling
     numbers instead of starting over for ever (libounce's
     hidGetKeyboardStates would): if keys go missing while typing fast, or
     the mouse moves at half speed, report it (their rings may not count
     one by one on Switch 2; then only a frame's newest sample counts).
2. In the shell: letters, digits, the symbols (Shift too), Tab, Enter,
   Backspace, Escape. In `cat -v`: F1-F12 (`^[OP`.. `^[[24~`), the arrows,
   Home, End, Page Up, Page Down, Insert, Delete. Ctrl-C ends it.
3. The keypad: digits with Num Lock on (its LED lit); Num Lock off: 8 is Up,
   7 Home, 1 End.
4. Caps Lock: its LED lights and letters come out capital; again: off.
5. Hold a key: one character, a pause of about a quarter of a second, then
   about thirty a second; release: it stops.
6. In X (`startx`, xterm): the same keys; `xev` names them (F5, Home,
   KP_End...). Switching to VT 1 and back keeps each side's Caps Lock and
   its LED.

## 5. The USB mouse

1. Plug it in: `input: USB mouse connected`.
2. VT 1: the wheel scrolls back (the `-N/M` mark at the top right) and
   forward. `printf '\e[?1000h\e[?1006h'; cat -v`: a block follows the
   mouse, and clicks and the wheel print `^[[<0;..M` and `^[[<64;..M`.
   Ctrl-C, then `printf '\e[?1000l\e[?1006l'`.
3. X: the pointer follows; `xev`: buttons 1 (left), 2 (middle), 3 (right),
   8 (back), 9 (forward); the wheel 4 (away from you) and 5, sideways 6
   and 7.
   - Report: the wheel's direction (away from you must scroll up), how
     far a notch goes, and whether the log says `the mouse's wheel counts
     120 to a notch`.

## 6. Controllers as gamepads

1. Take the Joy-Cons off the console: `the handheld controller ...
   disconnected`, then `controller 1 (Joy-Con pair) connected:
   /dev/input/event3 and /dev/input/js0` (or event4 if another slot is
   taken). A Pro Controller: one more, the next event node.
2. `evtest /dev/input/event3 &` (the pair): its name, BTN_SOUTH/EAST/NORTH/
   WEST, TL/TR/TL2/TR2, SELECT/START, THUMBL/R, ABS_X/Y/RX/RY and HAT0X/Y.
   Press A: `BTN_EAST` (B is `BTN_SOUTH`, by position); the left stick up:
   ABS_Y negative; the D-pad: HAT0X/HAT0Y.
3. While evtest has it, that controller does not type into the shell (the
   log: `... is a program's gamepad now`). Use the USB keyboard (or the
   other controller): `kill %1`. The log: `... types into the terminal
   again`, and A is Enter again.
4. With evtest running: hold **+** for a second: the menu opens (evtest
   saw `BTN_START` 1 then 0); B closes it. Hold A while `kill %1` ends
   evtest (typed on the USB keyboard), let A go after: no Enter reaches
   the shell.
5. Rumble: `/mnt/sd/input-edge rumble /dev/input/event3`: the strong motor
   a second, then the weak one.
   - If the log says `controller N cannot rumble (hidInitializeVibrationDevices
     ...)` or `rumble failed (hidSendVibrationValues ...)`, report the code
     (and whether it was a Joy-Con 2 or a Pro Controller): the controller
     stays still, nothing else changes. If nothing is logged and nothing
     moves, the values may need another frequency or amplitude for the
     Joy-Con 2.
6. joydev: `/mnt/sd/input-edge js /dev/input/js0 10`: the startup events
   (type 129 for each button, 130 for each axis), then each press.
7. `ls /sys/class/input`, `cat /proc/bus/input/devices`: every device that
   is there, and the gamepads appear and go as controllers do.

## 7. No screen for the menu

1. `ubuntu-ounce.cfg`: `gpu=1` and `gpu_fb=0` (no framebuffer; use the TCP
   terminal). Press **+** on a controller the terminal has: the log says
   `input: + pressed; there is no screen for the menu: hold it 2 s to
   quit`; nothing opens.
2. `evtest /dev/input/event3 &` over telnet, then press **+**: evtest sees
   `BTN_START`, no menu opens. Hold **+** two seconds: `input: + held:
   quitting`, and ubuntu-ounce quits as Quit and save does.
3. Remove the two lines afterwards.

## Not done yet (console probes still to write)

- The Joy-Con 2's mouse mode (libounce's nmouse and `PadPointer`, which
  need 0xC000 bytes of transfer memory): not read.
- The six-axis sensor (an `INPUT_PROP_ACCELEROMETER` device): not made.
- The keyboard's layout from set:sys: the keymap is US.
