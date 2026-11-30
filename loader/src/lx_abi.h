/* SPDX-License-Identifier: MIT
 *
 * The Linux aarch64 ABI as the guest sees it: numbers, flags and structure
 * layouts, written out. The host libc's macros are never used for a guest
 * value (newlib's O_CREAT, errno numbers and struct stat differ).
 */
#pragma once
#include <stdint.h>

/* errno */
#define LX_EPERM 1
#define LX_ENOENT 2
#define LX_ESRCH 3
#define LX_EINTR 4
#define LX_EIO 5
#define LX_ENXIO 6
#define LX_E2BIG 7
#define LX_ENOEXEC 8
#define LX_EBADF 9
#define LX_ECHILD 10
#define LX_EAGAIN 11
#define LX_ENOMEM 12
#define LX_EACCES 13
#define LX_EFAULT 14
#define LX_EBUSY 16
#define LX_EEXIST 17
#define LX_EXDEV 18
#define LX_ENODEV 19
#define LX_ENOTDIR 20
#define LX_EISDIR 21
#define LX_EINVAL 22
#define LX_ENFILE 23
#define LX_EMFILE 24
#define LX_ENOTTY 25
#define LX_EFBIG 27
#define LX_ENOSPC 28
#define LX_ESPIPE 29
#define LX_EROFS 30
#define LX_EMLINK 31
#define LX_EPIPE 32
#define LX_EDOM 33
#define LX_ERANGE 34
#define LX_ENAMETOOLONG 36
#define LX_ENOSYS 38
#define LX_ENOTEMPTY 39
#define LX_ELOOP 40
#define LX_ENODATA 61
#define LX_EPROTO 71
#define LX_EOVERFLOW 75
#define LX_ENOTSOCK 88
#define LX_EDESTADDRREQ 89
#define LX_EMSGSIZE 90
#define LX_EPROTOTYPE 91
#define LX_ENOPROTOOPT 92
#define LX_EPROTONOSUPPORT 93
#define LX_ESOCKTNOSUPPORT 94
#define LX_EOPNOTSUPP 95
#define LX_EPFNOSUPPORT 96
#define LX_EAFNOSUPPORT 97
#define LX_EADDRINUSE 98
#define LX_EADDRNOTAVAIL 99
#define LX_ENETDOWN 100
#define LX_ENETUNREACH 101
#define LX_ENETRESET 102
#define LX_ECONNABORTED 103
#define LX_ECONNRESET 104
#define LX_ENOBUFS 105
#define LX_EISCONN 106
#define LX_ENOTCONN 107
#define LX_ESHUTDOWN 108
#define LX_ETOOMANYREFS 109
#define LX_ETIMEDOUT 110
#define LX_ECONNREFUSED 111
#define LX_EHOSTDOWN 112
#define LX_EHOSTUNREACH 113
#define LX_EALREADY 114
#define LX_EINPROGRESS 115

/* open */
#define LX_O_ACCMODE 3
#define LX_O_RDONLY 0
#define LX_O_WRONLY 1
#define LX_O_RDWR 2
#define LX_O_CREAT 0100
#define LX_O_EXCL 0200
#define LX_O_NOCTTY 0400
#define LX_O_TRUNC 01000
#define LX_O_APPEND 02000
#define LX_O_NONBLOCK 04000
#define LX_O_DIRECTORY 040000  /* arm64 */
#define LX_O_NOFOLLOW 0100000  /* arm64 */
#define LX_O_LARGEFILE 0400000 /* arm64 */
#define LX_O_CLOEXEC 02000000
#define LX_O_PATH 010000000
#define LX_O_TMPFILE 020000000

#define LX_AT_FDCWD (-100)
#define LX_AT_SYMLINK_NOFOLLOW 0x100
#define LX_AT_REMOVEDIR 0x200
#define LX_AT_EACCESS 0x200
#define LX_AT_SYMLINK_FOLLOW 0x400
#define LX_AT_EMPTY_PATH 0x1000

/* mode */
#define LX_S_IFMT 0170000
#define LX_S_IFSOCK 0140000
#define LX_S_IFLNK 0120000
#define LX_S_IFREG 0100000
#define LX_S_IFBLK 0060000
#define LX_S_IFDIR 0040000
#define LX_S_IFCHR 0020000
#define LX_S_IFIFO 0010000
#define LX_S_ISDIR(m) (((m) & LX_S_IFMT) == LX_S_IFDIR)
#define LX_S_ISREG(m) (((m) & LX_S_IFMT) == LX_S_IFREG)
#define LX_S_ISLNK(m) (((m) & LX_S_IFMT) == LX_S_IFLNK)

/* d_type */
#define LX_DT_UNKNOWN 0
#define LX_DT_FIFO 1
#define LX_DT_CHR 2
#define LX_DT_DIR 4
#define LX_DT_BLK 6
#define LX_DT_REG 8
#define LX_DT_LNK 10
#define LX_DT_SOCK 12

/* mmap */
#define LX_PROT_NONE 0
#define LX_PROT_READ 1
#define LX_PROT_WRITE 2
#define LX_PROT_EXEC 4
#define LX_MAP_SHARED 0x01
#define LX_MAP_PRIVATE 0x02
#define LX_MAP_TYPE 0x0f
#define LX_MAP_FIXED 0x10
#define LX_MAP_ANONYMOUS 0x20
#define LX_MAP_NORESERVE 0x4000
#define LX_MAP_FIXED_NOREPLACE 0x100000
#define LX_MREMAP_MAYMOVE 1
#define LX_MREMAP_FIXED 2
#define LX_MADV_DONTNEED 4
#define LX_MADV_FREE 8

/* fcntl */
#define LX_F_DUPFD 0
#define LX_F_GETFD 1
#define LX_F_SETFD 2
#define LX_F_GETFL 3
#define LX_F_SETFL 4
#define LX_F_GETLK 5
#define LX_F_SETLK 6
#define LX_F_SETLKW 7
#define LX_F_SETOWN 8
#define LX_F_GETOWN 9
#define LX_F_OFD_GETLK 36
#define LX_F_OFD_SETLK 37
#define LX_F_OFD_SETLKW 38
#define LX_F_DUPFD_CLOEXEC 1030
#define LX_F_SETPIPE_SZ 1031
#define LX_F_GETPIPE_SZ 1032
#define LX_FD_CLOEXEC 1

/* ioctl */
#define LX_TCGETS 0x5401
#define LX_TCSETS 0x5402
#define LX_TCSETSW 0x5403
#define LX_TCSETSF 0x5404
#define LX_TCGETS2 0x802c542a      /* struct termios2: glibc 2.42+ uses these */
#define LX_TCSETS2 0x402c542b
#define LX_TCSETSW2 0x402c542c
#define LX_TCSETSF2 0x402c542d
#define LX_TIOCSCTTY 0x540e
#define LX_TIOCGPGRP 0x540f
#define LX_TIOCSPGRP 0x5410
#define LX_TIOCGWINSZ 0x5413
#define LX_TIOCSWINSZ 0x5414
#define LX_TIOCOUTQ 0x5411
#define LX_FIONREAD 0x541b
#define LX_FIONBIO 0x5421
#define LX_TIOCNOTTY 0x5422
#define LX_TIOCGSID 0x5429
#define LX_FIONCLEX 0x5450
#define LX_FIOCLEX 0x5451
#define LX_SIOCATMARK 0x8905
#define LX_SIOCGIFNAME 0x8910
#define LX_SIOCGIFCONF 0x8912
#define LX_SIOCGIFFLAGS 0x8913
#define LX_SIOCGIFADDR 0x8915
#define LX_SIOCGIFNETMASK 0x891b
#define LX_SIOCGIFMTU 0x8921
#define LX_SIOCGIFHWADDR 0x8927
#define LX_SIOCGIFINDEX 0x8933

/* signals */
#define LX_SIGHUP 1
#define LX_SIGINT 2
#define LX_SIGQUIT 3
#define LX_SIGILL 4
#define LX_SIGTRAP 5
#define LX_SIGABRT 6
#define LX_SIGBUS 7
#define LX_SIGFPE 8
#define LX_SIGKILL 9
#define LX_SIGUSR1 10
#define LX_SIGSEGV 11
#define LX_SIGUSR2 12
#define LX_SIGPIPE 13
#define LX_SIGALRM 14
#define LX_SIGTERM 15
#define LX_SIGCHLD 17
#define LX_SIGCONT 18
#define LX_SIGSTOP 19
#define LX_SIGTSTP 20
#define LX_SIGTTIN 21
#define LX_SIGTTOU 22
#define LX_SIGWINCH 28
#define LX_NSIG 64
#define LX_SIG_DFL 0
#define LX_SIG_IGN 1
#define LX_SIG_BLOCK 0
#define LX_SIG_UNBLOCK 1
#define LX_SIG_SETMASK 2
#define LX_SA_NOCLDSTOP 0x00000001
#define LX_SA_NOCLDWAIT 0x00000002
#define LX_SA_SIGINFO 0x00000004
#define LX_SA_ONSTACK 0x08000000
#define LX_SA_RESTART 0x10000000
#define LX_SA_NODEFER 0x40000000
#define LX_SA_RESETHAND 0x80000000
#define LX_SA_RESTORER 0x04000000

/* clone */
#define LX_CSIGNAL 0x000000ff
#define LX_CLONE_VM 0x00000100
#define LX_CLONE_FS 0x00000200
#define LX_CLONE_FILES 0x00000400
#define LX_CLONE_SIGHAND 0x00000800
#define LX_CLONE_PIDFD 0x00001000
#define LX_CLONE_VFORK 0x00004000
#define LX_CLONE_PARENT 0x00008000
#define LX_CLONE_THREAD 0x00010000
#define LX_CLONE_SYSVSEM 0x00040000
#define LX_CLONE_SETTLS 0x00080000
#define LX_CLONE_PARENT_SETTID 0x00100000
#define LX_CLONE_CHILD_CLEARTID 0x00200000
#define LX_CLONE_CHILD_SETTID 0x01000000

/* wait */
#define LX_WNOHANG 1
#define LX_WUNTRACED 2
#define LX_WCONTINUED 8
#define LX_WALL 0x40000000

/* futex */
#define LX_FUTEX_WAIT 0
#define LX_FUTEX_WAKE 1
#define LX_FUTEX_REQUEUE 3
#define LX_FUTEX_CMP_REQUEUE 4
#define LX_FUTEX_WAKE_OP 5
#define LX_FUTEX_LOCK_PI 6
#define LX_FUTEX_UNLOCK_PI 7
#define LX_FUTEX_WAIT_BITSET 9
#define LX_FUTEX_WAKE_BITSET 10
#define LX_FUTEX_PRIVATE_FLAG 128
#define LX_FUTEX_CLOCK_REALTIME 256
#define LX_FUTEX_CMD_MASK (~(LX_FUTEX_PRIVATE_FLAG | LX_FUTEX_CLOCK_REALTIME))

/* clocks */
#define LX_CLOCK_REALTIME 0
#define LX_CLOCK_MONOTONIC 1
#define LX_CLOCK_PROCESS_CPUTIME_ID 2
#define LX_CLOCK_THREAD_CPUTIME_ID 3
#define LX_CLOCK_MONOTONIC_RAW 4
#define LX_CLOCK_REALTIME_COARSE 5
#define LX_CLOCK_MONOTONIC_COARSE 6
#define LX_CLOCK_BOOTTIME 7
#define LX_TIMER_ABSTIME 1

/* poll */
#define LX_POLLIN 0x001
#define LX_POLLPRI 0x002
#define LX_POLLOUT 0x004
#define LX_POLLERR 0x008
#define LX_POLLHUP 0x010
#define LX_POLLNVAL 0x020
#define LX_POLLRDNORM 0x040
#define LX_POLLRDBAND 0x080
#define LX_POLLWRNORM 0x100
#define LX_POLLWRBAND 0x200
#define LX_POLLRDHUP 0x2000

/* epoll: the event bits are poll's, and these */
#define LX_EPOLLEXCLUSIVE (1u << 28)
#define LX_EPOLLWAKEUP (1u << 29)
#define LX_EPOLLONESHOT (1u << 30)
#define LX_EPOLLET (1u << 31)
#define LX_EPOLL_CTL_ADD 1
#define LX_EPOLL_CTL_DEL 2
#define LX_EPOLL_CTL_MOD 3
#define LX_EPOLL_CLOEXEC LX_O_CLOEXEC

/* eventfd */
#define LX_EFD_SEMAPHORE 1
#define LX_EFD_NONBLOCK LX_O_NONBLOCK
#define LX_EFD_CLOEXEC LX_O_CLOEXEC

/* sockets: families, types, protocols */
#define LX_AF_UNSPEC 0
#define LX_AF_UNIX 1
#define LX_AF_INET 2
#define LX_AF_INET6 10
#define LX_AF_NETLINK 16
#define LX_AF_PACKET 17
#define LX_SOCK_STREAM 1
#define LX_SOCK_DGRAM 2
#define LX_SOCK_RAW 3
#define LX_SOCK_SEQPACKET 5
#define LX_SOCK_TYPE_MASK 0xf
#define LX_SOCK_NONBLOCK LX_O_NONBLOCK
#define LX_SOCK_CLOEXEC LX_O_CLOEXEC
#define LX_IPPROTO_IP 0
#define LX_IPPROTO_ICMP 1
#define LX_IPPROTO_TCP 6
#define LX_IPPROTO_UDP 17
#define LX_IPPROTO_IPV6 41
#define LX_IPPROTO_ICMPV6 58
#define LX_SHUT_RD 0
#define LX_SHUT_WR 1
#define LX_SHUT_RDWR 2

/* socket options: levels and names */
#define LX_SOL_SOCKET 1
#define LX_SO_DEBUG 1
#define LX_SO_REUSEADDR 2
#define LX_SO_TYPE 3
#define LX_SO_ERROR 4
#define LX_SO_DONTROUTE 5
#define LX_SO_BROADCAST 6
#define LX_SO_SNDBUF 7
#define LX_SO_RCVBUF 8
#define LX_SO_KEEPALIVE 9
#define LX_SO_OOBINLINE 10
#define LX_SO_PRIORITY 12
#define LX_SO_LINGER 13
#define LX_SO_REUSEPORT 15
#define LX_SO_PASSCRED 16
#define LX_SO_PEERCRED 17
#define LX_SO_RCVLOWAT 18
#define LX_SO_SNDLOWAT 19
#define LX_SO_RCVTIMEO_OLD 20
#define LX_SO_SNDTIMEO_OLD 21
#define LX_SO_BINDTODEVICE 25
#define LX_SO_TIMESTAMP_OLD 29
#define LX_SO_ACCEPTCONN 30
#define LX_SO_PEERSEC 31
#define LX_SO_SNDBUFFORCE 32
#define LX_SO_RCVBUFFORCE 33
#define LX_SO_PASSSEC 34
#define LX_SO_MARK 36
#define LX_SO_PROTOCOL 38
#define LX_SO_DOMAIN 39
#define LX_SO_RCVTIMEO_NEW 66
#define LX_SO_SNDTIMEO_NEW 67
#define LX_IP_TOS 1
#define LX_IP_TTL 2
#define LX_IP_HDRINCL 3
#define LX_IP_PKTINFO 8
#define LX_IP_MTU_DISCOVER 10
#define LX_IP_RECVERR 11
#define LX_IP_RECVTTL 12
#define LX_IP_RECVTOS 13
#define LX_IP_BIND_ADDRESS_NO_PORT 24
#define LX_IP_MULTICAST_IF 32
#define LX_IP_MULTICAST_TTL 33
#define LX_IP_MULTICAST_LOOP 34
#define LX_IP_ADD_MEMBERSHIP 35
#define LX_IP_DROP_MEMBERSHIP 36
#define LX_TCP_NODELAY 1
#define LX_TCP_MAXSEG 2
#define LX_TCP_CORK 3
#define LX_TCP_KEEPIDLE 4
#define LX_TCP_KEEPINTVL 5
#define LX_TCP_KEEPCNT 6
#define LX_TCP_INFO 11
#define LX_TCP_QUICKACK 12
#define LX_TCP_CONGESTION 13
#define LX_TCP_USER_TIMEOUT 18
#define LX_TCP_FASTOPEN 23
#define LX_TCP_NOTSENT_LOWAT 25
#define LX_TCP_FASTOPEN_CONNECT 30
#define LX_IPV6_UNICAST_HOPS 16
#define LX_IPV6_MULTICAST_HOPS 18
#define LX_IPV6_MTU_DISCOVER 23
#define LX_IPV6_RECVERR 25
#define LX_IPV6_V6ONLY 26
#define LX_IPV6_RECVPKTINFO 49
#define LX_IPV6_RECVHOPLIMIT 51
#define LX_IPV6_HOPLIMIT 52
#define LX_IPV6_TCLASS 67
#define LX_SOL_RAW 255
#define LX_ICMP_FILTER 1

/* send and receive flags */
#define LX_MSG_OOB 0x1
#define LX_MSG_PEEK 0x2
#define LX_MSG_DONTROUTE 0x4
#define LX_MSG_CTRUNC 0x8
#define LX_MSG_TRUNC 0x20
#define LX_MSG_DONTWAIT 0x40
#define LX_MSG_EOR 0x80
#define LX_MSG_WAITALL 0x100
#define LX_MSG_CONFIRM 0x800
#define LX_MSG_ERRQUEUE 0x2000
#define LX_MSG_NOSIGNAL 0x4000
#define LX_MSG_MORE 0x8000
#define LX_MSG_WAITFORONE 0x10000
#define LX_MSG_CMSG_CLOEXEC 0x40000000

/* control messages */
#define LX_SCM_RIGHTS 1
#define LX_SCM_CREDENTIALS 2

typedef struct {
    int64_t tv_sec;
    int64_t tv_nsec;
} lx_timespec;

typedef struct {
    int64_t tv_sec;
    int64_t tv_usec;
} lx_timeval;

typedef struct {
    uint64_t st_dev;
    uint64_t st_ino;
    uint32_t st_mode;
    uint32_t st_nlink;
    uint32_t st_uid;
    uint32_t st_gid;
    uint64_t st_rdev;
    uint64_t pad1;
    int64_t st_size;
    int32_t st_blksize;
    int32_t pad2;
    int64_t st_blocks;
    int64_t st_atime_;
    uint64_t st_atime_nsec;
    int64_t st_mtime_;
    uint64_t st_mtime_nsec;
    int64_t st_ctime_;
    uint64_t st_ctime_nsec;
    uint32_t unused4, unused5;
} lx_stat;

typedef struct {
    int64_t tv_sec;
    uint32_t tv_nsec;
    int32_t reserved;
} lx_statx_ts;

typedef struct {
    uint32_t stx_mask;
    uint32_t stx_blksize;
    uint64_t stx_attributes;
    uint32_t stx_nlink;
    uint32_t stx_uid;
    uint32_t stx_gid;
    uint16_t stx_mode;
    uint16_t spare0;
    uint64_t stx_ino;
    uint64_t stx_size;
    uint64_t stx_blocks;
    uint64_t stx_attributes_mask;
    lx_statx_ts stx_atime, stx_btime, stx_ctime, stx_mtime;
    uint32_t stx_rdev_major, stx_rdev_minor, stx_dev_major, stx_dev_minor;
    uint64_t stx_mnt_id;
    uint32_t stx_dio_mem_align, stx_dio_offset_align;
    uint64_t spare3[12];
} lx_statx;

#define LX_STATX_BASIC_STATS 0x7ff
#define LX_STATX_MNT_ID 0x1000
#define LX_STATX_MNT_ID_UNIQUE 0x4000
#define LX_STATX_ATTR_MOUNT_ROOT 0x2000

typedef struct {
    char sysname[65], nodename[65], release[65], version[65], machine[65], domainname[65];
} lx_utsname;

typedef struct {
    uint32_t c_iflag, c_oflag, c_cflag, c_lflag;
    uint8_t c_line;
    uint8_t c_cc[19];
} lx_termios;

typedef struct {
    lx_termios t;
    uint32_t c_ispeed, c_ospeed;
} lx_termios2;

typedef struct {
    uint16_t ws_row, ws_col, ws_xpixel, ws_ypixel;
} lx_winsize;

typedef struct {
    uint64_t rlim_cur, rlim_max;
} lx_rlimit;

typedef struct {
    uint64_t base;
    uint64_t len;
} lx_iovec;

typedef struct {
    int32_t fd;
    int16_t events;
    int16_t revents;
} lx_pollfd;

/* arm64's struct epoll_event is not packed (x86-64's is). */
typedef struct {
    uint32_t events;
    uint32_t pad;
    uint64_t data;
} lx_epoll_event;

typedef struct {
    uint64_t handler;
    uint64_t flags;
    uint64_t restorer;
    uint64_t mask;
} lx_sigaction;

/* ---- signal delivery (ksignal.c): arm64's layouts and values -------------
 * The frame a handler gets (rt_sigframe: siginfo, then a ucontext whose
 * mcontext holds the registers and, in __reserved, the FP/SIMD record and
 * an end marker), checked against Linux byte for byte (tests/signals.c). */
#define LX_SIGSTKFLT 16
#define LX_SIGURG 23
#define LX_SIGXCPU 24
#define LX_SIGXFSZ 25
#define LX_SIGVTALRM 26
#define LX_SIGPROF 27
#define LX_SIGIO 29
#define LX_SIGPWR 30
#define LX_SIGSYS 31
#define LX_SIGRTMIN 32
#define LX_SS_ONSTACK 1
#define LX_SS_DISABLE 2
#define LX_SS_AUTODISARM (1u << 31)
#define LX_MINSIGSTKSZ 5120
/* What a call that a signal interrupted asks of the delivery (programs
 * never see these): restart it, or fail with EINTR, as arm64's do_signal
 * decides from the handler's SA_RESTART. */
#define LX_ERESTARTSYS 512
#define LX_ERESTARTNOINTR 513
#define LX_ERESTARTNOHAND 514
#define LX_ERESTART_RESTARTBLOCK 516
/* si_code */
#define LX_SI_USER 0
#define LX_SI_KERNEL 0x80
#define LX_SI_QUEUE (-1)
#define LX_SI_TIMER (-2)
#define LX_SI_TKILL (-6)
#define LX_CLD_EXITED 1
#define LX_CLD_KILLED 2
#define LX_CLD_DUMPED 3
#define LX_CLD_STOPPED 5
#define LX_CLD_CONTINUED 6
#define LX_TRAP_BRKPT 1
#define LX_ILL_ILLOPC 1
#define LX_SYS_USER_DISPATCH 2
#define LX_AUDIT_ARCH_AARCH64 0xc00000b7u
/* waitid */
#define LX_WSTOPPED 2
#define LX_WEXITED 4
#define LX_WNOWAIT 0x01000000
#define LX_WNOTHREAD 0x20000000
#define LX_WCLONE 0x80000000u
#define LX_P_ALL 0
#define LX_P_PID 1
#define LX_P_PGID 2
#define LX_P_PIDFD 3
#define LX_PIDFD_NONBLOCK LX_O_NONBLOCK
/* timers */
#define LX_ITIMER_REAL 0
#define LX_ITIMER_VIRTUAL 1
#define LX_ITIMER_PROF 2
#define LX_SIGEV_SIGNAL 0
#define LX_SIGEV_NONE 1
#define LX_SIGEV_THREAD 2
#define LX_SIGEV_THREAD_ID 4
/* prctl */
#define LX_PR_SET_PDEATHSIG 1
#define LX_PR_GET_PDEATHSIG 2
#define LX_PR_SET_SYSCALL_USER_DISPATCH 59
#define LX_PR_SYS_DISPATCH_OFF 0
#define LX_PR_SYS_DISPATCH_ON 1
#define LX_PR_SYS_DISPATCH_INCLUSIVE_ON 2
#define LX_SYSCALL_DISPATCH_FILTER_ALLOW 0
#define LX_SYSCALL_DISPATCH_FILTER_BLOCK 1

typedef struct {
    int32_t si_signo, si_errno, si_code, _pad;
    union {
        struct { int32_t pid; uint32_t uid; } kill;                       /* SI_USER, SI_KERNEL */
        struct { int32_t tid, overrun; uint64_t value; } timer;           /* SI_TIMER */
        struct { int32_t pid; uint32_t uid; uint64_t value; } rt;         /* SI_QUEUE, SI_TKILL */
        struct { int32_t pid; uint32_t uid; int32_t status, _p; int64_t utime, stime; } chld;
        struct { uint64_t addr; } fault;                                  /* SIGTRAP, SIGILL */
        struct { uint64_t call_addr; int32_t syscall; uint32_t arch; } sys;   /* SIGSYS */
        uint8_t raw[112];
    } u;
} lx_siginfo;   /* 128 bytes */

typedef struct {
    uint64_t ss_sp;
    int32_t ss_flags, _pad;
    uint64_t ss_size;
} lx_stack;

typedef struct {
    uint32_t magic, size;
} lx_aarch64_ctx;
#define LX_FPSIMD_MAGIC 0x46508001u
typedef struct {
    lx_aarch64_ctx head;
    uint32_t fpsr, fpcr;
    __uint128_t vregs[32];
} lx_fpsimd_context;   /* 528 */

typedef struct {
    uint64_t fault_address;
    uint64_t regs[31];
    uint64_t sp, pc, pstate;
    uint8_t reserved[4096] __attribute__((aligned(16)));
} lx_sigcontext;

typedef struct {
    uint64_t uc_flags;
    uint64_t uc_link;
    lx_stack uc_stack;
    uint64_t uc_sigmask;
    uint8_t unused[120];
    lx_sigcontext uc_mcontext __attribute__((aligned(16)));
} lx_ucontext;

typedef struct {
    lx_siginfo info;
    lx_ucontext uc;
} lx_rt_sigframe;

_Static_assert(sizeof(lx_siginfo) == 128, "siginfo");
_Static_assert(sizeof(lx_ucontext) == 4560, "ucontext");
_Static_assert(sizeof(lx_rt_sigframe) == 4688, "rt_sigframe");
_Static_assert(__builtin_offsetof(lx_rt_sigframe, uc.uc_mcontext.regs) == 128 + 184, "regs");
_Static_assert(__builtin_offsetof(lx_rt_sigframe, uc.uc_mcontext.reserved) == 592, "reserved");

typedef struct {
    lx_timeval it_interval, it_value;
} lx_itimerval;
typedef struct {
    lx_timespec it_interval, it_value;
} lx_itimerspec;
typedef struct {
    uint64_t sigev_value;
    int32_t sigev_signo, sigev_notify;
    int32_t sigev_tid;
    int32_t _pad[11];
} lx_sigevent;

typedef struct {
    int64_t uptime;
    uint64_t loads[3];
    uint64_t totalram, freeram, sharedram, bufferram, totalswap, freeswap;
    uint16_t procs, pad;
    uint32_t pad2;
    uint64_t totalhigh, freehigh;
    uint32_t mem_unit;
    uint32_t pad3;
} lx_sysinfo;

typedef struct {
    lx_timeval ru_utime, ru_stime;
    int64_t rest[14];
} lx_rusage;

/* Socket addresses. The family is a host-order 16-bit word; ports and IPv4
 * addresses are in network order. */
typedef struct {
    uint16_t family;
    char data[14];
} lx_sockaddr;

typedef struct {
    uint16_t sin_family;
    uint16_t sin_port;
    uint32_t sin_addr;
    uint8_t sin_zero[8];
} lx_sockaddr_in;

typedef struct {
    uint16_t sin6_family;
    uint16_t sin6_port;
    uint32_t sin6_flowinfo;
    uint8_t sin6_addr[16];
    uint32_t sin6_scope_id;
} lx_sockaddr_in6;

#define LX_UNIX_PATH_MAX 108
typedef struct {
    uint16_t sun_family;
    char sun_path[LX_UNIX_PATH_MAX];
} lx_sockaddr_un;

typedef struct {
    uint16_t ss_family;
    uint8_t data[126];
} lx_sockaddr_storage;

typedef struct {
    uint64_t msg_name;
    uint32_t msg_namelen;
    uint32_t pad1;
    uint64_t msg_iov;
    uint64_t msg_iovlen;
    uint64_t msg_control;
    uint64_t msg_controllen;
    int32_t msg_flags;
    uint32_t pad2;
} lx_msghdr;

typedef struct {
    lx_msghdr msg_hdr;
    uint32_t msg_len;
    uint32_t pad;
} lx_mmsghdr;

typedef struct {
    uint64_t cmsg_len;      /* header and data */
    int32_t cmsg_level;
    int32_t cmsg_type;
} lx_cmsghdr;

#define LX_CMSG_ALIGN(n) (((n) + 7) & ~(uint64_t)7)
#define LX_CMSG_SPACE(n) (sizeof(lx_cmsghdr) + LX_CMSG_ALIGN(n))
#define LX_CMSG_LEN(n) (sizeof(lx_cmsghdr) + (n))

typedef struct {
    int32_t pid;
    uint32_t uid, gid;
} lx_ucred;

typedef struct {
    int32_t l_onoff, l_linger;
} lx_linger;

typedef struct {
    char ifr_name[16];
    union {
        lx_sockaddr addr;
        int16_t flags;
        int32_t ivalue;
        uint8_t pad[24];
    } u;
} lx_ifreq;

typedef struct {
    int32_t ifc_len;
    uint32_t pad;
    uint64_t ifc_buf;
} lx_ifconf;

#define LX_IFF_UP 0x1
#define LX_IFF_BROADCAST 0x2
#define LX_IFF_LOOPBACK 0x8
#define LX_IFF_RUNNING 0x40
#define LX_IFF_MULTICAST 0x1000

/* The syscall numbers (asm-generic, as arm64 uses them). */
enum {
    NR_timerfd_create = 85, NR_timerfd_settime = 86, NR_timerfd_gettime = 87,
    NR_getcwd = 17, NR_eventfd2 = 19, NR_epoll_create1 = 20, NR_epoll_ctl = 21, NR_epoll_pwait = 22,
    NR_dup = 23, NR_dup3 = 24, NR_fcntl = 25, NR_inotify_init1 = 26, NR_ioctl = 29, NR_flock = 32,
    NR_mknodat = 33, NR_mkdirat = 34, NR_unlinkat = 35, NR_symlinkat = 36, NR_linkat = 37,
    NR_renameat = 38, NR_umount2 = 39, NR_mount = 40, NR_statfs = 43, NR_fstatfs = 44, NR_truncate = 45, NR_ftruncate = 46,
    NR_fallocate = 47, NR_faccessat = 48, NR_chdir = 49, NR_fchdir = 50, NR_chroot = 51, NR_fchmod = 52,
    NR_fchmodat = 53, NR_fchownat = 54, NR_fchown = 55, NR_openat = 56, NR_close = 57, NR_pipe2 = 59,
    NR_getdents64 = 61, NR_lseek = 62, NR_read = 63, NR_write = 64, NR_readv = 65, NR_writev = 66,
    NR_pread64 = 67, NR_pwrite64 = 68, NR_preadv = 69, NR_pwritev = 70, NR_sendfile = 71,
    NR_pselect6 = 72, NR_ppoll = 73, NR_readlinkat = 78, NR_newfstatat = 79, NR_fstat = 80, NR_sync = 81,
    NR_fsync = 82, NR_fdatasync = 83, NR_utimensat = 88, NR_capget = 90, NR_capset = 91,
    NR_personality = 92, NR_exit = 93, NR_exit_group = 94, NR_waitid = 95, NR_set_tid_address = 96,
    NR_futex = 98, NR_set_robust_list = 99, NR_get_robust_list = 100, NR_nanosleep = 101,
    NR_getitimer = 102, NR_setitimer = 103, NR_clock_gettime = 113, NR_clock_getres = 114,
    NR_clock_nanosleep = 115, NR_sched_setparam = 118, NR_sched_setscheduler = 119,
    NR_sched_getscheduler = 120, NR_sched_getparam = 121, NR_sched_setaffinity = 122,
    NR_sched_getaffinity = 123, NR_sched_yield = 124, NR_sched_get_priority_max = 125,
    NR_sched_get_priority_min = 126, NR_kill = 129, NR_tkill = 130, NR_tgkill = 131, NR_sigaltstack = 132,
    NR_rt_sigsuspend = 133, NR_rt_sigaction = 134, NR_rt_sigprocmask = 135, NR_rt_sigpending = 136,
    NR_rt_sigtimedwait = 137, NR_rt_sigreturn = 139, NR_setpriority = 140, NR_getpriority = 141,
    NR_setregid = 143, NR_setgid = 144, NR_setreuid = 145, NR_setuid = 146, NR_setresuid = 147,
    NR_getresuid = 148, NR_setresgid = 149, NR_getresgid = 150, NR_setfsuid = 151, NR_setfsgid = 152,
    NR_times = 153, NR_setpgid = 154, NR_getpgid = 155, NR_getsid = 156, NR_setsid = 157,
    NR_getgroups = 158, NR_setgroups = 159, NR_uname = 160, NR_sethostname = 161, NR_getrlimit = 163,
    NR_setrlimit = 164, NR_getrusage = 165, NR_umask = 166, NR_prctl = 167, NR_getcpu = 168,
    NR_gettimeofday = 169, NR_getpid = 172, NR_getppid = 173, NR_getuid = 174, NR_geteuid = 175,
    NR_getgid = 176, NR_getegid = 177, NR_gettid = 178, NR_sysinfo = 179, NR_socket = 198,
    NR_socketpair = 199, NR_bind = 200, NR_listen = 201, NR_accept = 202, NR_connect = 203,
    NR_getsockname = 204, NR_getpeername = 205, NR_sendto = 206, NR_recvfrom = 207, NR_setsockopt = 208,
    NR_getsockopt = 209, NR_shutdown = 210, NR_sendmsg = 211, NR_recvmsg = 212, NR_brk = 214,
    NR_munmap = 215, NR_mremap = 216, NR_clone = 220, NR_execve = 221, NR_mmap = 222, NR_fadvise64 = 223,
    NR_mprotect = 226, NR_msync = 227, NR_mlock = 228, NR_munlock = 229, NR_mlockall = 230,
    NR_munlockall = 231, NR_mincore = 232, NR_madvise = 233, NR_accept4 = 242, NR_recvmmsg = 243,
    NR_wait4 = 260, NR_prlimit64 = 261, NR_sendmmsg = 269, NR_renameat2 = 276, NR_seccomp = 277,
    NR_getrandom = 278,
    NR_memfd_create = 279, NR_membarrier = 283, NR_copy_file_range = 285, NR_statx = 291, NR_rseq = 293,
    NR_pidfd_open = 434, NR_clone3 = 435, NR_close_range = 436, NR_openat2 = 437, NR_faccessat2 = 439,
    NR_epoll_pwait2 = 441, NR_max = 512
};
