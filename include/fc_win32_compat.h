/*
 * fastcontrol: Win32 POSIX, Threading, Socket, and Subprocess Compatibility Layer
 * Copyright (c) 2026 Siraj Qazi
 * MIT License
 *
 * Targets clang-cl (VS2022 MSVC ABI, static /MT CRT, Windows SDK 10.0.22000.0, C17).
 * Zero external non-OS DLL dependencies (uses only OS ws2_32, bcrypt, advapi32, kernel32).
 */

#ifndef FASTCONTROL_WIN32_COMPAT_H
#define FASTCONTROL_WIN32_COMPAT_H

#ifndef _WIN32

#include <unistd.h>

#ifdef __cplusplus
extern "C" {
#endif

static inline int fc_win32_net_init(void) { return 0; }
static inline int fc_wakeup_pipe(int fds[2]) { return pipe(fds); }

#ifdef __cplusplus
}
#endif

#else /* _WIN32 */

#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS 1
#endif
#ifndef _CRT_NONSTDC_NO_DEPRECATE
#define _CRT_NONSTDC_NO_DEPRECATE 1
#endif
#ifndef _WINSOCK_DEPRECATED_NO_WARNINGS
#define _WINSOCK_DEPRECATED_NO_WARNINGS 1
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN 1
#endif
#ifndef NOMINMAX
#define NOMINMAX 1
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <bcrypt.h>

#include <ctype.h>
#include <direct.h>
#include <errno.h>
#include <fcntl.h>
#include <io.h>
#include <limits.h>
#include <process.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Standard POSIX Integer & Descriptor Types ---- */

#if !defined(_SSIZE_T_DEFINED) && !defined(__MINGW32__)
#define _SSIZE_T_DEFINED 1
typedef intptr_t ssize_t;
#endif

#ifndef _PID_T_DEFINED
#define _PID_T_DEFINED 1
typedef int pid_t;
#endif

#ifndef _UID_T_DEFINED
#define _UID_T_DEFINED 1
typedef unsigned int uid_t;
typedef unsigned int gid_t;
#endif

#ifndef _MODE_T_DEFINED
#define _MODE_T_DEFINED 1
typedef unsigned int mode_t;
#endif

#ifndef _NFDS_T_DEFINED
#define _NFDS_T_DEFINED 1
typedef unsigned long nfds_t;
#endif

#ifndef STDIN_FILENO
#define STDIN_FILENO 0
#endif
#ifndef STDOUT_FILENO
#define STDOUT_FILENO 1
#endif
#ifndef STDERR_FILENO
#define STDERR_FILENO 2
#endif

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif
#ifndef NAME_MAX
#define NAME_MAX 255
#endif

/* ---- Access Mode Constants ---- */

#ifndef F_OK
#define F_OK 0
#endif
#ifndef X_OK
#define X_OK 1
#endif
#ifndef W_OK
#define W_OK 2
#endif
#ifndef R_OK
#define R_OK 4
#endif

/* ---- Open & Fcntl Constants ---- */

#ifndef O_CLOEXEC
#define O_CLOEXEC   0x00100000
#endif
#ifndef O_NONBLOCK
#define O_NONBLOCK  0x00200000
#endif
#ifndef O_NOFOLLOW
#define O_NOFOLLOW  0x00400000
#endif
#ifndef O_DIRECTORY
#define O_DIRECTORY 0x00800000
#endif
#ifndef O_SYNC
#define O_SYNC      0x01000000
#endif

#ifndef F_GETFD
#define F_GETFD         1
#define F_SETFD         2
#define F_GETFL         3
#define F_SETFL         4
#define F_GETLK         5
#define F_SETLK         6
#define F_SETLKW        7
#define F_DUPFD         8
#define F_DUPFD_CLOEXEC 9
#endif

#ifndef FD_CLOEXEC
#define FD_CLOEXEC 1
#endif

#ifndef F_RDLCK
#define F_RDLCK 0
#define F_WRLCK 1
#define F_UNLCK 2
#endif

struct flock {
    short l_type;
    short l_whence;
    int64_t l_start;
    int64_t l_len;
    pid_t l_pid;
};

#ifndef LOCK_SH
#define LOCK_SH 1
#define LOCK_EX 2
#define LOCK_NB 4
#define LOCK_UN 8
#endif

/* ---- Stat Struct (64-bit size, 64-bit mtime + 100ns nsec) & Mode Macros ---- */

#ifndef _S_IFLNK
#define _S_IFLNK 0120000
#endif

#ifndef S_ISDIR
#define S_ISDIR(m)  (((m) & _S_IFMT) == _S_IFDIR)
#endif
#ifndef S_ISREG
#define S_ISREG(m)  (((m) & _S_IFMT) == _S_IFREG)
#endif
#ifndef S_ISLNK
#define S_ISLNK(m)  (((m) & _S_IFMT) == _S_IFLNK)
#endif
#ifndef S_ISSOCK
#define S_ISSOCK(m) (0)
#endif
#ifndef S_ISCHR
#define S_ISCHR(m)  (((m) & _S_IFMT) == _S_IFCHR)
#endif
#ifndef S_ISFIFO
#define S_ISFIFO(m) (((m) & _S_IFMT) == _S_IFIFO)
#endif

struct fc_stat {
    uint64_t st_dev;
    uint64_t st_ino;
    unsigned short st_mode;
    short st_nlink;
    uid_t st_uid;
    gid_t st_gid;
    uint64_t st_rdev;
    int64_t st_size;
    int64_t st_atime;
    int64_t st_mtime;
    int64_t st_ctime;
    int64_t st_mtime_nsec;
};

/* ---- Socket & Poll Constants ---- */

#ifndef SHUT_RD
#define SHUT_RD   SD_RECEIVE
#endif
#ifndef SHUT_WR
#define SHUT_WR   SD_SEND
#endif
#ifndef SHUT_RDWR
#define SHUT_RDWR SD_BOTH
#endif

#ifndef MSG_DONTWAIT
#define MSG_DONTWAIT 0x40000000
#endif
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0x20000000
#endif
#ifndef SO_NOSIGPIPE
#define SO_NOSIGPIPE 0x1022
#endif
#ifndef ESHUTDOWN
#define ESHUTDOWN 143
#endif

struct iovec {
    void *iov_base;
    size_t iov_len;
};

struct fc_pollfd {
    int fd;
    short events;
    short revents;
};

/* ---- Wait & Signal Constants ---- */

#ifndef WNOHANG
#define WNOHANG   1
#endif
#ifndef WUNTRACED
#define WUNTRACED 2
#endif

#ifndef WIFEXITED
#define WIFEXITED(s)   (((s) & 0x7F) == 0)
#endif
#ifndef WEXITSTATUS
#define WEXITSTATUS(s) (((s) >> 8) & 0xFF)
#endif
#ifndef WIFSIGNALED
#define WIFSIGNALED(s) (((s) & 0x7F) != 0 && ((s) & 0x7F) != 0x7F)
#endif
#ifndef WTERMSIG
#define WTERMSIG(s)    ((s) & 0x7F)
#endif

#ifndef SIGHUP
#define SIGHUP  1
#endif
#ifndef SIGQUIT
#define SIGQUIT 3
#endif
#ifndef SIGKILL
#define SIGKILL 9
#endif
#ifndef SIGUSR1
#define SIGUSR1 10
#endif
#ifndef SIGUSR2
#define SIGUSR2 12
#endif
#ifndef SIGPIPE
#define SIGPIPE 13
#endif
#ifndef SIGALRM
#define SIGALRM 14
#endif
#ifndef SIGCHLD
#define SIGCHLD 17
#endif

#ifndef _SIGSET_T_DEFINED
#define _SIGSET_T_DEFINED 1
typedef uint64_t sigset_t;
#endif

#ifndef SA_RESTART
#define SA_RESTART 0x10000000
#endif

struct sigaction {
    void (*sa_handler)(int);
    sigset_t sa_mask;
    int sa_flags;
};

/* ---- Mmap & Sysconf Constants ---- */

#ifndef PROT_NONE
#define PROT_NONE  0
#define PROT_READ  1
#define PROT_WRITE 2
#define PROT_EXEC  4
#endif

#ifndef MAP_SHARED
#define MAP_SHARED    1
#define MAP_PRIVATE   2
#define MAP_ANON      0x20
#define MAP_ANONYMOUS 0x20
#define MAP_FAILED    ((void *)-1)
#endif

#ifndef _SC_CLK_TCK
#define _SC_CLK_TCK          2
#define _SC_PAGESIZE         30
#define _SC_NPROCESSORS_ONLN 84
#endif

#ifndef environ
#define environ _environ
#endif

/* ---- Clocks ---- */

#ifndef CLOCK_REALTIME
#define CLOCK_REALTIME      0
#endif
#ifndef CLOCK_MONOTONIC
#define CLOCK_MONOTONIC     1
#endif
#ifndef CLOCK_MONOTONIC_RAW
#define CLOCK_MONOTONIC_RAW 4
#endif

/* ---- Directory Enumeration (dirent) ---- */

#ifndef DT_UNKNOWN
#define DT_UNKNOWN 0
#define DT_FIFO    1
#define DT_CHR     2
#define DT_DIR     4
#define DT_BLK     6
#define DT_REG     8
#define DT_LNK     10
#define DT_SOCK    12
#endif

struct dirent {
    unsigned char d_type;
    char d_name[PATH_MAX];
};

typedef struct FcDir DIR;

DIR *opendir(const char *name);
struct dirent *readdir(DIR *dirp);
int closedir(DIR *dirp);

/* ---- Glob ---- */

#ifndef GLOB_NOMATCH
#define GLOB_NOMATCH 1
#define GLOB_NOSPACE 2
#define GLOB_ABORTED 3
#endif

typedef struct {
    size_t gl_pathc;
    char **gl_pathv;
    size_t gl_offs;
} glob_t;

int glob(const char *pattern, int flags, int (*errfunc)(const char *, int), glob_t *pglob);
void globfree(glob_t *pglob);

/* ---- Passwd Stub ---- */

struct passwd {
    char *pw_name;
    char *pw_dir;
    char *pw_shell;
    uid_t pw_uid;
    gid_t pw_gid;
};

uid_t getuid(void);
uid_t geteuid(void);
pid_t getppid(void);
struct passwd *getpwuid(uid_t uid);

/* ---- Pthreads & Synchronization ---- */

typedef uintptr_t pthread_t;

typedef struct {
    int detachstate;
    size_t stacksize;
} pthread_attr_t;

#ifndef PTHREAD_CREATE_JOINABLE
#define PTHREAD_CREATE_JOINABLE 0
#define PTHREAD_CREATE_DETACHED 1
#endif

typedef struct {
    int type;
} pthread_mutexattr_t;

#ifndef PTHREAD_MUTEX_NORMAL
#define PTHREAD_MUTEX_NORMAL     0
#define PTHREAD_MUTEX_RECURSIVE  1
#define PTHREAD_MUTEX_ERRORCHECK 2
#define PTHREAD_MUTEX_DEFAULT    PTHREAD_MUTEX_NORMAL
#endif

typedef struct {
    SRWLOCK srw;
    int recursive;
    DWORD owner_tid;
    unsigned int rec_count;
} pthread_mutex_t;

#define PTHREAD_MUTEX_INITIALIZER { SRWLOCK_INIT, 0, 0, 0 }

typedef struct {
    int clock_id;
} pthread_condattr_t;

typedef struct {
    CONDITION_VARIABLE cv;
    int clock_id;
} pthread_cond_t;

#define PTHREAD_COND_INITIALIZER { CONDITION_VARIABLE_INIT, 0 }

typedef struct {
    SRWLOCK srw;
    volatile LONG writer_tid;
} pthread_rwlock_t;

typedef struct {
    int unused;
} pthread_rwlockattr_t;

#define PTHREAD_RWLOCK_INITIALIZER { SRWLOCK_INIT, 0 }

typedef INIT_ONCE pthread_once_t;
#define PTHREAD_ONCE_INIT INIT_ONCE_STATIC_INIT

int pthread_attr_init(pthread_attr_t *attr);
int pthread_attr_destroy(pthread_attr_t *attr);
int pthread_attr_setdetachstate(pthread_attr_t *attr, int detachstate);
int pthread_attr_setstacksize(pthread_attr_t *attr, size_t stacksize);

int pthread_create(pthread_t *thread,
                   const pthread_attr_t *attr,
                   void *(*start_routine)(void *),
                   void *arg);
int pthread_join(pthread_t thread, void **retval);
int pthread_detach(pthread_t thread);
pthread_t pthread_self(void);
int pthread_equal(pthread_t t1, pthread_t t2);
int sched_yield(void);

int pthread_mutexattr_init(pthread_mutexattr_t *attr);
int pthread_mutexattr_destroy(pthread_mutexattr_t *attr);
int pthread_mutexattr_settype(pthread_mutexattr_t *attr, int type);

int pthread_mutex_init(pthread_mutex_t *mutex, const pthread_mutexattr_t *attr);
int pthread_mutex_destroy(pthread_mutex_t *mutex);
int pthread_mutex_lock(pthread_mutex_t *mutex);
int pthread_mutex_trylock(pthread_mutex_t *mutex);
int pthread_mutex_unlock(pthread_mutex_t *mutex);

int pthread_condattr_init(pthread_condattr_t *attr);
int pthread_condattr_destroy(pthread_condattr_t *attr);
int pthread_condattr_setclock(pthread_condattr_t *attr, int clock_id);

int pthread_cond_init(pthread_cond_t *cond, const pthread_condattr_t *attr);
int pthread_cond_destroy(pthread_cond_t *cond);
int pthread_cond_wait(pthread_cond_t *cond, pthread_mutex_t *mutex);
int pthread_cond_timedwait(pthread_cond_t *cond,
                           pthread_mutex_t *mutex,
                           const struct timespec *abstime);
int pthread_cond_signal(pthread_cond_t *cond);
int pthread_cond_broadcast(pthread_cond_t *cond);

int pthread_rwlock_init(pthread_rwlock_t *rwlock, const pthread_rwlockattr_t *attr);
int pthread_rwlock_destroy(pthread_rwlock_t *rwlock);
int pthread_rwlock_rdlock(pthread_rwlock_t *rwlock);
int pthread_rwlock_wrlock(pthread_rwlock_t *rwlock);
int pthread_rwlock_unlock(pthread_rwlock_t *rwlock);

int pthread_once(pthread_once_t *once_control, void (*init_routine)(void));

/* ---- Clocks & Sleep ---- */

int clock_gettime(int clk_id, struct timespec *tp);
int nanosleep(const struct timespec *req, struct timespec *rem);
int usleep(unsigned int usec);
unsigned int sleep(unsigned int seconds);
int gettimeofday(struct timeval *tv, void *tz);
struct tm *localtime_r(const time_t *timep, struct tm *result);
struct tm *gmtime_r(const time_t *timep, struct tm *result);
time_t timegm(struct tm *tm);

/* ---- Strings & Memory Search ---- */

char *strcasestr(const char *haystack, const char *needle);
char *strndup(const char *s, size_t n);
char *fc_win_strdup(const char *s);
void *memmem(const void *haystack, size_t haystacklen, const void *needle, size_t needlelen);
char *strtok_r(char *str, const char *delim, char **saveptr);
ssize_t getline(char **lineptr, size_t *n, FILE *stream);

/* ---- WinSock2, Unified FD Dispatcher & Wakeup Socketpairs ---- */

#define FC_SOCK_FD_BASE 0x20000000
#define FC_MAX_SOCK_FDS 4096

int fc_win32_net_init(void);
bool fc_win_is_socket(int fd);
SOCKET fc_win_fd_to_socket(int fd);

/*
 * IMPORTANT PIPE CONTRACT ON WINDOWS:
 * - fc_wakeup_pipe(fds) / fc_pipe_socketpair(fds): creates a non-inheritable loopback
 *   TCP 127.0.0.1 socketpair with TCP_NODELAY. Use for wakeup/stop pipes polled
 *   alongside sockets (allows a single blocking WSAPoll(..., -1) with 0.0% idle CPU).
 * - pipe(fds) / fc_win_pipe(fds): creates a Win32 CRT anonymous pipe (_pipe, binary,
 *   non-inheritable). Use for subprocess stdin/stdout/stderr redirected via posix_spawn.
 *   Supports fcntl(O_NONBLOCK), read(), write(), close(), and mixed poll().
 */
int fc_pipe_socketpair(int fds[2]);
int fc_wakeup_pipe(int fds[2]);
int fc_win_pipe(int fds[2]);
int socketpair(int domain, int type, int protocol, int sv[2]);

int fc_win_socket(int domain, int type, int protocol);
int fc_win_bind(int fd, const struct sockaddr *addr, socklen_t addrlen);
int fc_win_listen(int fd, int backlog);
int fc_win_accept(int fd, struct sockaddr *addr, socklen_t *addrlen);
int fc_win_connect(int fd, const struct sockaddr *addr, socklen_t addrlen);
ssize_t fc_win_send(int fd, const void *buf, size_t len, int flags);
ssize_t fc_win_recv(int fd, void *buf, size_t len, int flags);
ssize_t fc_win_sendto(int fd,
                      const void *buf,
                      size_t len,
                      int flags,
                      const struct sockaddr *dest_addr,
                      socklen_t addrlen);
ssize_t fc_win_recvfrom(int fd,
                        void *buf,
                        size_t len,
                        int flags,
                        struct sockaddr *src_addr,
                        socklen_t *addrlen);
int fc_win_shutdown(int fd, int how);
int fc_win_setsockopt(int fd, int level, int optname, const void *optval, socklen_t optlen);
int fc_win_getsockopt(int fd, int level, int optname, void *optval, socklen_t *optlen);
int fc_win_getsockname(int fd, struct sockaddr *addr, socklen_t *addrlen);
int fc_win_getpeername(int fd, struct sockaddr *addr, socklen_t *addrlen);
int fc_win_gethostname(char *name, size_t len);

int fc_win_poll(struct fc_pollfd *fds, nfds_t nfds, int timeout_ms);
int fc_win_fcntl(int fd, int cmd, ...);

/* ---- Unified File I/O & Filesystem Wrappers ---- */

int fc_win_open(const char *path, int flags, ...);
int fc_win_close(int fd);
ssize_t fc_win_read(int fd, void *buf, size_t count);
ssize_t fc_win_write(int fd, const void *buf, size_t count);
int64_t fc_win_lseek(int fd, int64_t offset, int whence);
ssize_t pread(int fd, void *buf, size_t count, int64_t offset);
ssize_t pwrite(int fd, const void *buf, size_t count, int64_t offset);
int fsync(int fd);
int flock(int fd, int operation);

int fc_stat(const char *path, struct fc_stat *st);
int fc_win_lstat(const char *path, struct fc_stat *st);
int fc_win_fstat(int fd, struct fc_stat *st);

int fc_win_rename(const char *oldpath, const char *newpath);
int fc_win_mkdir(const char *path, mode_t mode);
int fc_win_rmdir(const char *path);
int fc_win_unlink(const char *path);
int fc_win_chmod(const char *path, mode_t mode);
int fchmod(int fd, mode_t mode);
int fc_win_access(const char *path, int mode);
char *fc_win_getcwd(char *buf, size_t size);
int fc_win_chdir(const char *path);
char *realpath(const char *path, char *resolved_path);
ssize_t readlink(const char *path, char *buf, size_t bufsiz);
int mkstemp(char *tmpl);
char *mkdtemp(char *tmpl);

/* ---- Process, Signals, Env, Mmap & Subprocess Spawn ---- */

int setenv(const char *name, const char *value, int overwrite);
int unsetenv(const char *name);
long sysconf(int name);
void *mmap(void *addr, size_t length, int prot, int flags, int fd, int64_t offset);
int munmap(void *addr, size_t length);

int sigemptyset(sigset_t *set);
int sigaddset(sigset_t *set, int signum);
int sigfillset(sigset_t *set);
int sigaction(int signum, const struct sigaction *act, struct sigaction *oldact);

#ifndef POSIX_SPAWN_RESETIDS
#define POSIX_SPAWN_RESETIDS        0x01
#define POSIX_SPAWN_SETPGROUP       0x02
#define POSIX_SPAWN_SETSIGDEF       0x04
#define POSIX_SPAWN_SETSIGMASK      0x08
#define POSIX_SPAWN_CLOEXEC_DEFAULT 0x4000
#endif

typedef struct FcSpawnAction {
    int kind;
    int fd1;
    int fd2;
    int oflag;
    mode_t mode;
    char *path;
} FcSpawnAction;

typedef struct {
    FcSpawnAction *actions;
    size_t count;
    size_t cap;
    char *chdir_path;
} posix_spawn_file_actions_t;

typedef struct {
    short flags;
    pid_t pgroup;
    sigset_t sigdefault;
    sigset_t sigmask;
} posix_spawnattr_t;

int posix_spawn_file_actions_init(posix_spawn_file_actions_t *fa);
int posix_spawn_file_actions_destroy(posix_spawn_file_actions_t *fa);
int posix_spawn_file_actions_addclose(posix_spawn_file_actions_t *fa, int fd);
int posix_spawn_file_actions_adddup2(posix_spawn_file_actions_t *fa, int fd, int newfd);
int posix_spawn_file_actions_addopen(posix_spawn_file_actions_t *fa,
                                     int fd,
                                     const char *path,
                                     int oflag,
                                     mode_t mode);
int posix_spawn_file_actions_addchdir_np(posix_spawn_file_actions_t *fa, const char *path);
int posix_spawn_file_actions_addchdir(posix_spawn_file_actions_t *fa, const char *path);

int posix_spawnattr_init(posix_spawnattr_t *attr);
int posix_spawnattr_destroy(posix_spawnattr_t *attr);
int posix_spawnattr_setflags(posix_spawnattr_t *attr, short flags);
int posix_spawnattr_setpgroup(posix_spawnattr_t *attr, pid_t pgroup);
int posix_spawnattr_setsigdefault(posix_spawnattr_t *attr, const sigset_t *sigdefault);
int posix_spawnattr_setsigmask(posix_spawnattr_t *attr, const sigset_t *sigmask);

int posix_spawn(pid_t *pid,
                const char *path,
                const posix_spawn_file_actions_t *file_actions,
                const posix_spawnattr_t *attrp,
                char *const argv[],
                char *const envp[]);
int posix_spawnp(pid_t *pid,
                 const char *file,
                 const posix_spawn_file_actions_t *file_actions,
                 const posix_spawnattr_t *attrp,
                 char *const argv[],
                 char *const envp[]);

pid_t waitpid(pid_t pid, int *status, int options);
int kill(pid_t pid, int sig);

/* ---- Function-Like POSIX Redirects (C Compilation Units Only) ---- */

#if !defined(__cplusplus) && !defined(FC_WIN32_COMPAT_IMPL)

#define pollfd fc_pollfd
#define poll(fds, nfds, timeout_ms) fc_win_poll((fds), (nfds), (timeout_ms))
#define pipe(fds) fc_win_pipe((fds))
#define fcntl(...) fc_win_fcntl(__VA_ARGS__)

#define socket(d, t, p) fc_win_socket((d), (t), (p))
#define bind(fd, a, l) fc_win_bind((fd), (a), (l))
#define listen(fd, b) fc_win_listen((fd), (b))
#define accept(fd, a, l) fc_win_accept((fd), (a), (l))
#define connect(fd, a, l) fc_win_connect((fd), (a), (l))
#define send(fd, b, l, f) fc_win_send((fd), (b), (l), (f))
#define recv(fd, b, l, f) fc_win_recv((fd), (b), (l), (f))
#define sendto(fd, b, l, f, a, al) fc_win_sendto((fd), (b), (l), (f), (a), (al))
#define recvfrom(fd, b, l, f, a, al) fc_win_recvfrom((fd), (b), (l), (f), (a), (al))
#define shutdown(fd, h) fc_win_shutdown((fd), (h))
#define setsockopt(fd, lv, op, v, l) fc_win_setsockopt((fd), (lv), (op), (v), (l))
#define getsockopt(fd, lv, op, v, l) fc_win_getsockopt((fd), (lv), (op), (v), (l))
#define getsockname(fd, a, l) fc_win_getsockname((fd), (a), (l))
#define getpeername(fd, a, l) fc_win_getpeername((fd), (a), (l))
#define gethostname(n, l) fc_win_gethostname((n), (l))

#define open(...) fc_win_open(__VA_ARGS__)
#define close(fd) fc_win_close((fd))
#define read(fd, buf, cnt) fc_win_read((fd), (buf), (cnt))
#define write(fd, buf, cnt) fc_win_write((fd), (buf), (cnt))
#define lseek(fd, off, wh) fc_win_lseek((fd), (off), (wh))

#define stat fc_stat
#define lstat(p, s) fc_win_lstat((p), (s))
#define fstat(fd, s) fc_win_fstat((fd), (s))

#define rename(o, n) fc_win_rename((o), (n))
#define mkdir(p, m) fc_win_mkdir((p), (m))
#define rmdir(p) fc_win_rmdir((p))
#define unlink(p) fc_win_unlink((p))
#define chmod(p, m) fc_win_chmod((p), (m))
#define access(p, m) fc_win_access((p), (m))
#define getcwd(b, s) fc_win_getcwd((b), (s))
#define chdir(p) fc_win_chdir((p))

#define strcasecmp(a, b) _stricmp((a), (b))
#define strncasecmp(a, b, n) _strnicmp((a), (b), (n))
#define strdup(s) fc_win_strdup((s))
#define getpid() ((pid_t)_getpid())
#define isatty(fd) _isatty((fd))
#define fdopen(fd, m) _fdopen((fd), (m))
#define fileno(f) _fileno((f))
#define popen(c, m) _popen((c), (m))
#define pclose(f) _pclose((f))

#endif /* !__cplusplus && !FC_WIN32_COMPAT_IMPL */

#ifdef __cplusplus
}
#endif

#endif /* _WIN32 */

#endif /* FASTCONTROL_WIN32_COMPAT_H */
