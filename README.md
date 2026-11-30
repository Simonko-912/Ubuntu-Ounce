# arch-ounce

Arch Linux ARM on a Switch 2 under kaiHEN: Arch's own, unmodified aarch64
programs (its `ld.so`, glibc, bash, coreutils and the rest, straight from
Arch Linux ARM's signed packages) run natively inside one homebrew process.
A small Linux system-call layer stands in for the kernel.

Unofficial; not affiliated with Arch Linux, Arch Linux ARM, Nintendo or
kaiHEN.

**Status (2026-11-19): milestones 1 and 2 work on the PC; nothing has run
on the console yet.** A login shell (interactive bash with readline, job
control and Ctrl-C) and the base tools run correctly under the PC backend,
which applies the console's rules. So does the network: sockets, DNS, curl
over HTTPS, and Arch's own pacman, which syncs its databases and installs
packages with their signatures checked. Both console builds compile and
pass the SVC audit. The console's first step is the probe below.

## What the video shows, and how this differs

The clip (`root@ounce:~# ./a.sh`, then Weston's desktop and gtk3-demo) is
almost certainly not a Linux kernel booted on the Switch 2. Nothing can boot
one: kaiHEN gives code execution inside a game process, not at EL1. It
matches kaiHEN's open PR #7 (by Azkali, who maintains switchroot's Fedora for
the Switch 1), which says that "a Linux userspace loader on top of this now
runs stock Fedora binaries (ld.so, libc, coreutils, bash)" in one homebrew
process. That loader is not public.

PR #7 adds an RO command, MapJitImage, to map code and data side by side.
arch-ounce does the same job with the commands kaiHEN already has, so it should
need no custom kaiHEN. That is the open question the probe answers:

- aarch64 code reaches its own data at a fixed offset (`adrp`), so an ELF's
  RX pages and RW pages must sit next to each other;
- RO's existing MapJitCode maps the program's own pages RX **at an address
  the program names**;
- `svcMapMemory` (which the game may call) maps heap pages RW at an address
  the program names, but only inside the 2 GiB **stack region**;
- the kernel lets RO's code mappings go anywhere outside the heap and alias
  regions, so the stack region included (Atmosphère's reimplementation
  says so; the console's own kernel is what the probe checks).

So every image (the program, ld.so, each library) gets a span in the stack
region: its code mapped there by RO, its data next to it by `svcMapMemory`.

## How it runs a program

```
Arch Linux ARM programs (glibc's ld.so, libc, bash, ...)   unmodified
      | svc #0 patched at load time to a branch to a stub
loader: entry.S saves every register, the C side is the "kernel"
      | processes, threads, files, pipes, sockets, memory, /proc, /dev, a terminal
libounce + kaiHEN (RO's MapJitCode) + Horizon (bsd:u for the network)
```

- **Images** (`loader/src/image.c`). When ld.so maps an ELF (or execve
  does), the whole image is mapped at once: code runs (R and RX segments)
  RX through RO, data and .bss RW through `svcMapMemory`. In executable
  sections, each `svc` (a Linux system call; on Horizon it would be a
  forbidden SVC) becomes a branch to a 48-byte stub in the unmapped gap GNU
  ld leaves after the code, or in stub islands beside the image (lld's and
  Rust's libraries have no gap). `brk`/`hlt` become trap stubs, so a
  failing program ends alone instead of taking the game with it, and `mrs
  CNTVCT_EL0` (fatal on the console) becomes `mrs CNTPCT_EL0`. glibc's
  471 `svc` (56 in ld.so, 415 in libc) are the only ones in the base system.
  An image whose traps are too many or too far for stubs of their own
  (Chromium: a million traps in 275 MB of code; LibreOffice's PDFium) has
  its traps share stubs: one per signal in each gap and island, reached
  directly or through another trap that leads there. Such a trap still
  ends the program with its signal and every register kept; only its own
  address is lost, which the log says. `tests/elf-sweep.sh` maps every ELF
  file of an image under the PC loader (17 000 of them in six images, with
  Chromium, Firefox, LibreOffice, Qt WebEngine, the JDK, Rust, clang and
  others: all map). Fixed-address programs (ET_EXEC) cannot be placed at all:
  Arch Linux ARM's `gcc`, `go` and `godot` are such (`clang` is not).
- **System calls** (`entry.S`, `sys.c`): the stub saves x16, x17 and x30 on
  the guest stack, the entry saves everything else (q0-q31 too) in the
  thread's context, found through TPIDRRO_EL0, and switches to a host stack.
  Every register but x0 comes back unchanged, as on Linux.
- **Processes** (`proc.c`): every Linux thread is a Horizon thread. All
  processes share one address space, so fork cannot copy one. The child runs
  on its parent's thread in its parent's memory until it calls execve or
  exits (as with vfork). The parent's writable memory is copied at fork and
  restored afterwards, so the child's changes are undone. The new program
  gets a thread of its own.
- **Root file system** (`rootfs.c`, `tools/mklximg.py`): an "lximg" image
  built from the packages without root, so ownership, modes, symlinks and
  hard links survive. It is read-only on the SD card. A directory is loaded
  into memory the first time it is used, and a file's contents when it is
  first written. Changes are kept in memory only.
- **hwcaps**: the loader advertises the CPU's real features but not CPUID,
  so glibc and OpenSSL never read `MIDR_EL1` (which ends the process).
- **Network** (`sock.c`, `pipe.c`, `netif.c`, `netlink.c`). TCP and UDP
  sockets (AF_INET) are the platform's own: bsd:u on the console, the PC's
  sockets under qemu (`hsock_*` in `kplat_nx.c` and `kplat_host.c`, with
  Linux's values translated in `hsock_map.h`). They are always
  non-blocking underneath. A call that has
  to wait sleeps with the big lock released, and one host thread, the
  network watcher, waits in the platform's poll for every socket somebody
  is waiting on, so only it holds a bsd session while waiting. AF_UNIX
  (stream, datagram, seqpacket; socketpair, socket files, abstract names,
  SCM_RIGHTS, SO_PEERCRED) lives in the loader, as pipes do. poll, select,
  epoll and eventfd wait on all of them alike. DNS is glibc's own resolver:
  the loader writes `/etc/resolv.conf` with the DNS servers of the network
  it is on (nifm's on the console, the PC's own under qemu), again when
  they change.
  - The network model (`netif.c`): `lo`, `wlan0` and `eth0` (the dock's
    LAN, down unless the console is wired), with the address, netmask,
    gateway and DNS servers that nifm reports (the PC's network under
    qemu, or a fixture file: `AO_NETFIX`), read again by a thread of its
    own while somebody watches. It answers NETLINK_ROUTE (`netlink.c`:
    `ip addr`, `ip route`, `ip link`, `ip route get`, glibc's
    `getifaddrs`, GLib's network monitor, Qt's interface list, with change
    events), the interface ioctls (`ifconfig`, `SIOCGIFCONF` and the rest;
    every change is refused with EPERM: the console's network is not
    Linux's to change), `/proc/net` (`dev`, `route`, `if_inet6`, `tcp`,
    `udp`, `unix`...: `ss`, `netstat` and `lsof` work from them) and
    `/sys/class/net`.
  - IPv6: bsd:u gives no AF_INET6 sockets (measured with the console's
    IPv6 setting off), so AF_INET6 sockets behave as on Linux with no IPv6
    route: `::` and `::1` work (over IPv4), IPv4-mapped addresses too, any
    other address is unreachable (ENETUNREACH), and glibc's AI_ADDRCONFIG
    leaves IPv6 out of name lookups.
  - `ping`: ICMP echo sockets (Linux's ping sockets, and raw ICMP sockets
    for root) are carried by the platform's raw ICMP socket. Where the
    platform refuses one (bsd:u may keep raw sockets to system programs:
    not tried on the console yet), every ICMP socket fails with
    EPROTONOSUPPORT, so ping says "Protocol not supported", and the log
    says what the platform answered.
- **What install scripts would make** (`tools/mklximg.py`,
  `tools/run-hooks.py`). Install scripts do not run when the image is
  built, so the builder makes what pacman needs itself: pacman's database
  of installed packages, the CA bundles of `update-ca-trust`, and pacman's
  keyring. The keyring holds Arch Linux ARM's keys with its build key
  trusted (ultimate owner trust), and no local master key: a secret key in
  a shared image would be shared too. `pacman-key --init` on the console
  makes one of its own when wanted. `/etc/pacman.conf` is Arch Linux ARM's,
  without the download sandbox (no Landlock or seccomp here).
  pacman's hooks do run: `tools/build-rootfs.sh` then runs, in the image
  under the PC loader, the PostTransaction hooks that installing its
  packages fires, found and ordered as pacman does it (overrides and masks
  in `/etc/pacman.d/hooks`, file names without `.hook`), with a line each
  in the build's output. What they create, change, move or delete under
  `/usr`, `/etc` and `/var` is laid over the image: owners, modes, times
  and links as they left them, a moved folder with everything in it. The
  guest's list of what was there before the hooks must be the image's own
  (the loader showed them the whole image), the result is checked path for
  path against its list of what is left there, and it is read back and
  checked again once written. What they change anywhere else is named in
  the output, not kept. That is the MIME database, GSettings' compiled
  schemas, GIO's and GTK 3's module caches, the icon caches, fontconfig's
  configuration links and font caches, the desktop file database and
  `update-ca-trust`'s stores (hash links included). Hooks for a running
  systemd, udev, D-Bus or kernel are skipped, saying why. With
  `SOURCE_DATE_EPOCH` set, what the builder makes (pacman's database, the
  CA bundles, the keyring) is dated by it, and gpg makes the keyring with
  its clock stopped there (or at the keyring files' own time, if later: gpg
  drops a key made after its clock). The hooks get `SOURCE_DATE_EPOCH`, or
  the newest time in the image when that is later (the packages' own times
  usually are), and no time laid over is later than what they got. An older
  time would lose work: `fc-cache` deletes the font caches it has just
  written, and GLib passes over a GIO module cache older than its modules.
  Two builds with the same `SOURCE_DATE_EPOCH` (no later than the time of
  the build, as the specification expects: the last change to the source),
  packages, overlay files (their times included, which come from the
  checkout) and PC tools (gpg, the loader) then make the same image, byte
  for byte. Without it, pacman's
  install dates, the keyring's `trustdb.gpg`, the Java keystore's dates and
  the times of all that the builder and the hooks make differ from one
  build to the next. A hook that fails or outlives its time limit
  (`AO_HOOK_LIMIT`, 300 s) is reported and the build goes on. But the build
  fails when hooks fire and cannot run (no qemu-aarch64, no loader, or an
  image without bash, coreutils, findutils, tar and util-linux) or what
  they made cannot be kept: the image and its manifest are made as
  `OUT.nohooks` and `OUT.nohooks.manifest.json` and take their names
  together, only when all of it worked, so a failed or interrupted build
  leaves the last image and its manifest as they were, with nothing
  half-made beside them. `AO_BIN` names the loader (default
  `build/host/arch-ounce-host`); `AO_HOOKS=0` builds an image without the
  hooks' work on purpose. `systemd-sysusers` and `systemd-tmpfiles` run
  under the loader too: `sysusers` adds the accounts `sysusers.d` asks for
  that `rootfs/overlay`'s `/etc/passwd` and `/etc/group` lack (in the full
  image, `avahi`'s), and the build still names any it could not add.

## Status

| Check | PC (qemu, console rules) | Console |
|---|---|---|
| Code and data side by side in the stack region, `adrp` between them | passes | **probe step 1** |
| svc stub keeps x1-x30, NZCV and q0-q31; `brk` trap caught | passes | probe step 3 |
| Arch's libz.so.1 runs natively (crc32, adler32, compress2, uncompress) | passes | probe step 4 |
| Arch's ld.so and libc.so.6 map with their 471 stubs | passes | probe step 5 |
| Arch's `ls`, bash, coreutils, grep, sed, awk, find, tar, xz, file... | 37/37 smoke tests | not run |
| Interactive bash over the TCP terminal: readline, job control, Ctrl-C | passes | not run |
| Sockets: TLS over TCP on 127.0.0.1 and over an AF_UNIX socket file (openssl), AF_UNIX and UDP datagrams, certificate checks, SIGKILL reaching a blocked recv and select | 8/8 network tests (local) | not run |
| DNS, HTTP, HTTPS (curl), `pacman -Sy`, `pacman -S` (and a package with a bad signature refused) | 5/5 network tests (internet) | not run |
| Signals: handlers with Linux's frame, restarts, timers, signalfd, waitid and pidfds; a handler for a busy loop (trap injection); Go's runtime (SIGURG preemption, os/exec's pidfds) | 64/64 signal checks, 11/11 Go checks | not run (injection off: see below) |
| Job control: Ctrl-Z, jobs, fg, bg, `cat &` stopping, SIGWINCH on the TCP terminal, VT 1, a pty and the PC's own terminal | 33/33 steps | not run |

Not done yet (the next milestones, roughly in order):

- **Network on the console**: the socket layer is built for bsd:u but has
  only run on the PC. Things to see there first: the watcher's wake-up
  datagram over 127.0.0.1, `/etc/resolv.conf` and the network model from
  nifm, and whether bsd:u allows raw ICMP sockets (ping). The console has
  no IPv6 (bsd:u refuses AF_INET6; Linux programs see IPv6 with no route).
  Edge
  triggering in epoll is approximated (output, hang-up and error are
  edge-triggered, input stays level-triggered). Users from sysusers.d
  (`alpm` and systemd's) are not in the image yet.
- **Saving changes**: everything written lives in memory. Persistence (an
  overlay saved on the SD card, or ext4 through lwext4) comes next.
- **Signals from real faults**: a handler never sees a SIGSEGV, SIGBUS,
  SIGILL or SIGFPE that the hardware raised (a bad access, an undefined
  instruction): on the console any fault ends the game. Everything else
  about signals is Linux's (`loader/src/ksignal.c`: below).
- **fork**: a child that waits for its parent before execve would wait for
  ever. bash's job control pipe is handled (a pipe that only suspended
  ancestors can write reads as end-of-file), and so is Qt's handshake on an
  eventfd (QProcess). A child that never calls execve may start threads
  (Kate's daemon()). The full answer is letting parent and child take turns
  owning the shared memory.
- **Graphics**: a DRM/KMS and evdev layer for Weston, then GTK; and OunceVK
  for GL.
- Executable memory for guest JITs (libffi trampolines, LuaJIT).

## Running it on the console

1. **The probe first.** Copy `probe/arch-ounce-probe.nro` to `sdmc:/switch/`,
   start hbmenu (hold R while launching a game, with kaiHEN running), open
   **arch-ounce probe**, wait for its summary, press **+**. Send back
   `sdmc:/switch/arch-ounce/probe.log`. If the game closes during a step, open
   the probe again: it logs which step was running.
   - If step 1 fails with a result code, this kernel refuses RO's code
     mapping in the stack region. The fallback is kaiHEN with PR #7
     (MapJitImage), which the loader would use instead.
2. **Then the loader**, once the probe passes. `packages-m1.txt` is the
   shell and the base tools (281 MB); `packages-m2.txt` adds pacman, its
   keyring, the CA certificates and the network tools: `ip` and `ss`
   (iproute2), `ping` (iputils), `ifconfig`, `route` and `netstat`
   (net-tools) (634 MB):

   ```sh
   tools/build-rootfs.sh rootfs/packages-m2.txt build/rootfs-m2.lximg
   python3 -I tools/sw2put.py http://<console-ip>:6967 \
       loader/arch-ounce.nro /switch/arch-ounce.nro \
       build/rootfs-m2.lximg /switch/arch-ounce/rootfs.lximg
   ```

   Open **Arch Linux (arch-ounce)** from hbmenu. The screen shows the
   address; from the PC:

   ```sh
   telnet <console-ip> 2323
   ```

   The log is `sdmc:/switch/arch-ounce/arch-ounce.log`. Optional settings go in
   `sdmc:/switch/arch-ounce/arch-ounce.cfg` (see `loader/nx/main.c`).

   **Signals** reach the programs' handlers at the end of their system
   calls, as on Linux. A thread that makes no call (a busy loop) gets its
   signal by trap injection: its next instruction becomes a branch into the
   loader for a moment. On the console that waits for the console probe
   (that kaiHEN unmaps and maps again one page of a larger code mapping,
   and that svcGetThreadContext3 gives a paused thread's next instruction),
   so it is off unless `arch-ounce.cfg` says `signal_inject=1`. Off, a busy
   loop takes its signal at its next call, one that makes none (Ctrl-C of
   `while :; do :; done`) ends only at the quit, and no code is written
   while a program runs at all: a handler that sends its thread to a pc of
   its own (Go's preemption) has it go there by a jump that keeps every
   register but x16 and x17.

   **If the game closes with an error**, send back `arch-ounce.log` and the
   newer of `flight-0.log` and `flight-1.log` (the call number on the first
   line says which). The console gives a homebrew program no exception
   handler, so these files are all there is: the flight recorder
   (`loader/src/ktrace.c`) keeps the last 1024 system calls and what every
   thread is doing, and writes them out whenever there are new ones, at most
   four times a second. For the exact call, `trace=2` in `arch-ounce.cfg` logs
   each one before it runs (slow).

   **+** opens a menu over the screen (`loader/src/menu.c`): Resume, Quit
   and save (it asks again: A twice), Save now, Switch to the desktop or
   the terminal, Software keyboard. B or + closes it; while it is open it
   has every button, key and tap, and it works even when a program hangs.
   **HOME** pauses arch-ounce with everything still running. Quit and save
   hangs the terminals up (SIGHUP), sends SIGTERM and gives the programs
   three seconds to save (`loader/src/quit.c`); then it ends every Linux
   program, saves what changed and returns to the homebrew menu. A program
   that SIGKILL does not end within three seconds more is logged (with what
   each of its threads is doing) and stopped for good: its threads are
   paused and its memory taken back, so the homebrew menu still gets a
   clean process (the game process is never ended: that is the console's
   error screen). A system call that never comes back while it holds the
   kernel lock keeps the quit at its last step, with the screen saying so:
   HOME, then Close, ends arch-ounce then. The next start asks whether to
   show the last session's terminal again: A, and VT 1 has its scrollback
   back, says the programs from then were closed, and the shell starts in
   the directory it was in; B starts fresh (`resume_terminal=2` shows it
   without asking, `0` never keeps it). bash writes its history as each
   command runs.

   A USB keyboard (a full keymap, Linux's autorepeat, its lock LEDs) and a
   USB mouse (five buttons, both wheels) work in the terminal and in X; each
   controller (the Joy-Con pair as one) is also a Linux gamepad,
   `/dev/input/event3` and up and `/dev/input/js0` and up, with rumble, and
   stops typing into the terminal while a program has it open (hold + to
   open the menu then). `tests/console-input.md` has the steps to check all
   of it on the console.

   With the m2 image, `pacman -Sy` then `pacman -S <package>` work as on
   any Arch Linux ARM system (the keyring is ready; see "What install
   scripts would make" above).

## The GPU (milestone G1: being tested)

The NRO links OunceVK, the devkit's Vulkan driver (Mesa's NVK with a
Switch 2 backend), and keeps it off unless `arch-ounce.cfg` says `gpu=1`;
with `gpu=0`, the default, nothing of it runs. Linux programs reach it
through Arch's own Khronos loader (`vulkan-icd-loader`) and a small guest
driver, `/usr/lib/libvulkan_ounce.so` (`gpu/icd/icd.c`), which asks the
loader for OunceVK's entry points with one system call (`gpu/ao_gpu_abi.h`)
and then calls the driver directly: one address space, one calling
convention. The loader's side is `loader/src/gpu_nx.c`: a thread of its own
opens the GPU and keeps it open until the quit, and creating and destroying
instances and devices goes through it, so that what a program leaves is
destroyed when it ends. G1 has no window system yet: `vulkaninfo` and
`ounce-vktest` (a 1 MiB fill on the GPU, read back) are what it runs.

Settings in `arch-ounce.cfg`: `gpu=1`; `gpu_mem_mb=1024`, the heap the
automatic arena leaves to the GPU; `gpu_fb=0`, no framebuffer at all (the
screen stays dark; the TCP terminal works), should the screen and the GPU
not get along; `gpu_env=NAME=VALUE`, Mesa's environment. Mesa's messages go
to `mesa.log` beside `arch-ounce.log`, its shader cache to
`sdmc:/config/ouncevk`, and NVK reports itself as not conformant.

An NRO with OunceVK carries its licences (Mesa's MIT notice and zlib's):
`make` copies them to `loader/licenses/ouncevk/`, and they go to
`sdmc:/switch/arch-ounce/licenses/` with the NRO. `make AO_GPU=0` builds an
NRO without OunceVK (1.4 MB instead of 10.6 MB).

`gpu/build.sh` builds the guest side (the driver, its manifest and
`ounce-vktest`) into `build/overlay-gpu`, which `tools/build-rootfs.sh` lays
over `packages-full.txt`'s image (its `#overlay gpu` line), and into
`build/gpu-sd` for the SD card: copy that to `sdmc:/switch/arch-ounce/gpu/`,
run `sudo pacman -S vulkan-icd-loader vulkan-tools` once, and in each shell
`export VK_DRIVER_FILES=/mnt/sd/switch/arch-ounce/gpu/ounce_icd.json`.

On the PC there is no GPU: the system call answers ENOSYS, the guest driver
lists nothing, and `vulkaninfo` ends with the Khronos loader's
`ERROR_INCOMPATIBLE_DRIVER` (`AO_VK_DEBUG=1` makes the driver say why).

## Building and testing on the PC

Needs the Switch 2 devkit (ounce-devkit 20261117, in `~/devkitpro-20261117`),
an Android NDK (r27; only for the PC builds) and qemu-aarch64.

```sh
probe/build-host.sh                    # the probe's tests on the PC (qemu)
probe/build.sh                         # probe/arch-ounce-probe.nro
loader/build-host.sh                   # build/host/arch-ounce-host (PC)
tools/build-rootfs.sh rootfs/packages-m1.txt build/rootfs-m1.lximg
tests/m1-smoke.sh                      # 39 checks of bash and the tools
tests/shm-test.sh                      # shared memory: Linux (plain qemu) first, then the loader
tests/paste-test.sh                    # a 200 KB paste into the TCP terminal, tar -xJf
tests/signals-test.sh                  # signals, waitid, pidfds: Linux (plain qemu) first, then the loader
tests/jobctl-test.sh                   # job control: the TCP terminal, VT 1, a pty, the PC's terminal
tests/go-signals-test.sh               # a Go program (needs the go package in the package cache)
tools/build-rootfs.sh rootfs/packages-m2.txt build/rootfs-m2.lximg
tests/net-smoke.sh                     # 13 checks of the network, pacman last
tests/net-if-test.sh                   # netlink, ioctls, /proc/net, IPv6, ICMP; ip, ss, ping
tests/elf-sweep.sh                     # every ELF file of an image, mapped under the loader
qemu-aarch64 build/host/arch-ounce-host build/rootfs-m1.lximg /usr/bin/bash -l
qemu-aarch64 build/host/arch-ounce-host -p 2323 build/rootfs-m1.lximg /usr/bin/bash -l   # TCP terminal
(cd loader && DEVKITPRO=~/devkitpro-20261117 make)   # loader/arch-ounce.nro
gpu/build.sh                           # the guest Vulkan driver: build/overlay-gpu, build/gpu-sd
python3 -I tools/gen_vk_names.py       # loader/src/gpu_vk_names.h, from the devkit's vulkan_core.h
```

`-t` logs every system call. When the PC build faults, it prints the flight
recorder (the last system calls and every thread) before it dies, with the
faulting thread, its pc and the image the pc is in.

`tests/net-smoke.sh` needs the internet for its last five checks
(`AO_LOCAL=1` runs the others only). The mirror that
`mirror.archlinuxarm.org` redirects to can be slow (45 KB/s from here, so
`pacman -Sy` took 3.5 minutes); `AO_MIRROR=http://dk.mirror.archlinuxarm.org`
picks another for the test (about a minute in all).

Packages come from Arch Linux ARM's mirror through `tools/alarm_fetch.py`.
It checks each package's SHA-256 and signature against the Arch Linux ARM
build key `68B3537F39A313B3E574D06777193F152BDBE6A6`, the fingerprint
published at <https://archlinuxarm.org/about/package-signing>. GnuPG runs
with its own home in `~/.cache/arch-ounce`.

Run on your own terminal (no `-p`), the PC loader gives the terminal's
Ctrl-C, Ctrl-\ and Ctrl-Z, and a new window size, to the guest's
foreground job, as a terminal would: bash's job control works there too,
and Ctrl-C no longer ends qemu. `AO_HOST_SIGNALS=0` gives them back to the
host (qemu ends or stops, as before). `AO_SIGNAL_INJECT=0` turns trap
injection off, as the console has it by default, and with it every code
write while a program runs; `AO_SIGDEBUG=1` logs what injection does and
each code write.

## Files

| Path | What |
|---|---|
| `loader/src/image.c` | ELF images: layout, patching, stubs, mapping |
| `loader/src/entry.S` | the system call entry and the resume paths |
| `loader/src/backend_nx.c`, `backend_host.c` | console (RO, svcMapMemory) and PC (mmap with the console's rules) |
| `loader/src/sys.c`, `fs.c`, `mm.c`, `proc.c`, `exec.c` | the Linux system calls |
| `loader/src/pipe.c` | pipes, eventfd, and waiting: poll, select, epoll |
| `loader/src/ksignal.c`, `pidfd.c` | signals: delivery, restarts, timers, job control, trap injection; pidfds |
| `loader/src/sock.c` | sockets: AF_UNIX, the platform's TCP and UDP, IPv6 with no route, ICMP echo, AF_NETLINK, the network watcher |
| `loader/src/netif.c`, `netlink.c` | the network model: interfaces, addresses, routes; ioctls, `/proc/net`, `/sys/class/net`, `/etc/resolv.conf`; NETLINK_ROUTE |
| `loader/src/rootfs.c`, `synth.c`, `vfs.c` | the root file system, /dev, /proc, /sys, path lookup |
| `loader/src/shm.c`, `ipc.c` | shared memory: MAP_SHARED pages at one address in every process (shared anonymous memory, memfds and their seals, SysV segments, files' page caches), and the write-back of stores made through mappings |
| `loader/src/tty_tcp.c` | the terminal over TCP (line discipline, telnet) |
| `loader/src/kplat_nx.c`, `kplat_host.c` | threads, waiting, futexes, the log; host sockets (bsd:u, the PC's) and the network (nifm, the PC's or a fixture) |
| `loader/src/hsock_map.h` | Linux's socket values to the platform's (PC: Linux's; console: FreeBSD's) |
| `loader/nx/main.c`, `loader/host/main.c` | the console app and the PC program |
| `loader/src/gpu_nx.c`, `gpu_vk_names.h` | the GPU: OunceVK's thread, the host table and thunks, the reaper |
| `gpu/` | the guest Vulkan driver (`icd/`), its ABI (`ao_gpu_abi.h`), `ounce-vktest`, `build.sh` |
| `probe/` | arch-ounce-probe and its tests (`source/ptests.c`) |
| `tools/alarm_fetch.py`, `mklximg.py`, `build-rootfs.sh` | packages, verified, into an image (with pacman's database, CA bundles and keyring) |
| `tools/check_svc.py`, `sw2put.py` | the SVC audit and the uploader, from cordial-switch2 |
| `rootfs/` | package lists and the files laid over the packages |
| `tools/elf_sweep.py` | which ELF files an image has, a model of image.c's choices, and the sweep under the PC loader |
| `tests/` | the smoke tests (`m1-smoke.sh`, `net-smoke.sh`, `net-if-test.sh`, `elf-sweep.sh`...) and the terminal client |
