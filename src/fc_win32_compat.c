/*
 * fastcontrol: Win32 POSIX, Threading, Socket, and Subprocess Compatibility Layer
 * Copyright (c) 2026 Siraj Qazi
 * MIT License
 */

#ifdef _WIN32

#define FC_WIN32_COMPAT_IMPL 1
#include "fc_win32_compat.h"

#include <share.h>

#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

#ifndef WSA_FLAG_NO_HANDLE_INHERIT
#define WSA_FLAG_NO_HANDLE_INHERIT 0x80
#endif

/* ---- Error Mapping Helpers ---- */

static int fc_wsa_to_errno(int wsa_err) {
    switch (wsa_err) {
        case 0:                  return 0;
        case WSAEWOULDBLOCK:     return EAGAIN;
        case WSAEINTR:           return EINTR;
        case WSAEINPROGRESS:
        case WSAEALREADY:        return EINPROGRESS;
        case WSAEMSGSIZE:        return EMSGSIZE;
        case WSAENOBUFS:         return ENOBUFS;
        case WSAECONNREFUSED:    return ECONNREFUSED;
        case WSAECONNRESET:      return ECONNRESET;
        case WSAECONNABORTED:    return ECONNABORTED;
        case WSAETIMEDOUT:       return ETIMEDOUT;
        case WSAENOTCONN:        return ENOTCONN;
        case WSAESHUTDOWN:       return EPIPE;
        case WSAEADDRINUSE:      return EADDRINUSE;
        case WSAEADDRNOTAVAIL:   return EADDRNOTAVAIL;
        case WSAEAFNOSUPPORT:    return EAFNOSUPPORT;
        case WSAEACCES:          return EACCES;
        case WSAEBADF:
        case WSAENOTSOCK:        return EBADF;
        case WSAEINVAL:          return EINVAL;
        case WSAEHOSTUNREACH:
        case WSAHOST_NOT_FOUND:  return EHOSTUNREACH;
        case WSAENETUNREACH:     return ENETUNREACH;
        case WSAEOPNOTSUPP:      return EOPNOTSUPP;
        case WSAEMFILE:          return EMFILE;
        default:                 return EIO;
    }
}

static int fc_winerr_to_errno(DWORD err) {
    switch (err) {
        case ERROR_SUCCESS:            return 0;
        case ERROR_FILE_NOT_FOUND:
        case ERROR_PATH_NOT_FOUND:
        case ERROR_INVALID_DRIVE:
        case ERROR_NO_MORE_FILES:      return ENOENT;
        case ERROR_ACCESS_DENIED:
        case ERROR_SHARING_VIOLATION:
        case ERROR_LOCK_VIOLATION:
        case ERROR_WRITE_PROTECT:      return EACCES;
        case ERROR_ALREADY_EXISTS:
        case ERROR_FILE_EXISTS:        return EEXIST;
        case ERROR_DIR_NOT_EMPTY:      return ENOTEMPTY;
        case ERROR_DIRECTORY:          return ENOTDIR;
        case ERROR_INVALID_HANDLE:     return EBADF;
        case ERROR_NOT_ENOUGH_MEMORY:
        case ERROR_OUTOFMEMORY:        return ENOMEM;
        case ERROR_INVALID_PARAMETER:
        case ERROR_INVALID_NAME:
        case ERROR_BAD_PATHNAME:       return EINVAL;
        case ERROR_BROKEN_PIPE:
        case ERROR_NO_DATA:            return EPIPE;
        case ERROR_FILENAME_EXCED_RANGE: return ENAMETOOLONG;
        case ERROR_DISK_FULL:          return ENOSPC;
        case ERROR_TOO_MANY_OPEN_FILES: return EMFILE;
        default:                       return EIO;
    }
}

/* ---- UTF-8 <-> UTF-16 Conversion Helpers ---- */

static wchar_t *fc_utf8_to_wide_alloc(const char *utf8) {
    if (!utf8) {
        return NULL;
    }
    int need = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, NULL, 0);
    if (need <= 0) {
        return NULL;
    }
    wchar_t *w = (wchar_t *)malloc((size_t)need * sizeof(wchar_t));
    if (!w) {
        return NULL;
    }
    if (MultiByteToWideChar(CP_UTF8, 0, utf8, -1, w, need) <= 0) {
        free(w);
        return NULL;
    }
    return w;
}

static bool fc_wide_to_utf8_buf(const wchar_t *w, char *out, size_t cap) {
    if (!w || !out || cap == 0u) {
        return false;
    }
    int need = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
    if (need <= 0 || (size_t)need > cap) {
        return false;
    }
    return WideCharToMultiByte(CP_UTF8, 0, w, -1, out, (int)cap, NULL, NULL) > 0;
}

static char *fc_wide_to_utf8_alloc(const wchar_t *w) {
    if (!w) {
        return NULL;
    }
    int need = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
    if (need <= 0) {
        return NULL;
    }
    char *s = (char *)malloc((size_t)need);
    if (!s) {
        return NULL;
    }
    if (WideCharToMultiByte(CP_UTF8, 0, w, -1, s, need, NULL, NULL) <= 0) {
        free(s);
        return NULL;
    }
    return s;
}

/* Strip trailing slashes for Win32 stat/attr APIs except for roots like "C:\\" or "\\". */
static wchar_t *fc_utf8_path_to_wide_norm(const char *path) {
    if (!path || path[0] == '\0') {
        return NULL;
    }
    wchar_t *w = fc_utf8_to_wide_alloc(path);
    if (!w) {
        return NULL;
    }
    size_t len = wcslen(w);
    while (len > 1u && (w[len - 1u] == L'/' || w[len - 1u] == L'\\')) {
        if (len == 3u && w[1] == L':') {
            break; /* Keep drive root like C:\ */
        }
        w[--len] = L'\0';
    }
    return w;
}

/* ---- One-Time WinSock2 Initialization ---- */

static INIT_ONCE g_wsa_once = INIT_ONCE_STATIC_INIT;
static int g_wsa_init_rc = -1;

static BOOL CALLBACK fc_wsa_init_cb(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once;
    (void)param;
    (void)ctx;
    WSADATA wsa;
    g_wsa_init_rc = WSAStartup(MAKEWORD(2, 2), &wsa);
    return TRUE;
}

int fc_win32_net_init(void) {
    InitOnceExecuteOnce(&g_wsa_once, fc_wsa_init_cb, NULL, NULL);
    return g_wsa_init_rc;
}

/* ---- Tagged Socket FD Table & CRT Non-Blocking Pipe Tracking ---- */

#define FC_MAX_CRT_FDS 4096

typedef struct FcSockEntry {
    bool in_use;
    SOCKET sock;
    bool nonblock;
    bool cloexec;
} FcSockEntry;

static SRWLOCK g_sock_lock = SRWLOCK_INIT;
static FcSockEntry g_sock_table[FC_MAX_SOCK_FDS];
static int g_sock_cursor = 0;

static SRWLOCK g_crt_lock = SRWLOCK_INIT;
static uint8_t g_crt_nonblock[FC_MAX_CRT_FDS];

static void fc_crt_set_nonblock(int fd, bool nb) {
    if (fd < 0 || fd >= FC_MAX_CRT_FDS) {
        return;
    }
    AcquireSRWLockExclusive(&g_crt_lock);
    g_crt_nonblock[fd] = nb ? 1u : 0u;
    ReleaseSRWLockExclusive(&g_crt_lock);
}

static bool fc_crt_is_nonblock(int fd) {
    if (fd < 0 || fd >= FC_MAX_CRT_FDS) {
        return false;
    }
    AcquireSRWLockShared(&g_crt_lock);
    bool nb = (g_crt_nonblock[fd] != 0u);
    ReleaseSRWLockShared(&g_crt_lock);
    return nb;
}

bool fc_win_is_socket(int fd) {
    return fd >= FC_SOCK_FD_BASE && fd < FC_SOCK_FD_BASE + FC_MAX_SOCK_FDS;
}

SOCKET fc_win_fd_to_socket(int fd) {
    if (!fc_win_is_socket(fd)) {
        return INVALID_SOCKET;
    }
    int idx = fd - FC_SOCK_FD_BASE;
    AcquireSRWLockShared(&g_sock_lock);
    SOCKET s = g_sock_table[idx].in_use ? g_sock_table[idx].sock : INVALID_SOCKET;
    ReleaseSRWLockShared(&g_sock_lock);
    return s;
}

static int fc_sock_alloc(SOCKET s, bool nonblock, bool cloexec) {
    if (s == INVALID_SOCKET) {
        errno = EINVAL;
        return -1;
    }
    AcquireSRWLockExclusive(&g_sock_lock);
    int found = -1;
    for (int i = 0; i < FC_MAX_SOCK_FDS; ++i) {
        int idx = (g_sock_cursor + i) % FC_MAX_SOCK_FDS;
        if (!g_sock_table[idx].in_use) {
            g_sock_table[idx].in_use = true;
            g_sock_table[idx].sock = s;
            g_sock_table[idx].nonblock = nonblock;
            g_sock_table[idx].cloexec = cloexec;
            g_sock_cursor = (idx + 1) % FC_MAX_SOCK_FDS;
            found = FC_SOCK_FD_BASE + idx;
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_sock_lock);
    if (found < 0) {
        errno = EMFILE;
    }
    return found;
}

static bool fc_sock_get_info(int fd, SOCKET *out_s, bool *out_nb, bool *out_ce) {
    if (!fc_win_is_socket(fd)) {
        return false;
    }
    int idx = fd - FC_SOCK_FD_BASE;
    AcquireSRWLockShared(&g_sock_lock);
    bool ok = g_sock_table[idx].in_use;
    if (ok) {
        if (out_s) *out_s = g_sock_table[idx].sock;
        if (out_nb) *out_nb = g_sock_table[idx].nonblock;
        if (out_ce) *out_ce = g_sock_table[idx].cloexec;
    }
    ReleaseSRWLockShared(&g_sock_lock);
    return ok;
}

/* ---- Socket Wrappers ---- */

static SOCKET fc_raw_create_socket(int domain, int type, int protocol) {
    SOCKET s = WSASocketW(domain, type, protocol, NULL, 0,
                          WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
    if (s == INVALID_SOCKET && WSAGetLastError() == WSAEINVAL) {
        s = WSASocketW(domain, type, protocol, NULL, 0, WSA_FLAG_OVERLAPPED);
        if (s != INVALID_SOCKET) {
            (void)SetHandleInformation((HANDLE)s, HANDLE_FLAG_INHERIT, 0);
        }
    }
    return s;
}

int fc_win_socket(int domain, int type, int protocol) {
    if (fc_win32_net_init() != 0) {
        errno = EIO;
        return -1;
    }
    if (domain == AF_UNIX) {
        errno = EAFNOSUPPORT;
        return -1;
    }
    SOCKET s = fc_raw_create_socket(domain, type, protocol);
    if (s == INVALID_SOCKET) {
        errno = fc_wsa_to_errno(WSAGetLastError());
        return -1;
    }
    if (type == SOCK_DGRAM) {
        /* Suppress Windows ICMP Port Unreachable -> WSAECONNRESET on UDP recvfrom. */
        BOOL disable = FALSE;
        DWORD bytes_ret = 0;
        (void)WSAIoctl(s, SIO_UDP_CONNRESET, &disable, sizeof(disable),
                       NULL, 0, &bytes_ret, NULL, NULL);
    }
    int fd = fc_sock_alloc(s, false, true);
    if (fd < 0) {
        closesocket(s);
        return -1;
    }
    return fd;
}

int fc_win_bind(int fd, const struct sockaddr *addr, socklen_t addrlen) {
    SOCKET s = fc_win_fd_to_socket(fd);
    if (s == INVALID_SOCKET) {
        errno = EBADF;
        return -1;
    }
    if (bind(s, addr, (int)addrlen) == SOCKET_ERROR) {
        errno = fc_wsa_to_errno(WSAGetLastError());
        return -1;
    }
    return 0;
}

int fc_win_listen(int fd, int backlog) {
    SOCKET s = fc_win_fd_to_socket(fd);
    if (s == INVALID_SOCKET) {
        errno = EBADF;
        return -1;
    }
    if (listen(s, backlog) == SOCKET_ERROR) {
        errno = fc_wsa_to_errno(WSAGetLastError());
        return -1;
    }
    return 0;
}

int fc_win_accept(int fd, struct sockaddr *addr, socklen_t *addrlen) {
    SOCKET s = fc_win_fd_to_socket(fd);
    if (s == INVALID_SOCKET) {
        errno = EBADF;
        return -1;
    }
    int len = addrlen ? (int)(*addrlen) : 0;
    SOCKET cs = accept(s, addr, addrlen ? &len : NULL);
    if (cs == INVALID_SOCKET) {
        errno = fc_wsa_to_errno(WSAGetLastError());
        return -1;
    }
    if (addrlen) {
        *addrlen = (socklen_t)len;
    }
    (void)SetHandleInformation((HANDLE)cs, HANDLE_FLAG_INHERIT, 0);
    /* Accepted sockets inherit blocking mode of listener on Windows; keep accurate flag. */
    bool parent_nb = false;
    (void)fc_sock_get_info(fd, NULL, &parent_nb, NULL);
    int cfd = fc_sock_alloc(cs, parent_nb, true);
    if (cfd < 0) {
        closesocket(cs);
        return -1;
    }
    return cfd;
}

int fc_win_connect(int fd, const struct sockaddr *addr, socklen_t addrlen) {
    SOCKET s = INVALID_SOCKET;
    bool nb = false;
    if (!fc_sock_get_info(fd, &s, &nb, NULL)) {
        errno = EBADF;
        return -1;
    }
    if (connect(s, addr, (int)addrlen) == SOCKET_ERROR) {
        int werr = WSAGetLastError();
        if (nb && werr == WSAEWOULDBLOCK) {
            errno = EINPROGRESS;
        } else {
            errno = fc_wsa_to_errno(werr);
        }
        return -1;
    }
    return 0;
}

ssize_t fc_win_send(int fd, const void *buf, size_t len, int flags) {
    SOCKET s = INVALID_SOCKET;
    bool nb = false;
    if (!fc_sock_get_info(fd, &s, &nb, NULL)) {
        errno = EBADF;
        return -1;
    }
    bool temp_nb = ((flags & MSG_DONTWAIT) != 0) && !nb;
    int wsa_flags = flags & ~(MSG_DONTWAIT | MSG_NOSIGNAL);
    int chunk = (len > (size_t)INT_MAX) ? INT_MAX : (int)len;
    if (temp_nb) {
        u_long one = 1UL;
        (void)ioctlsocket(s, FIONBIO, &one);
    }
    int rc = send(s, (const char *)buf, chunk, wsa_flags);
    int werr = (rc == SOCKET_ERROR) ? WSAGetLastError() : 0;
    if (temp_nb) {
        u_long zero = 0UL;
        (void)ioctlsocket(s, FIONBIO, &zero);
    }
    if (rc == SOCKET_ERROR) {
        errno = fc_wsa_to_errno(werr);
        return -1;
    }
    return (ssize_t)rc;
}

ssize_t fc_win_recv(int fd, void *buf, size_t len, int flags) {
    SOCKET s = INVALID_SOCKET;
    bool nb = false;
    if (!fc_sock_get_info(fd, &s, &nb, NULL)) {
        errno = EBADF;
        return -1;
    }
    bool temp_nb = ((flags & MSG_DONTWAIT) != 0) && !nb;
    int wsa_flags = flags & ~(MSG_DONTWAIT | MSG_NOSIGNAL);
    int chunk = (len > (size_t)INT_MAX) ? INT_MAX : (int)len;
    if (temp_nb) {
        u_long one = 1UL;
        (void)ioctlsocket(s, FIONBIO, &one);
    }
    int rc = recv(s, (char *)buf, chunk, wsa_flags);
    int werr = (rc == SOCKET_ERROR) ? WSAGetLastError() : 0;
    if (temp_nb) {
        u_long zero = 0UL;
        (void)ioctlsocket(s, FIONBIO, &zero);
    }
    if (rc == SOCKET_ERROR) {
        errno = fc_wsa_to_errno(werr);
        return -1;
    }
    return (ssize_t)rc;
}

ssize_t fc_win_sendto(int fd,
                      const void *buf,
                      size_t len,
                      int flags,
                      const struct sockaddr *dest_addr,
                      socklen_t addrlen) {
    SOCKET s = INVALID_SOCKET;
    bool nb = false;
    if (!fc_sock_get_info(fd, &s, &nb, NULL)) {
        errno = EBADF;
        return -1;
    }
    bool temp_nb = ((flags & MSG_DONTWAIT) != 0) && !nb;
    int wsa_flags = flags & ~(MSG_DONTWAIT | MSG_NOSIGNAL);
    int chunk = (len > (size_t)INT_MAX) ? INT_MAX : (int)len;
    if (temp_nb) {
        u_long one = 1UL;
        (void)ioctlsocket(s, FIONBIO, &one);
    }
    int rc = sendto(s, (const char *)buf, chunk, wsa_flags, dest_addr, (int)addrlen);
    int werr = (rc == SOCKET_ERROR) ? WSAGetLastError() : 0;
    if (temp_nb) {
        u_long zero = 0UL;
        (void)ioctlsocket(s, FIONBIO, &zero);
    }
    if (rc == SOCKET_ERROR) {
        errno = fc_wsa_to_errno(werr);
        return -1;
    }
    return (ssize_t)rc;
}

ssize_t fc_win_recvfrom(int fd,
                        void *buf,
                        size_t len,
                        int flags,
                        struct sockaddr *src_addr,
                        socklen_t *addrlen) {
    SOCKET s = INVALID_SOCKET;
    bool nb = false;
    if (!fc_sock_get_info(fd, &s, &nb, NULL)) {
        errno = EBADF;
        return -1;
    }
    bool temp_nb = ((flags & MSG_DONTWAIT) != 0) && !nb;
    int wsa_flags = flags & ~(MSG_DONTWAIT | MSG_NOSIGNAL);
    int chunk = (len > (size_t)INT_MAX) ? INT_MAX : (int)len;
    int alen = addrlen ? (int)(*addrlen) : 0;
    if (temp_nb) {
        u_long one = 1UL;
        (void)ioctlsocket(s, FIONBIO, &one);
    }
    int rc = recvfrom(s, (char *)buf, chunk, wsa_flags, src_addr, addrlen ? &alen : NULL);
    int werr = (rc == SOCKET_ERROR) ? WSAGetLastError() : 0;
    if (temp_nb) {
        u_long zero = 0UL;
        (void)ioctlsocket(s, FIONBIO, &zero);
    }
    if (rc == SOCKET_ERROR) {
        errno = fc_wsa_to_errno(werr);
        return -1;
    }
    if (addrlen) {
        *addrlen = (socklen_t)alen;
    }
    return (ssize_t)rc;
}

int fc_win_shutdown(int fd, int how) {
    SOCKET s = fc_win_fd_to_socket(fd);
    if (s == INVALID_SOCKET) {
        errno = EBADF;
        return -1;
    }
    if (shutdown(s, how) == SOCKET_ERROR) {
        errno = fc_wsa_to_errno(WSAGetLastError());
        return -1;
    }
    return 0;
}

int fc_win_setsockopt(int fd, int level, int optname, const void *optval, socklen_t optlen) {
    SOCKET s = fc_win_fd_to_socket(fd);
    if (s == INVALID_SOCKET) {
        errno = EBADF;
        return -1;
    }
    if (level == SOL_SOCKET && optname == SO_NOSIGPIPE) {
        return 0;
    }
    if (level == SOL_SOCKET &&
        (optname == SO_RCVTIMEO || optname == SO_SNDTIMEO) &&
        optval &&
        optlen == (socklen_t)sizeof(struct timeval)) {
        const struct timeval *tv = (const struct timeval *)optval;
        int64_t ms64 = (int64_t)tv->tv_sec * 1000LL + ((int64_t)tv->tv_usec + 999LL) / 1000LL;
        if (ms64 < 0) ms64 = 0;
        if (ms64 > (int64_t)0x7FFFFFFFLL) ms64 = (int64_t)0x7FFFFFFFLL;
        DWORD ms = (DWORD)ms64;
        if (setsockopt(s, level, optname, (const char *)&ms, (int)sizeof(ms)) == SOCKET_ERROR) {
            errno = fc_wsa_to_errno(WSAGetLastError());
            return -1;
        }
        return 0;
    }
    if (setsockopt(s, level, optname, (const char *)optval, (int)optlen) == SOCKET_ERROR) {
        errno = fc_wsa_to_errno(WSAGetLastError());
        return -1;
    }
    return 0;
}

int fc_win_getsockopt(int fd, int level, int optname, void *optval, socklen_t *optlen) {
    SOCKET s = fc_win_fd_to_socket(fd);
    if (s == INVALID_SOCKET) {
        errno = EBADF;
        return -1;
    }
    int len = optlen ? (int)(*optlen) : 0;
    if (getsockopt(s, level, optname, (char *)optval, optlen ? &len : NULL) == SOCKET_ERROR) {
        errno = fc_wsa_to_errno(WSAGetLastError());
        return -1;
    }
    if (optlen) {
        *optlen = (socklen_t)len;
    }
    if (level == SOL_SOCKET && optname == SO_ERROR && optval && len == (int)sizeof(int)) {
        int *errp = (int *)optval;
        *errp = fc_wsa_to_errno(*errp);
    }
    return 0;
}

int fc_win_getsockname(int fd, struct sockaddr *addr, socklen_t *addrlen) {
    SOCKET s = fc_win_fd_to_socket(fd);
    if (s == INVALID_SOCKET) {
        errno = EBADF;
        return -1;
    }
    int len = addrlen ? (int)(*addrlen) : 0;
    if (getsockname(s, addr, addrlen ? &len : NULL) == SOCKET_ERROR) {
        errno = fc_wsa_to_errno(WSAGetLastError());
        return -1;
    }
    if (addrlen) {
        *addrlen = (socklen_t)len;
    }
    return 0;
}

int fc_win_getpeername(int fd, struct sockaddr *addr, socklen_t *addrlen) {
    SOCKET s = fc_win_fd_to_socket(fd);
    if (s == INVALID_SOCKET) {
        errno = EBADF;
        return -1;
    }
    int len = addrlen ? (int)(*addrlen) : 0;
    if (getpeername(s, addr, addrlen ? &len : NULL) == SOCKET_ERROR) {
        errno = fc_wsa_to_errno(WSAGetLastError());
        return -1;
    }
    if (addrlen) {
        *addrlen = (socklen_t)len;
    }
    return 0;
}

int fc_win_gethostname(char *name, size_t len) {
    if (!name || len == 0u) {
        errno = EINVAL;
        return -1;
    }
    if (fc_win32_net_init() != 0) {
        errno = EIO;
        return -1;
    }
    int nlen = (len > (size_t)INT_MAX) ? INT_MAX : (int)len;
    if (gethostname(name, nlen) == SOCKET_ERROR) {
        errno = fc_wsa_to_errno(WSAGetLastError());
        return -1;
    }
    name[len - 1u] = '\0';
    return 0;
}

/* ---- Wakeup Loopback Socketpair & Subprocess Anonymous Pipes ---- */

int fc_pipe_socketpair(int fds[2]) {
    if (!fds) {
        errno = EINVAL;
        return -1;
    }
    if (fc_win32_net_init() != 0) {
        errno = EIO;
        return -1;
    }
    fds[0] = -1;
    fds[1] = -1;

    SOCKET listener = fc_raw_create_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listener == INVALID_SOCKET) {
        errno = fc_wsa_to_errno(WSAGetLastError());
        return -1;
    }

    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sin.sin_port = 0;

    if (bind(listener, (const struct sockaddr *)&sin, (int)sizeof(sin)) == SOCKET_ERROR ||
        listen(listener, 1) == SOCKET_ERROR) {
        int werr = WSAGetLastError();
        closesocket(listener);
        errno = fc_wsa_to_errno(werr);
        return -1;
    }

    int slen = (int)sizeof(sin);
    if (getsockname(listener, (struct sockaddr *)&sin, &slen) == SOCKET_ERROR) {
        int werr = WSAGetLastError();
        closesocket(listener);
        errno = fc_wsa_to_errno(werr);
        return -1;
    }

    SOCKET client_s = fc_raw_create_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (client_s == INVALID_SOCKET) {
        int werr = WSAGetLastError();
        closesocket(listener);
        errno = fc_wsa_to_errno(werr);
        return -1;
    }

    if (connect(client_s, (const struct sockaddr *)&sin, (int)sizeof(sin)) == SOCKET_ERROR) {
        int werr = WSAGetLastError();
        closesocket(client_s);
        closesocket(listener);
        errno = fc_wsa_to_errno(werr);
        return -1;
    }

    struct sockaddr_in client_local;
    int clen = (int)sizeof(client_local);
    memset(&client_local, 0, sizeof(client_local));
    (void)getsockname(client_s, (struct sockaddr *)&client_local, &clen);

    struct sockaddr_in peer_addr;
    int plen = (int)sizeof(peer_addr);
    memset(&peer_addr, 0, sizeof(peer_addr));
    SOCKET server_s = accept(listener, (struct sockaddr *)&peer_addr, &plen);
    closesocket(listener);
    if (server_s == INVALID_SOCKET) {
        int werr = WSAGetLastError();
        closesocket(client_s);
        errno = fc_wsa_to_errno(werr);
        return -1;
    }

    /* Verify accepted peer matches our own loopback client socket. */
    if (peer_addr.sin_addr.s_addr != client_local.sin_addr.s_addr ||
        peer_addr.sin_port != client_local.sin_port) {
        closesocket(server_s);
        closesocket(client_s);
        errno = ECONNABORTED;
        return -1;
    }

    (void)SetHandleInformation((HANDLE)server_s, HANDLE_FLAG_INHERIT, 0);
    (void)SetHandleInformation((HANDLE)client_s, HANDLE_FLAG_INHERIT, 0);

    int nodelay = 1;
    (void)setsockopt(server_s, IPPROTO_TCP, TCP_NODELAY, (const char *)&nodelay, (int)sizeof(nodelay));
    (void)setsockopt(client_s, IPPROTO_TCP, TCP_NODELAY, (const char *)&nodelay, (int)sizeof(nodelay));

    int fd0 = fc_sock_alloc(server_s, false, true);
    if (fd0 < 0) {
        closesocket(server_s);
        closesocket(client_s);
        return -1;
    }
    int fd1 = fc_sock_alloc(client_s, false, true);
    if (fd1 < 0) {
        fc_win_close(fd0);
        closesocket(client_s);
        return -1;
    }

    fds[0] = fd0;
    fds[1] = fd1;
    return 0;
}

int fc_wakeup_pipe(int fds[2]) {
    return fc_pipe_socketpair(fds);
}

int socketpair(int domain, int type, int protocol, int sv[2]) {
    (void)domain;
    (void)type;
    (void)protocol;
    return fc_pipe_socketpair(sv);
}

int fc_win_pipe(int fds[2]) {
    if (!fds) {
        errno = EINVAL;
        return -1;
    }
    if (_pipe(fds, 65536u, _O_BINARY | _O_NOINHERIT) != 0) {
        return -1;
    }
    fc_crt_set_nonblock(fds[0], false);
    fc_crt_set_nonblock(fds[1], false);
    return 0;
}

/* ---- Unified poll() across WinSock2 Sockets & Win32 Anonymous Pipes ---- */

static short fc_probe_crt_fd(int fd, short events) {
    if (fd < 0) {
        return POLLNVAL;
    }
    intptr_t osfh = _get_osfhandle(fd);
    if (osfh == -1) {
        return POLLNVAL;
    }
    HANDLE h = (HANDLE)osfh;
    DWORD ftype = GetFileType(h);
    if (ftype == FILE_TYPE_PIPE) {
        short rev = 0;
        DWORD avail = 0;
        BOOL ok = PeekNamedPipe(h, NULL, 0, NULL, &avail, NULL);
        if (!ok) {
            DWORD err = GetLastError();
            if (err == ERROR_BROKEN_PIPE || err == ERROR_PIPE_NOT_CONNECTED) {
                rev |= POLLHUP;
            } else {
                rev |= POLLERR;
            }
        } else {
            if ((events & POLLIN) != 0 && avail > 0u) {
                rev |= POLLIN;
            }
            if ((events & POLLOUT) != 0) {
                rev |= POLLOUT;
            }
        }
        return rev;
    }
    if (ftype == FILE_TYPE_DISK || ftype == FILE_TYPE_CHAR) {
        return (short)(events & (POLLIN | POLLOUT));
    }
    return POLLNVAL;
}

static short fc_wsa_events_from_posix(short events) {
    short out = 0;
    if ((events & POLLIN) != 0) {
        out |= POLLRDNORM;
    }
    if ((events & POLLOUT) != 0) {
        out |= POLLWRNORM;
    }
    return out;
}

static short fc_posix_revents_from_wsa(short wrev) {
    short rev = 0;
    if ((wrev & (POLLRDNORM | POLLRDBAND)) != 0) {
        rev |= POLLIN;
    }
    if ((wrev & POLLWRNORM) != 0) {
        rev |= POLLOUT;
    }
    if ((wrev & POLLERR) != 0) {
        rev |= POLLERR;
    }
    if ((wrev & POLLHUP) != 0) {
        rev |= POLLHUP;
    }
    if ((wrev & POLLNVAL) != 0) {
        rev |= POLLNVAL;
    }
    return rev;
}

int fc_win_poll(struct fc_pollfd *fds, nfds_t nfds, int timeout_ms) {
    if (nfds > 0u && !fds) {
        errno = EINVAL;
        return -1;
    }

    size_t sock_count = 0u;
    size_t non_sock_count = 0u;
    for (nfds_t i = 0u; i < nfds; ++i) {
        fds[i].revents = 0;
        if (fds[i].fd < 0) {
            continue;
        }
        if (fc_win_is_socket(fds[i].fd)) {
            ++sock_count;
        } else {
            ++non_sock_count;
        }
    }

    if (sock_count == 0u && non_sock_count == 0u) {
        if (timeout_ms > 0) {
            Sleep((DWORD)timeout_ms);
        }
        return 0;
    }

    WSAPOLLFD stack_wsa[64];
    nfds_t stack_map[64];
    WSAPOLLFD *wsa_fds = stack_wsa;
    nfds_t *wsa_map = stack_map;
    bool heap_alloc = false;

    if (sock_count > 64u) {
        wsa_fds = (WSAPOLLFD *)malloc(sock_count * sizeof(WSAPOLLFD));
        wsa_map = (nfds_t *)malloc(sock_count * sizeof(nfds_t));
        if (!wsa_fds || !wsa_map) {
            free(wsa_fds);
            free(wsa_map);
            errno = ENOMEM;
            return -1;
        }
        heap_alloc = true;
    }

    size_t wi = 0u;
    int pre_ready = 0;
    for (nfds_t i = 0u; i < nfds; ++i) {
        if (fds[i].fd < 0) {
            continue;
        }
        if (fc_win_is_socket(fds[i].fd)) {
            SOCKET s = fc_win_fd_to_socket(fds[i].fd);
            if (s == INVALID_SOCKET) {
                fds[i].revents = POLLNVAL;
                ++pre_ready;
            } else {
                wsa_fds[wi].fd = s;
                wsa_fds[wi].events = fc_wsa_events_from_posix(fds[i].events);
                wsa_fds[wi].revents = 0;
                wsa_map[wi] = i;
                ++wi;
            }
        }
    }

    /* Fast path: pure sockets (idle HTTP/WS/UDP screen host loops -> true 0.0% idle CPU). */
    if (non_sock_count == 0u) {
        int ret = pre_ready;
        if (wi > 0u) {
            int wtimeout = (pre_ready > 0) ? 0 : timeout_ms;
            int wrc = WSAPoll(wsa_fds, (ULONG)wi, wtimeout);
            if (wrc == SOCKET_ERROR) {
                int werr = WSAGetLastError();
                if (heap_alloc) {
                    free(wsa_fds);
                    free(wsa_map);
                }
                errno = fc_wsa_to_errno(werr);
                return -1;
            }
            for (size_t k = 0u; k < wi; ++k) {
                short rev = fc_posix_revents_from_wsa(wsa_fds[k].revents);
                if (rev != 0) {
                    fds[wsa_map[k]].revents = rev;
                    ++ret;
                }
            }
        }
        if (heap_alloc) {
            free(wsa_fds);
            free(wsa_map);
        }
        return ret;
    }

    /* Mixed or pipe-only path (subprocess stdout/stderr pipes, optionally with wakeup socket). */
    ULONGLONG start_ms = GetTickCount64();
    int iter = 0;
    for (;;) {
        int ready = pre_ready;
        for (nfds_t i = 0u; i < nfds; ++i) {
            if (fds[i].fd < 0 || fc_win_is_socket(fds[i].fd)) {
                continue;
            }
            short rev = fc_probe_crt_fd(fds[i].fd, fds[i].events);
            fds[i].revents = rev;
            if (rev != 0) {
                ++ready;
            }
        }
        if (wi > 0u) {
            for (size_t k = 0u; k < wi; ++k) {
                wsa_fds[k].revents = 0;
            }
            int wrc = WSAPoll(wsa_fds, (ULONG)wi, 0);
            if (wrc > 0) {
                for (size_t k = 0u; k < wi; ++k) {
                    short rev = fc_posix_revents_from_wsa(wsa_fds[k].revents);
                    if (rev != 0) {
                        fds[wsa_map[k]].revents = rev;
                        ++ready;
                    }
                }
            }
        }

        if (ready > 0 || timeout_ms == 0) {
            if (heap_alloc) {
                free(wsa_fds);
                free(wsa_map);
            }
            return ready;
        }

        int slice_ms = (iter < 5) ? 2 : 8;
        ++iter;
        if (timeout_ms > 0) {
            ULONGLONG elapsed = GetTickCount64() - start_ms;
            if (elapsed >= (ULONGLONG)timeout_ms) {
                if (heap_alloc) {
                    free(wsa_fds);
                    free(wsa_map);
                }
                return 0;
            }
            int rem = timeout_ms - (int)elapsed;
            if (slice_ms > rem) {
                slice_ms = rem;
            }
        }

        if (wi > 0u) {
            for (size_t k = 0u; k < wi; ++k) {
                wsa_fds[k].revents = 0;
            }
            int wrc = WSAPoll(wsa_fds, (ULONG)wi, slice_ms);
            if (wrc > 0) {
                int wready = pre_ready;
                for (size_t k = 0u; k < wi; ++k) {
                    short rev = fc_posix_revents_from_wsa(wsa_fds[k].revents);
                    if (rev != 0) {
                        fds[wsa_map[k]].revents = rev;
                        ++wready;
                    }
                }
                for (nfds_t i = 0u; i < nfds; ++i) {
                    if (fds[i].fd < 0 || fc_win_is_socket(fds[i].fd)) {
                        continue;
                    }
                    short rev = fc_probe_crt_fd(fds[i].fd, fds[i].events);
                    fds[i].revents = rev;
                    if (rev != 0) {
                        ++wready;
                    }
                }
                if (heap_alloc) {
                    free(wsa_fds);
                    free(wsa_map);
                }
                return wready;
            }
        } else {
            Sleep((DWORD)slice_ms);
        }
    }
}

/* ---- Unified fcntl() ---- */

int fc_win_fcntl(int fd, int cmd, ...) {
    va_list ap;
    va_start(ap, cmd);

    if (fc_win_is_socket(fd)) {
        int idx = fd - FC_SOCK_FD_BASE;
        int rc = 0;
        switch (cmd) {
            case F_GETFD: {
                bool ce = false;
                if (!fc_sock_get_info(fd, NULL, NULL, &ce)) {
                    errno = EBADF;
                    rc = -1;
                } else {
                    rc = ce ? FD_CLOEXEC : 0;
                }
                break;
            }
            case F_SETFD: {
                int arg = va_arg(ap, int);
                SOCKET s = INVALID_SOCKET;
                AcquireSRWLockExclusive(&g_sock_lock);
                if (!g_sock_table[idx].in_use) {
                    ReleaseSRWLockExclusive(&g_sock_lock);
                    errno = EBADF;
                    rc = -1;
                    break;
                }
                s = g_sock_table[idx].sock;
                g_sock_table[idx].cloexec = ((arg & FD_CLOEXEC) != 0);
                ReleaseSRWLockExclusive(&g_sock_lock);
                DWORD hflags = ((arg & FD_CLOEXEC) != 0) ? 0u : HANDLE_FLAG_INHERIT;
                (void)SetHandleInformation((HANDLE)s, HANDLE_FLAG_INHERIT, hflags);
                rc = 0;
                break;
            }
            case F_GETFL: {
                bool nb = false;
                if (!fc_sock_get_info(fd, NULL, &nb, NULL)) {
                    errno = EBADF;
                    rc = -1;
                } else {
                    rc = _O_RDWR | (nb ? O_NONBLOCK : 0);
                }
                break;
            }
            case F_SETFL: {
                int arg = va_arg(ap, int);
                bool nb = ((arg & O_NONBLOCK) != 0);
                SOCKET s = INVALID_SOCKET;
                AcquireSRWLockExclusive(&g_sock_lock);
                if (!g_sock_table[idx].in_use) {
                    ReleaseSRWLockExclusive(&g_sock_lock);
                    errno = EBADF;
                    rc = -1;
                    break;
                }
                s = g_sock_table[idx].sock;
                u_long mode = nb ? 1UL : 0UL;
                if (ioctlsocket(s, FIONBIO, &mode) == SOCKET_ERROR) {
                    int werr = WSAGetLastError();
                    ReleaseSRWLockExclusive(&g_sock_lock);
                    errno = fc_wsa_to_errno(werr);
                    rc = -1;
                    break;
                }
                g_sock_table[idx].nonblock = nb;
                ReleaseSRWLockExclusive(&g_sock_lock);
                rc = 0;
                break;
            }
            default:
                rc = 0;
                break;
        }
        va_end(ap);
        return rc;
    }

    if (fd < 0) {
        va_end(ap);
        errno = EBADF;
        return -1;
    }
    intptr_t osfh = _get_osfhandle(fd);
    if (osfh == -1) {
        va_end(ap);
        errno = EBADF;
        return -1;
    }
    HANDLE h = (HANDLE)osfh;
    int rc = 0;
    switch (cmd) {
        case F_GETFD: {
            DWORD hflags = 0;
            if (!GetHandleInformation(h, &hflags)) {
                rc = FD_CLOEXEC;
            } else {
                rc = ((hflags & HANDLE_FLAG_INHERIT) == 0u) ? FD_CLOEXEC : 0;
            }
            break;
        }
        case F_SETFD: {
            int arg = va_arg(ap, int);
            DWORD hflags = ((arg & FD_CLOEXEC) != 0) ? 0u : HANDLE_FLAG_INHERIT;
            (void)SetHandleInformation(h, HANDLE_FLAG_INHERIT, hflags);
            rc = 0;
            break;
        }
        case F_GETFL: {
            rc = fc_crt_is_nonblock(fd) ? O_NONBLOCK : 0;
            break;
        }
        case F_SETFL: {
            int arg = va_arg(ap, int);
            fc_crt_set_nonblock(fd, (arg & O_NONBLOCK) != 0);
            rc = 0;
            break;
        }
        case F_GETLK: {
            struct flock *fl = va_arg(ap, struct flock *);
            if (!fl) {
                errno = EINVAL;
                rc = -1;
                break;
            }
            OVERLAPPED ov;
            memset(&ov, 0, sizeof(ov));
            uint64_t off = (fl->l_start > 0) ? (uint64_t)fl->l_start : 0u;
            ov.Offset = (DWORD)(off & 0xFFFFFFFFu);
            ov.OffsetHigh = (DWORD)(off >> 32);
            DWORD len_lo = (fl->l_len > 0 && fl->l_len <= 0xFFFFFFFFLL) ? (DWORD)fl->l_len : 1u;
            if (LockFileEx(h, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
                           0, len_lo, 0, &ov)) {
                (void)UnlockFileEx(h, 0, len_lo, 0, &ov);
                fl->l_type = F_UNLCK;
            } else if (GetLastError() == ERROR_LOCK_VIOLATION) {
                fl->l_type = F_WRLCK;
                fl->l_pid = 0;
            } else {
                fl->l_type = F_UNLCK;
            }
            rc = 0;
            break;
        }
        case F_SETLK:
        case F_SETLKW: {
            struct flock *fl = va_arg(ap, struct flock *);
            if (!fl) {
                errno = EINVAL;
                rc = -1;
                break;
            }
            OVERLAPPED ov;
            memset(&ov, 0, sizeof(ov));
            uint64_t off = (fl->l_start > 0) ? (uint64_t)fl->l_start : 0u;
            ov.Offset = (DWORD)(off & 0xFFFFFFFFu);
            ov.OffsetHigh = (DWORD)(off >> 32);
            DWORD len_lo = (fl->l_len > 0 && fl->l_len <= 0xFFFFFFFFLL) ? (DWORD)fl->l_len : 0xFFFFFFFFu;
            DWORD len_hi = (fl->l_len == 0) ? 0xFFFFFFFFu : 0u;
            if (fl->l_type == F_UNLCK) {
                (void)UnlockFileEx(h, 0, len_lo, len_hi, &ov);
                rc = 0;
            } else {
                DWORD lflags = (fl->l_type == F_WRLCK) ? LOCKFILE_EXCLUSIVE_LOCK : 0u;
                if (cmd == F_SETLK) {
                    lflags |= LOCKFILE_FAIL_IMMEDIATELY;
                }
                if (!LockFileEx(h, lflags, 0, len_lo, len_hi, &ov)) {
                    errno = (GetLastError() == ERROR_LOCK_VIOLATION) ? EAGAIN : EIO;
                    rc = -1;
                } else {
                    rc = 0;
                }
            }
            break;
        }
        default:
            rc = 0;
            break;
    }
    va_end(ap);
    return rc;
}

/* ---- Unified File I/O & Filesystem Wrappers ---- */

int fc_win_open(const char *path, int flags, ...) {
    if (!path || path[0] == '\0') {
        errno = EINVAL;
        return -1;
    }
    int mode = 0600;
    if ((flags & _O_CREAT) != 0) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, int);
        va_end(ap);
    }

    const char *eff_path = (strcmp(path, "/dev/null") == 0) ? "NUL" : path;
    bool want_nonblock = ((flags & O_NONBLOCK) != 0);
    bool want_cloexec = ((flags & O_CLOEXEC) != 0);
    bool want_nofollow = ((flags & O_NOFOLLOW) != 0);

    wchar_t *wpath = fc_utf8_to_wide_alloc(eff_path);
    if (!wpath) {
        errno = ENOMEM;
        return -1;
    }

    if (want_nofollow && (flags & _O_CREAT) == 0) {
        DWORD attrs = GetFileAttributesW(wpath);
        if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0u) {
            free(wpath);
            errno = ELOOP;
            return -1;
        }
    }

    int crt_flags = flags & ~(O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW | O_DIRECTORY | O_SYNC);
    if ((crt_flags & (_O_BINARY | _O_TEXT | _O_WTEXT | _O_U16TEXT | _O_U8TEXT)) == 0) {
        crt_flags |= _O_BINARY;
    }
    if (want_cloexec) {
        crt_flags |= _O_NOINHERIT;
    }

    int pmode = _S_IREAD | _S_IWRITE;
    if ((flags & _O_CREAT) != 0 && (mode & 0200) == 0) {
        pmode = _S_IREAD;
    }

    int fd = -1;
    errno_t err = _wsopen_s(&fd, wpath, crt_flags, _SH_DENYNO, pmode);
    free(wpath);
    if (err != 0 || fd < 0) {
        errno = err ? (int)err : EIO;
        return -1;
    }
    fc_crt_set_nonblock(fd, want_nonblock);
    return fd;
}

int fc_win_close(int fd) {
    if (fc_win_is_socket(fd)) {
        int idx = fd - FC_SOCK_FD_BASE;
        SOCKET s = INVALID_SOCKET;
        AcquireSRWLockExclusive(&g_sock_lock);
        if (g_sock_table[idx].in_use) {
            s = g_sock_table[idx].sock;
            g_sock_table[idx].in_use = false;
            g_sock_table[idx].sock = INVALID_SOCKET;
            g_sock_table[idx].nonblock = false;
            g_sock_table[idx].cloexec = false;
        }
        ReleaseSRWLockExclusive(&g_sock_lock);
        if (s == INVALID_SOCKET) {
            errno = EBADF;
            return -1;
        }
        if (closesocket(s) == SOCKET_ERROR) {
            errno = fc_wsa_to_errno(WSAGetLastError());
            return -1;
        }
        return 0;
    }
    if (fd < 0) {
        errno = EBADF;
        return -1;
    }
    fc_crt_set_nonblock(fd, false);
    return _close(fd);
}

ssize_t fc_win_read(int fd, void *buf, size_t count) {
    if (fc_win_is_socket(fd)) {
        return fc_win_recv(fd, buf, count, 0);
    }
    if (fd < 0) {
        errno = EBADF;
        return -1;
    }
    if (count == 0u) {
        return 0;
    }
    size_t to_read = (count > (size_t)INT_MAX) ? (size_t)INT_MAX : count;
    if (fc_crt_is_nonblock(fd)) {
        intptr_t osfh = _get_osfhandle(fd);
        if (osfh != -1 && GetFileType((HANDLE)osfh) == FILE_TYPE_PIPE) {
            DWORD avail = 0;
            if (!PeekNamedPipe((HANDLE)osfh, NULL, 0, NULL, &avail, NULL)) {
                DWORD err = GetLastError();
                if (err == ERROR_BROKEN_PIPE || err == ERROR_PIPE_NOT_CONNECTED) {
                    return 0;
                }
                errno = fc_winerr_to_errno(err);
                return -1;
            }
            if (avail == 0u) {
                errno = EAGAIN;
                return -1;
            }
            if (to_read > (size_t)avail) {
                to_read = (size_t)avail;
            }
        }
    }
    int rc = _read(fd, buf, (unsigned int)to_read);
    return (ssize_t)rc;
}

ssize_t fc_win_write(int fd, const void *buf, size_t count) {
    if (fc_win_is_socket(fd)) {
        return fc_win_send(fd, buf, count, 0);
    }
    if (fd < 0) {
        errno = EBADF;
        return -1;
    }
    if (count == 0u) {
        return 0;
    }
    unsigned int to_write = (count > (size_t)INT_MAX) ? (unsigned int)INT_MAX : (unsigned int)count;
    int rc = _write(fd, buf, to_write);
    if (rc < 0) {
        DWORD err = GetLastError();
        if (err == ERROR_BROKEN_PIPE || err == ERROR_NO_DATA) {
            errno = EPIPE;
        }
    }
    return (ssize_t)rc;
}

int64_t fc_win_lseek(int fd, int64_t offset, int whence) {
    if (fd < 0) {
        errno = EBADF;
        return -1;
    }
    return (int64_t)_lseeki64(fd, (__int64)offset, whence);
}

ssize_t pread(int fd, void *buf, size_t count, int64_t offset) {
    if (fd < 0) {
        errno = EBADF;
        return -1;
    }
    if (offset < 0) {
        errno = EINVAL;
        return -1;
    }
    intptr_t osfh = _get_osfhandle(fd);
    if (osfh == -1) {
        errno = EBADF;
        return -1;
    }
    HANDLE h = (HANDLE)osfh;
    LARGE_INTEGER zero;
    zero.QuadPart = 0;
    LARGE_INTEGER saved_pos;
    bool has_saved = (SetFilePointerEx(h, zero, &saved_pos, FILE_CURRENT) != 0);

    OVERLAPPED ov;
    memset(&ov, 0, sizeof(ov));
    uint64_t uoff = (uint64_t)offset;
    ov.Offset = (DWORD)(uoff & 0xFFFFFFFFu);
    ov.OffsetHigh = (DWORD)(uoff >> 32);

    DWORD to_read = (count > (size_t)0x7FFFFFFFu) ? 0x7FFFFFFFu : (DWORD)count;
    DWORD got = 0;
    BOOL ok = ReadFile(h, buf, to_read, &got, &ov);
    DWORD err = ok ? 0u : GetLastError();

    if (has_saved) {
        (void)SetFilePointerEx(h, saved_pos, NULL, FILE_BEGIN);
    }

    if (!ok) {
        if (err == ERROR_HANDLE_EOF) {
            return 0;
        }
        errno = fc_winerr_to_errno(err);
        return -1;
    }
    return (ssize_t)got;
}

ssize_t pwrite(int fd, const void *buf, size_t count, int64_t offset) {
    if (fd < 0) {
        errno = EBADF;
        return -1;
    }
    if (offset < 0) {
        errno = EINVAL;
        return -1;
    }
    intptr_t osfh = _get_osfhandle(fd);
    if (osfh == -1) {
        errno = EBADF;
        return -1;
    }
    HANDLE h = (HANDLE)osfh;
    LARGE_INTEGER zero;
    zero.QuadPart = 0;
    LARGE_INTEGER saved_pos;
    bool has_saved = (SetFilePointerEx(h, zero, &saved_pos, FILE_CURRENT) != 0);

    OVERLAPPED ov;
    memset(&ov, 0, sizeof(ov));
    uint64_t uoff = (uint64_t)offset;
    ov.Offset = (DWORD)(uoff & 0xFFFFFFFFu);
    ov.OffsetHigh = (DWORD)(uoff >> 32);

    DWORD to_write = (count > (size_t)0x7FFFFFFFu) ? 0x7FFFFFFFu : (DWORD)count;
    DWORD written = 0;
    BOOL ok = WriteFile(h, buf, to_write, &written, &ov);
    DWORD err = ok ? 0u : GetLastError();

    if (has_saved) {
        (void)SetFilePointerEx(h, saved_pos, NULL, FILE_BEGIN);
    }

    if (!ok) {
        errno = fc_winerr_to_errno(err);
        return -1;
    }
    return (ssize_t)written;
}

int fsync(int fd) {
    if (fd < 0) {
        errno = EBADF;
        return -1;
    }
    intptr_t osfh = _get_osfhandle(fd);
    if (osfh == -1) {
        errno = EBADF;
        return -1;
    }
    if (!FlushFileBuffers((HANDLE)osfh)) {
        DWORD err = GetLastError();
        if (err == ERROR_INVALID_FUNCTION || err == ERROR_ACCESS_DENIED) {
            return 0; /* Directories/pipes on Windows cannot FlushFileBuffers */
        }
        errno = fc_winerr_to_errno(err);
        return -1;
    }
    return 0;
}

int flock(int fd, int operation) {
    if (fd < 0) {
        errno = EBADF;
        return -1;
    }
    intptr_t osfh = _get_osfhandle(fd);
    if (osfh == -1) {
        errno = EBADF;
        return -1;
    }
    HANDLE h = (HANDLE)osfh;
    OVERLAPPED ov;
    memset(&ov, 0, sizeof(ov));
    if ((operation & LOCK_UN) != 0) {
        (void)UnlockFileEx(h, 0, 0xFFFFFFFFu, 0xFFFFFFFFu, &ov);
        return 0;
    }
    DWORD flags = 0;
    if ((operation & LOCK_EX) != 0) {
        flags |= LOCKFILE_EXCLUSIVE_LOCK;
    }
    if ((operation & LOCK_NB) != 0) {
        flags |= LOCKFILE_FAIL_IMMEDIATELY;
    }
    if (!LockFileEx(h, flags, 0, 0xFFFFFFFFu, 0xFFFFFFFFu, &ov)) {
        DWORD err = GetLastError();
        errno = (err == ERROR_LOCK_VIOLATION) ? EWOULDBLOCK : fc_winerr_to_errno(err);
        return -1;
    }
    return 0;
}

/* ---- Stat / Lstat / Fstat (UTF-8, 64-bit size, 100ns mtime precision) ---- */

static void fc_filetime_to_unix(const FILETIME *ft, int64_t *out_sec, int64_t *out_nsec) {
    uint64_t ticks = ((uint64_t)ft->dwHighDateTime << 32) | (uint64_t)ft->dwLowDateTime;
    const uint64_t epoch_diff = 116444736000000000ULL;
    if (ticks < epoch_diff) {
        *out_sec = 0;
        if (out_nsec) *out_nsec = 0;
        return;
    }
    uint64_t unix_100ns = ticks - epoch_diff;
    *out_sec = (int64_t)(unix_100ns / 10000000ULL);
    if (out_nsec) {
        *out_nsec = (int64_t)((unix_100ns % 10000000ULL) * 100ULL);
    }
}

static bool fc_path_has_exec_ext(const char *path) {
    if (!path) {
        return false;
    }
    const char *dot = strrchr(path, '.');
    if (!dot) {
        return false;
    }
    return _stricmp(dot, ".exe") == 0 ||
           _stricmp(dot, ".cmd") == 0 ||
           _stricmp(dot, ".bat") == 0 ||
           _stricmp(dot, ".com") == 0 ||
           _stricmp(dot, ".ps1") == 0;
}

static int fc_stat_impl(const char *path, struct fc_stat *st, bool follow_links) {
    if (!path || !st) {
        errno = EINVAL;
        return -1;
    }
    memset(st, 0, sizeof(*st));
    wchar_t *wpath = fc_utf8_path_to_wide_norm(path);
    if (!wpath) {
        errno = ENOENT;
        return -1;
    }

    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (!GetFileAttributesExW(wpath, GetFileExInfoStandard, &fad)) {
        DWORD err = GetLastError();
        free(wpath);
        errno = fc_winerr_to_errno(err);
        return -1;
    }

    bool is_reparse = ((fad.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0u);
    if (!follow_links && is_reparse) {
        st->st_mode = (unsigned short)(_S_IFLNK | 0777);
    } else if ((fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0u) {
        st->st_mode = (unsigned short)(_S_IFDIR | 0755);
    } else {
        unsigned short perms = ((fad.dwFileAttributes & FILE_ATTRIBUTE_READONLY) != 0u)
                                   ? 0444u
                                   : 0644u;
        if (fc_path_has_exec_ext(path)) {
            perms |= 0111u;
        }
        st->st_mode = (unsigned short)(_S_IFREG | perms);
    }

    st->st_nlink = 1;
    st->st_size = (int64_t)(((uint64_t)fad.nFileSizeHigh << 32) | (uint64_t)fad.nFileSizeLow);
    fc_filetime_to_unix(&fad.ftLastAccessTime, &st->st_atime, NULL);
    fc_filetime_to_unix(&fad.ftLastWriteTime, &st->st_mtime, &st->st_mtime_nsec);
    fc_filetime_to_unix(&fad.ftCreationTime, &st->st_ctime, NULL);

    /* Populate st_dev/st_ino (and symlink target attributes when following links) via handle. */
    {
        DWORD open_flags = FILE_FLAG_BACKUP_SEMANTICS;
        if (!follow_links && is_reparse) {
            open_flags |= FILE_FLAG_OPEN_REPARSE_POINT;
        }
        HANDLE h = CreateFileW(wpath, 0,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               NULL, OPEN_EXISTING, open_flags, NULL);
        if (h != INVALID_HANDLE_VALUE) {
            BY_HANDLE_FILE_INFORMATION info;
            if (GetFileInformationByHandle(h, &info)) {
                st->st_dev = (uint64_t)info.dwVolumeSerialNumber;
                st->st_ino = ((uint64_t)info.nFileIndexHigh << 32) | (uint64_t)info.nFileIndexLow;
                st->st_nlink = (short)info.nNumberOfLinks;
                if (follow_links && is_reparse) {
                    st->st_size = (int64_t)(((uint64_t)info.nFileSizeHigh << 32) | (uint64_t)info.nFileSizeLow);
                    fc_filetime_to_unix(&info.ftLastWriteTime, &st->st_mtime, &st->st_mtime_nsec);
                    if ((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0u) {
                        st->st_mode = (unsigned short)(_S_IFDIR | 0755);
                    } else {
                        unsigned short perms = ((info.dwFileAttributes & FILE_ATTRIBUTE_READONLY) != 0u)
                                                   ? 0444u
                                                   : 0644u;
                        if (fc_path_has_exec_ext(path)) {
                            perms |= 0111u;
                        }
                        st->st_mode = (unsigned short)(_S_IFREG | perms);
                    }
                }
            }
            CloseHandle(h);
        }
    }

    free(wpath);
    return 0;
}

int fc_stat(const char *path, struct fc_stat *st) {
    return fc_stat_impl(path, st, true);
}

int fc_win_lstat(const char *path, struct fc_stat *st) {
    return fc_stat_impl(path, st, false);
}

int fc_win_fstat(int fd, struct fc_stat *st) {
    if (!st) {
        errno = EINVAL;
        return -1;
    }
    memset(st, 0, sizeof(*st));
    if (fd < 0) {
        errno = EBADF;
        return -1;
    }
    intptr_t osfh = _get_osfhandle(fd);
    if (osfh == -1) {
        errno = EBADF;
        return -1;
    }
    HANDLE h = (HANDLE)osfh;
    DWORD ftype = GetFileType(h);
    if (ftype == FILE_TYPE_PIPE) {
        st->st_mode = (unsigned short)(_S_IFIFO | 0600);
        return 0;
    }
    if (ftype == FILE_TYPE_CHAR) {
        st->st_mode = (unsigned short)(_S_IFCHR | 0600);
        return 0;
    }

    BY_HANDLE_FILE_INFORMATION info;
    if (!GetFileInformationByHandle(h, &info)) {
        errno = fc_winerr_to_errno(GetLastError());
        return -1;
    }
    st->st_dev = (uint64_t)info.dwVolumeSerialNumber;
    st->st_ino = ((uint64_t)info.nFileIndexHigh << 32) | (uint64_t)info.nFileIndexLow;
    st->st_nlink = (short)info.nNumberOfLinks;
    st->st_size = (int64_t)(((uint64_t)info.nFileSizeHigh << 32) | (uint64_t)info.nFileSizeLow);
    fc_filetime_to_unix(&info.ftLastAccessTime, &st->st_atime, NULL);
    fc_filetime_to_unix(&info.ftLastWriteTime, &st->st_mtime, &st->st_mtime_nsec);
    fc_filetime_to_unix(&info.ftCreationTime, &st->st_ctime, NULL);
    if ((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0u) {
        st->st_mode = (unsigned short)(_S_IFDIR | 0755);
    } else {
        unsigned short perms = ((info.dwFileAttributes & FILE_ATTRIBUTE_READONLY) != 0u)
                                   ? 0444u
                                   : 0644u;
        st->st_mode = (unsigned short)(_S_IFREG | perms);
    }
    return 0;
}

int fc_win_rename(const char *oldpath, const char *newpath) {
    wchar_t *w_old = fc_utf8_to_wide_alloc(oldpath);
    wchar_t *w_new = fc_utf8_to_wide_alloc(newpath);
    if (!w_old || !w_new) {
        free(w_old);
        free(w_new);
        errno = ENOMEM;
        return -1;
    }
    BOOL ok = FALSE;
    DWORD err = 0;
    for (int attempt = 0; attempt < 4; ++attempt) {
        ok = MoveFileExW(w_old, w_new, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
        if (ok) {
            break;
        }
        err = GetLastError();
        if (err != ERROR_SHARING_VIOLATION && err != ERROR_ACCESS_DENIED) {
            break;
        }
        Sleep(5u);
    }
    free(w_old);
    free(w_new);
    if (!ok) {
        errno = fc_winerr_to_errno(err);
        return -1;
    }
    return 0;
}

int fc_win_mkdir(const char *path, mode_t mode) {
    (void)mode;
    wchar_t *wpath = fc_utf8_path_to_wide_norm(path);
    if (!wpath) {
        errno = EINVAL;
        return -1;
    }
    BOOL ok = CreateDirectoryW(wpath, NULL);
    DWORD err = ok ? 0u : GetLastError();
    free(wpath);
    if (!ok) {
        errno = fc_winerr_to_errno(err);
        return -1;
    }
    return 0;
}

int fc_win_rmdir(const char *path) {
    wchar_t *wpath = fc_utf8_path_to_wide_norm(path);
    if (!wpath) {
        errno = EINVAL;
        return -1;
    }
    BOOL ok = RemoveDirectoryW(wpath);
    DWORD err = ok ? 0u : GetLastError();
    free(wpath);
    if (!ok) {
        errno = fc_winerr_to_errno(err);
        return -1;
    }
    return 0;
}

int fc_win_unlink(const char *path) {
    wchar_t *wpath = fc_utf8_to_wide_alloc(path);
    if (!wpath) {
        errno = EINVAL;
        return -1;
    }
    BOOL ok = DeleteFileW(wpath);
    if (!ok && GetLastError() == ERROR_ACCESS_DENIED) {
        DWORD attrs = GetFileAttributesW(wpath);
        if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_READONLY) != 0u) {
            (void)SetFileAttributesW(wpath, attrs & ~FILE_ATTRIBUTE_READONLY);
            ok = DeleteFileW(wpath);
        }
    }
    DWORD err = ok ? 0u : GetLastError();
    free(wpath);
    if (!ok) {
        errno = fc_winerr_to_errno(err);
        return -1;
    }
    return 0;
}

int fc_win_chmod(const char *path, mode_t mode) {
    wchar_t *wpath = fc_utf8_to_wide_alloc(path);
    if (!wpath) {
        errno = EINVAL;
        return -1;
    }
    DWORD attrs = GetFileAttributesW(wpath);
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        DWORD err = GetLastError();
        free(wpath);
        errno = fc_winerr_to_errno(err);
        return -1;
    }
    DWORD new_attrs = ((mode & 0200u) == 0u)
                          ? (attrs | FILE_ATTRIBUTE_READONLY)
                          : (attrs & ~FILE_ATTRIBUTE_READONLY);
    if (new_attrs != attrs) {
        (void)SetFileAttributesW(wpath, new_attrs);
    }
    free(wpath);
    return 0;
}

int fchmod(int fd, mode_t mode) {
    (void)mode;
    if (fd < 0 || _get_osfhandle(fd) == -1) {
        errno = EBADF;
        return -1;
    }
    return 0;
}

int fc_win_access(const char *path, int mode) {
    wchar_t *wpath = fc_utf8_path_to_wide_norm(path);
    if (!wpath) {
        errno = EINVAL;
        return -1;
    }
    DWORD attrs = GetFileAttributesW(wpath);
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        DWORD err = GetLastError();
        free(wpath);
        errno = fc_winerr_to_errno(err);
        return -1;
    }
    if ((mode & X_OK) != 0 && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0u) {
        free(wpath);
        errno = EACCES;
        return -1;
    }
    int crt_mode = mode & (W_OK | R_OK);
    int rc = _waccess(wpath, crt_mode);
    free(wpath);
    return rc;
}

char *fc_win_getcwd(char *buf, size_t size) {
    DWORD need = GetCurrentDirectoryW(0, NULL);
    if (need == 0u) {
        errno = fc_winerr_to_errno(GetLastError());
        return NULL;
    }
    wchar_t *w = (wchar_t *)malloc(((size_t)need + 1u) * sizeof(wchar_t));
    if (!w) {
        errno = ENOMEM;
        return NULL;
    }
    if (GetCurrentDirectoryW(need + 1u, w) == 0u) {
        DWORD err = GetLastError();
        free(w);
        errno = fc_winerr_to_errno(err);
        return NULL;
    }
    if (!buf) {
        char *res = fc_wide_to_utf8_alloc(w);
        free(w);
        return res;
    }
    bool ok = fc_wide_to_utf8_buf(w, buf, size);
    free(w);
    if (!ok) {
        errno = ERANGE;
        return NULL;
    }
    return buf;
}

int fc_win_chdir(const char *path) {
    wchar_t *wpath = fc_utf8_to_wide_alloc(path);
    if (!wpath) {
        errno = EINVAL;
        return -1;
    }
    BOOL ok = SetCurrentDirectoryW(wpath);
    DWORD err = ok ? 0u : GetLastError();
    free(wpath);
    if (!ok) {
        errno = fc_winerr_to_errno(err);
        return -1;
    }
    return 0;
}

char *realpath(const char *path, char *resolved_path) {
    if (!path || path[0] == '\0') {
        errno = EINVAL;
        return NULL;
    }
    wchar_t *wpath = fc_utf8_path_to_wide_norm(path);
    if (!wpath) {
        errno = ENOMEM;
        return NULL;
    }
    DWORD attrs = GetFileAttributesW(wpath);
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        DWORD err = GetLastError();
        free(wpath);
        errno = fc_winerr_to_errno(err);
        return NULL;
    }

    wchar_t wfull[PATH_MAX];
    DWORD n = 0;
    HANDLE h = CreateFileW(wpath, 0,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (h != INVALID_HANDLE_VALUE) {
        n = GetFinalPathNameByHandleW(h, wfull, PATH_MAX, FILE_NAME_NORMALIZED);
        CloseHandle(h);
    }
    const wchar_t *src = wfull;
    if (n == 0u || n >= PATH_MAX) {
        n = GetFullPathNameW(wpath, PATH_MAX, wfull, NULL);
        if (n == 0u || n >= PATH_MAX) {
            DWORD err = GetLastError();
            free(wpath);
            errno = fc_winerr_to_errno(err);
            return NULL;
        }
    } else if (wcsncmp(wfull, L"\\\\?\\UNC\\", 8u) == 0) {
        wfull[6] = L'\\';
        src = wfull + 6;
    } else if (wcsncmp(wfull, L"\\\\?\\", 4u) == 0) {
        src = wfull + 4;
    }
    free(wpath);

    if (!resolved_path) {
        return fc_wide_to_utf8_alloc(src);
    }
    if (!fc_wide_to_utf8_buf(src, resolved_path, PATH_MAX)) {
        errno = ENAMETOOLONG;
        return NULL;
    }
    return resolved_path;
}

ssize_t readlink(const char *path, char *buf, size_t bufsiz) {
    (void)path;
    (void)buf;
    (void)bufsiz;
    errno = EINVAL;
    return -1;
}

static bool fc_fill_random_chars(char *dst, size_t n) {
    static const char ALPHA[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    uint8_t raw[16];
    if (n > sizeof(raw)) {
        return false;
    }
    if (BCryptGenRandom(NULL, raw, (ULONG)n, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
        return false;
    }
    for (size_t i = 0u; i < n; ++i) {
        dst[i] = ALPHA[raw[i] % (sizeof(ALPHA) - 1u)];
    }
    return true;
}

int mkstemp(char *tmpl) {
    if (!tmpl) {
        errno = EINVAL;
        return -1;
    }
    size_t len = strlen(tmpl);
    if (len < 6u || strcmp(tmpl + len - 6u, "XXXXXX") != 0) {
        errno = EINVAL;
        return -1;
    }
    char *xs = tmpl + len - 6u;
    for (int tries = 0; tries < 100; ++tries) {
        if (!fc_fill_random_chars(xs, 6u)) {
            errno = EIO;
            return -1;
        }
        int fd = fc_win_open(tmpl, _O_RDWR | _O_CREAT | _O_EXCL | _O_BINARY | O_CLOEXEC, 0600);
        if (fd >= 0) {
            return fd;
        }
        if (errno != EEXIST) {
            return -1;
        }
    }
    errno = EEXIST;
    return -1;
}

char *mkdtemp(char *tmpl) {
    if (!tmpl) {
        errno = EINVAL;
        return NULL;
    }
    size_t len = strlen(tmpl);
    if (len < 6u || strcmp(tmpl + len - 6u, "XXXXXX") != 0) {
        errno = EINVAL;
        return NULL;
    }
    char *xs = tmpl + len - 6u;
    for (int tries = 0; tries < 100; ++tries) {
        if (!fc_fill_random_chars(xs, 6u)) {
            errno = EIO;
            return NULL;
        }
        if (fc_win_mkdir(tmpl, 0700) == 0) {
            return tmpl;
        }
        if (errno != EEXIST) {
            return NULL;
        }
    }
    errno = EEXIST;
    return NULL;
}

/* ---- Directory Enumeration (opendir / readdir / closedir) ---- */

struct FcDir {
    HANDLE handle;
    WIN32_FIND_DATAW fdata;
    bool has_first;
    struct dirent ent;
};

DIR *opendir(const char *name) {
    if (!name || name[0] == '\0') {
        errno = ENOENT;
        return NULL;
    }
    wchar_t *wnorm = fc_utf8_path_to_wide_norm(name);
    if (!wnorm) {
        errno = ENOMEM;
        return NULL;
    }
    DWORD attrs = GetFileAttributesW(wnorm);
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        DWORD err = GetLastError();
        free(wnorm);
        errno = fc_winerr_to_errno(err);
        return NULL;
    }
    if ((attrs & FILE_ATTRIBUTE_DIRECTORY) == 0u) {
        free(wnorm);
        errno = ENOTDIR;
        return NULL;
    }

    size_t wlen = wcslen(wnorm);
    wchar_t *pattern = (wchar_t *)malloc((wlen + 4u) * sizeof(wchar_t));
    if (!pattern) {
        free(wnorm);
        errno = ENOMEM;
        return NULL;
    }
    memcpy(pattern, wnorm, wlen * sizeof(wchar_t));
    if (wlen > 0u && wnorm[wlen - 1u] != L'\\' && wnorm[wlen - 1u] != L'/') {
        pattern[wlen++] = L'\\';
    }
    pattern[wlen++] = L'*';
    pattern[wlen] = L'\0';
    free(wnorm);

    DIR *d = (DIR *)calloc(1u, sizeof(DIR));
    if (!d) {
        free(pattern);
        errno = ENOMEM;
        return NULL;
    }
    d->handle = FindFirstFileW(pattern, &d->fdata);
    free(pattern);
    if (d->handle == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        free(d);
        errno = fc_winerr_to_errno(err);
        return NULL;
    }
    d->has_first = true;
    return d;
}

struct dirent *readdir(DIR *dirp) {
    if (!dirp || dirp->handle == INVALID_HANDLE_VALUE) {
        errno = EBADF;
        return NULL;
    }
    if (dirp->has_first) {
        dirp->has_first = false;
    } else {
        if (!FindNextFileW(dirp->handle, &dirp->fdata)) {
            return NULL;
        }
    }
    if (!fc_wide_to_utf8_buf(dirp->fdata.cFileName, dirp->ent.d_name, sizeof(dirp->ent.d_name))) {
        dirp->ent.d_name[0] = '\0';
    }
    if ((dirp->fdata.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0u) {
        dirp->ent.d_type = DT_LNK;
    } else if ((dirp->fdata.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0u) {
        dirp->ent.d_type = DT_DIR;
    } else {
        dirp->ent.d_type = DT_REG;
    }
    return &dirp->ent;
}

int closedir(DIR *dirp) {
    if (!dirp) {
        errno = EBADF;
        return -1;
    }
    if (dirp->handle != INVALID_HANDLE_VALUE) {
        FindClose(dirp->handle);
        dirp->handle = INVALID_HANDLE_VALUE;
    }
    free(dirp);
    return 0;
}

/* ---- Multi-Segment Glob (Supports nested wildcard paths) ---- */

typedef struct FcGlobList {
    char **items;
    size_t count;
    size_t cap;
} FcGlobList;

static bool fc_glob_push(FcGlobList *list, const char *path) {
    if (list->count >= list->cap) {
        size_t next = (list->cap == 0u) ? 16u : (list->cap * 2u);
        char **grown = (char **)realloc(list->items, (next + 1u) * sizeof(char *));
        if (!grown) {
            return false;
        }
        list->items = grown;
        list->cap = next;
    }
    char *dup = fc_win_strdup(path);
    if (!dup) {
        return false;
    }
    list->items[list->count++] = dup;
    list->items[list->count] = NULL;
    return true;
}

static bool fc_glob_match_seg(const char *pat, const char *str) {
    const char *p = pat;
    const char *s = str;
    const char *star_p = NULL;
    const char *star_s = NULL;
    while (*s != '\0') {
        if (*p == '*') {
            star_p = p++;
            star_s = s;
        } else if (*p == '?' || *p == *s) {
            ++p;
            ++s;
        } else if (star_p) {
            p = star_p + 1;
            s = ++star_s;
        } else {
            return false;
        }
    }
    while (*p == '*') {
        ++p;
    }
    return *p == '\0';
}

static bool fc_glob_has_wild(const char *s, size_t len) {
    for (size_t i = 0u; i < len; ++i) {
        if (s[i] == '*' || s[i] == '?') {
            return true;
        }
    }
    return false;
}

static void fc_glob_recurse(const char *base, const char *rem, FcGlobList *out) {
    while (*rem == '/' || *rem == '\\') {
        ++rem;
    }
    if (*rem == '\0') {
        struct fc_stat st;
        if (fc_stat(base, &st) == 0) {
            (void)fc_glob_push(out, base);
        }
        return;
    }

    const char *sep = rem;
    while (*sep != '\0' && *sep != '/' && *sep != '\\') {
        ++sep;
    }
    size_t seg_len = (size_t)(sep - rem);
    char seg[PATH_MAX];
    if (seg_len >= sizeof(seg)) {
        return;
    }
    memcpy(seg, rem, seg_len);
    seg[seg_len] = '\0';

    const char *next_rem = sep;
    while (*next_rem == '/' || *next_rem == '\\') {
        ++next_rem;
    }
    bool is_last = (*next_rem == '\0');

    if (!fc_glob_has_wild(seg, seg_len)) {
        char joined[PATH_MAX];
        int n = (base[0] != '\0')
                    ? snprintf(joined, sizeof(joined), "%s/%s", base, seg)
                    : snprintf(joined, sizeof(joined), "%s", seg);
        if (n > 0 && (size_t)n < sizeof(joined)) {
            fc_glob_recurse(joined, next_rem, out);
        }
        return;
    }

    const char *scan_dir = (base[0] != '\0') ? base : ".";
    DIR *d = opendir(scan_dir);
    if (!d) {
        return;
    }
    struct dirent *ent = NULL;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
            continue;
        }
        if (ent->d_name[0] == '.' && seg[0] != '.') {
            continue;
        }
        if (!fc_glob_match_seg(seg, ent->d_name)) {
            continue;
        }
        if (!is_last && ent->d_type != DT_DIR && ent->d_type != DT_LNK) {
            continue;
        }
        char joined[PATH_MAX];
        int n = (base[0] != '\0')
                    ? snprintf(joined, sizeof(joined), "%s/%s", base, ent->d_name)
                    : snprintf(joined, sizeof(joined), "%s", ent->d_name);
        if (n > 0 && (size_t)n < sizeof(joined)) {
            if (is_last) {
                (void)fc_glob_push(out, joined);
            } else {
                fc_glob_recurse(joined, next_rem, out);
            }
        }
    }
    closedir(d);
}

static int fc_glob_cmp(const void *a, const void *b) {
    const char *sa = *(const char *const *)a;
    const char *sb = *(const char *const *)b;
    return strcmp(sa, sb);
}

int glob(const char *pattern, int flags, int (*errfunc)(const char *, int), glob_t *pglob) {
    (void)flags;
    (void)errfunc;
    if (!pattern || !pglob) {
        return GLOB_ABORTED;
    }
    memset(pglob, 0, sizeof(*pglob));

    char prefix[16];
    prefix[0] = '\0';
    const char *rem = pattern;
    if (isalpha((unsigned char)pattern[0]) && pattern[1] == ':' &&
        (pattern[2] == '/' || pattern[2] == '\\')) {
        prefix[0] = pattern[0];
        prefix[1] = ':';
        prefix[2] = '\0';
        rem = pattern + 3;
    } else if (pattern[0] == '/' || pattern[0] == '\\') {
        prefix[0] = '/';
        prefix[1] = '\0';
        rem = pattern + 1;
    }

    FcGlobList list;
    memset(&list, 0, sizeof(list));
    fc_glob_recurse(prefix, rem, &list);

    if (list.count == 0u) {
        free(list.items);
        return GLOB_NOMATCH;
    }
    if (list.count > 1u) {
        qsort(list.items, list.count, sizeof(char *), fc_glob_cmp);
    }
    pglob->gl_pathc = list.count;
    pglob->gl_pathv = list.items;
    return 0;
}

void globfree(glob_t *pglob) {
    if (!pglob) {
        return;
    }
    if (pglob->gl_pathv) {
        for (size_t i = 0u; i < pglob->gl_pathc; ++i) {
            free(pglob->gl_pathv[i]);
        }
        free(pglob->gl_pathv);
    }
    pglob->gl_pathc = 0u;
    pglob->gl_pathv = NULL;
}

/* ---- Passwd & User IDs ---- */

uid_t getuid(void) { return 1000u; }
uid_t geteuid(void) { return 1000u; }
pid_t getppid(void) { return 0; }

struct passwd *getpwuid(uid_t uid) {
    static char s_name[128] = "user";
    static char s_dir[PATH_MAX] = "";
    static char s_shell[64] = "cmd.exe";
    static struct passwd s_pw;

    const char *up = getenv("USERPROFILE");
    if (!up || up[0] == '\0') {
        up = getenv("HOME");
    }
    if (!up || up[0] == '\0') {
        up = ".";
    }
    snprintf(s_dir, sizeof(s_dir), "%s", up);
    const char *un = getenv("USERNAME");
    if (un && un[0] != '\0') {
        snprintf(s_name, sizeof(s_name), "%s", un);
    }
    s_pw.pw_name = s_name;
    s_pw.pw_dir = s_dir;
    s_pw.pw_shell = s_shell;
    s_pw.pw_uid = uid;
    s_pw.pw_gid = uid;
    return &s_pw;
}

/* ---- Pthreads & Synchronization ---- */

typedef struct FcThreadSlot {
    bool in_use;
    DWORD tid;
    HANDLE handle;
    void *(*start_routine)(void *);
    void *arg;
    void *retval;
    bool detached;
    bool finished;
} FcThreadSlot;

#define FC_MAX_THREADS 512

static SRWLOCK g_thread_lock = SRWLOCK_INIT;
static FcThreadSlot g_threads[FC_MAX_THREADS];

static unsigned __stdcall fc_thread_trampoline(void *param) {
    FcThreadSlot *slot = (FcThreadSlot *)param;
    void *(*fn)(void *) = slot->start_routine;
    void *arg = slot->arg;
    void *res = fn(arg);

    HANDLE to_close = NULL;
    AcquireSRWLockExclusive(&g_thread_lock);
    slot->retval = res;
    slot->finished = true;
    if (slot->detached) {
        to_close = slot->handle;
        slot->handle = NULL;
        slot->in_use = false;
        slot->tid = 0u;
    }
    ReleaseSRWLockExclusive(&g_thread_lock);

    if (to_close) {
        CloseHandle(to_close);
    }
    return 0u;
}

int pthread_attr_init(pthread_attr_t *attr) {
    if (!attr) return EINVAL;
    attr->detachstate = PTHREAD_CREATE_JOINABLE;
    attr->stacksize = 0u;
    return 0;
}

int pthread_attr_destroy(pthread_attr_t *attr) {
    (void)attr;
    return 0;
}

int pthread_attr_setdetachstate(pthread_attr_t *attr, int detachstate) {
    if (!attr) return EINVAL;
    attr->detachstate = detachstate;
    return 0;
}

int pthread_attr_setstacksize(pthread_attr_t *attr, size_t stacksize) {
    if (!attr) return EINVAL;
    attr->stacksize = stacksize;
    return 0;
}

int pthread_create(pthread_t *thread,
                   const pthread_attr_t *attr,
                   void *(*start_routine)(void *),
                   void *arg) {
    if (!thread || !start_routine) {
        return EINVAL;
    }
    unsigned stack_sz = (attr && attr->stacksize > 0u && attr->stacksize <= 0xFFFFFFFFu)
                            ? (unsigned)attr->stacksize
                            : 0u;
    bool detached = (attr && attr->detachstate == PTHREAD_CREATE_DETACHED);

    AcquireSRWLockExclusive(&g_thread_lock);
    FcThreadSlot *slot = NULL;
    for (int i = 0; i < FC_MAX_THREADS; ++i) {
        if (!g_threads[i].in_use) {
            slot = &g_threads[i];
            memset(slot, 0, sizeof(*slot));
            slot->in_use = true;
            slot->start_routine = start_routine;
            slot->arg = arg;
            slot->detached = detached;
            break;
        }
    }
    if (!slot) {
        ReleaseSRWLockExclusive(&g_thread_lock);
        return EAGAIN;
    }

    unsigned tid = 0u;
    uintptr_t h = _beginthreadex(NULL, stack_sz, fc_thread_trampoline, slot,
                                 CREATE_SUSPENDED, &tid);
    if (h == 0u) {
        slot->in_use = false;
        ReleaseSRWLockExclusive(&g_thread_lock);
        return EAGAIN;
    }
    slot->handle = (HANDLE)h;
    slot->tid = (DWORD)tid;
    *thread = (pthread_t)tid;
    ReleaseSRWLockExclusive(&g_thread_lock);

    ResumeThread((HANDLE)h);
    return 0;
}

int pthread_join(pthread_t thread, void **retval) {
    DWORD target_tid = (DWORD)thread;
    HANDLE h = NULL;
    FcThreadSlot *slot = NULL;

    AcquireSRWLockExclusive(&g_thread_lock);
    for (int i = 0; i < FC_MAX_THREADS; ++i) {
        if (g_threads[i].in_use && g_threads[i].tid == target_tid) {
            if (g_threads[i].detached) {
                ReleaseSRWLockExclusive(&g_thread_lock);
                return EINVAL;
            }
            slot = &g_threads[i];
            h = slot->handle;
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_thread_lock);

    if (!slot || !h) {
        return ESRCH;
    }
    WaitForSingleObject(h, INFINITE);

    void *res = NULL;
    AcquireSRWLockExclusive(&g_thread_lock);
    res = slot->retval;
    slot->handle = NULL;
    slot->tid = 0u;
    slot->in_use = false;
    ReleaseSRWLockExclusive(&g_thread_lock);

    CloseHandle(h);
    if (retval) {
        *retval = res;
    }
    return 0;
}

int pthread_detach(pthread_t thread) {
    DWORD target_tid = (DWORD)thread;
    HANDLE to_close = NULL;
    bool found = false;

    AcquireSRWLockExclusive(&g_thread_lock);
    for (int i = 0; i < FC_MAX_THREADS; ++i) {
        if (g_threads[i].in_use && g_threads[i].tid == target_tid) {
            found = true;
            g_threads[i].detached = true;
            if (g_threads[i].finished) {
                to_close = g_threads[i].handle;
                g_threads[i].handle = NULL;
                g_threads[i].tid = 0u;
                g_threads[i].in_use = false;
            }
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_thread_lock);

    if (to_close) {
        CloseHandle(to_close);
    }
    return found ? 0 : ESRCH;
}

pthread_t pthread_self(void) {
    return (pthread_t)GetCurrentThreadId();
}

int pthread_equal(pthread_t t1, pthread_t t2) {
    return t1 == t2;
}

int sched_yield(void) {
    (void)SwitchToThread();
    return 0;
}

int pthread_mutexattr_init(pthread_mutexattr_t *attr) {
    if (!attr) return EINVAL;
    attr->type = PTHREAD_MUTEX_NORMAL;
    return 0;
}

int pthread_mutexattr_destroy(pthread_mutexattr_t *attr) {
    (void)attr;
    return 0;
}

int pthread_mutexattr_settype(pthread_mutexattr_t *attr, int type) {
    if (!attr) return EINVAL;
    attr->type = type;
    return 0;
}

int pthread_mutex_init(pthread_mutex_t *mutex, const pthread_mutexattr_t *attr) {
    if (!mutex) return EINVAL;
    InitializeSRWLock(&mutex->srw);
    mutex->recursive = (attr && attr->type == PTHREAD_MUTEX_RECURSIVE) ? 1 : 0;
    mutex->owner_tid = 0u;
    mutex->rec_count = 0u;
    return 0;
}

int pthread_mutex_destroy(pthread_mutex_t *mutex) {
    (void)mutex;
    return 0;
}

int pthread_mutex_lock(pthread_mutex_t *mutex) {
    if (!mutex) return EINVAL;
    if (!mutex->recursive) {
        AcquireSRWLockExclusive(&mutex->srw);
        return 0;
    }
    DWORD self = GetCurrentThreadId();
    if (mutex->owner_tid == self && mutex->rec_count > 0u) {
        mutex->rec_count += 1u;
        return 0;
    }
    AcquireSRWLockExclusive(&mutex->srw);
    mutex->owner_tid = self;
    mutex->rec_count = 1u;
    return 0;
}

int pthread_mutex_trylock(pthread_mutex_t *mutex) {
    if (!mutex) return EINVAL;
    if (!mutex->recursive) {
        return TryAcquireSRWLockExclusive(&mutex->srw) ? 0 : EBUSY;
    }
    DWORD self = GetCurrentThreadId();
    if (mutex->owner_tid == self && mutex->rec_count > 0u) {
        mutex->rec_count += 1u;
        return 0;
    }
    if (!TryAcquireSRWLockExclusive(&mutex->srw)) {
        return EBUSY;
    }
    mutex->owner_tid = self;
    mutex->rec_count = 1u;
    return 0;
}

int pthread_mutex_unlock(pthread_mutex_t *mutex) {
    if (!mutex) return EINVAL;
    if (!mutex->recursive) {
        ReleaseSRWLockExclusive(&mutex->srw);
        return 0;
    }
    if (mutex->rec_count > 1u) {
        mutex->rec_count -= 1u;
        return 0;
    }
    mutex->rec_count = 0u;
    mutex->owner_tid = 0u;
    ReleaseSRWLockExclusive(&mutex->srw);
    return 0;
}

int pthread_condattr_init(pthread_condattr_t *attr) {
    if (!attr) return EINVAL;
    attr->clock_id = CLOCK_REALTIME;
    return 0;
}

int pthread_condattr_destroy(pthread_condattr_t *attr) {
    (void)attr;
    return 0;
}

int pthread_condattr_setclock(pthread_condattr_t *attr, int clock_id) {
    if (!attr) return EINVAL;
    if (clock_id != CLOCK_REALTIME && clock_id != CLOCK_MONOTONIC && clock_id != CLOCK_MONOTONIC_RAW) {
        return EINVAL;
    }
    attr->clock_id = clock_id;
    return 0;
}

int pthread_cond_init(pthread_cond_t *cond, const pthread_condattr_t *attr) {
    if (!cond) return EINVAL;
    InitializeConditionVariable(&cond->cv);
    cond->clock_id = attr ? attr->clock_id : CLOCK_REALTIME;
    return 0;
}

int pthread_cond_destroy(pthread_cond_t *cond) {
    (void)cond;
    return 0;
}

int pthread_cond_wait(pthread_cond_t *cond, pthread_mutex_t *mutex) {
    if (!cond || !mutex) return EINVAL;
    DWORD saved_tid = 0u;
    unsigned int saved_cnt = 0u;
    if (mutex->recursive) {
        saved_tid = mutex->owner_tid;
        saved_cnt = mutex->rec_count;
        mutex->owner_tid = 0u;
        mutex->rec_count = 0u;
    }
    BOOL ok = SleepConditionVariableSRW(&cond->cv, &mutex->srw, INFINITE, 0);
    if (mutex->recursive) {
        mutex->owner_tid = saved_tid;
        mutex->rec_count = saved_cnt;
    }
    return ok ? 0 : EINVAL;
}

int pthread_cond_timedwait(pthread_cond_t *cond,
                           pthread_mutex_t *mutex,
                           const struct timespec *abstime) {
    if (!cond || !mutex || !abstime) return EINVAL;
    struct timespec now;
    if (clock_gettime(cond->clock_id, &now) != 0) {
        return EINVAL;
    }
    int64_t diff_sec = (int64_t)abstime->tv_sec - (int64_t)now.tv_sec;
    int64_t diff_nsec = (int64_t)abstime->tv_nsec - (int64_t)now.tv_nsec;
    int64_t diff_ms = 0;
    if (diff_sec > 2000000LL) {
        diff_ms = 0x7FFFFFFFLL;
    } else if (diff_sec < -2000000LL) {
        return ETIMEDOUT;
    } else {
        int64_t total_ns = diff_sec * 1000000000LL + diff_nsec;
        if (total_ns <= 0) {
            return ETIMEDOUT;
        }
        diff_ms = (total_ns + 999999LL) / 1000000LL;
        if (diff_ms > 0xFFFFFFFELL) {
            diff_ms = 0xFFFFFFFELL;
        }
    }

    DWORD saved_tid = 0u;
    unsigned int saved_cnt = 0u;
    if (mutex->recursive) {
        saved_tid = mutex->owner_tid;
        saved_cnt = mutex->rec_count;
        mutex->owner_tid = 0u;
        mutex->rec_count = 0u;
    }
    BOOL ok = SleepConditionVariableSRW(&cond->cv, &mutex->srw, (DWORD)diff_ms, 0);
    DWORD err = ok ? 0u : GetLastError();
    if (mutex->recursive) {
        mutex->owner_tid = saved_tid;
        mutex->rec_count = saved_cnt;
    }
    if (!ok) {
        return (err == ERROR_TIMEOUT) ? ETIMEDOUT : EINVAL;
    }
    return 0;
}

int pthread_cond_signal(pthread_cond_t *cond) {
    if (!cond) return EINVAL;
    WakeConditionVariable(&cond->cv);
    return 0;
}

int pthread_cond_broadcast(pthread_cond_t *cond) {
    if (!cond) return EINVAL;
    WakeAllConditionVariable(&cond->cv);
    return 0;
}

int pthread_rwlock_init(pthread_rwlock_t *rwlock, const pthread_rwlockattr_t *attr) {
    (void)attr;
    if (!rwlock) return EINVAL;
    InitializeSRWLock(&rwlock->srw);
    rwlock->writer_tid = 0;
    return 0;
}

int pthread_rwlock_destroy(pthread_rwlock_t *rwlock) {
    (void)rwlock;
    return 0;
}

int pthread_rwlock_rdlock(pthread_rwlock_t *rwlock) {
    if (!rwlock) return EINVAL;
    AcquireSRWLockShared(&rwlock->srw);
    return 0;
}

int pthread_rwlock_wrlock(pthread_rwlock_t *rwlock) {
    if (!rwlock) return EINVAL;
    AcquireSRWLockExclusive(&rwlock->srw);
    InterlockedExchange(&rwlock->writer_tid, (LONG)GetCurrentThreadId());
    return 0;
}

int pthread_rwlock_unlock(pthread_rwlock_t *rwlock) {
    if (!rwlock) return EINVAL;
    LONG self = (LONG)GetCurrentThreadId();
    if (InterlockedCompareExchange(&rwlock->writer_tid, 0, self) == self) {
        ReleaseSRWLockExclusive(&rwlock->srw);
    } else {
        ReleaseSRWLockShared(&rwlock->srw);
    }
    return 0;
}

typedef struct FcOnceCtx {
    void (*fn)(void);
} FcOnceCtx;

static BOOL CALLBACK fc_once_trampoline(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once;
    (void)ctx;
    FcOnceCtx *c = (FcOnceCtx *)param;
    if (c && c->fn) {
        c->fn();
    }
    return TRUE;
}

int pthread_once(pthread_once_t *once_control, void (*init_routine)(void)) {
    if (!once_control || !init_routine) return EINVAL;
    FcOnceCtx ctx;
    ctx.fn = init_routine;
    InitOnceExecuteOnce(once_control, fc_once_trampoline, &ctx, NULL);
    return 0;
}

/* ---- Clocks & High-Resolution Sleep ---- */

static INIT_ONCE g_qpc_once = INIT_ONCE_STATIC_INIT;
static LARGE_INTEGER g_qpc_freq;

static BOOL CALLBACK fc_qpc_init_cb(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once;
    (void)param;
    (void)ctx;
    QueryPerformanceFrequency(&g_qpc_freq);
    if (g_qpc_freq.QuadPart <= 0) {
        g_qpc_freq.QuadPart = 10000000LL;
    }
    return TRUE;
}

int clock_gettime(int clk_id, struct timespec *tp) {
    if (!tp) {
        errno = EINVAL;
        return -1;
    }
    if (clk_id == CLOCK_MONOTONIC || clk_id == CLOCK_MONOTONIC_RAW) {
        InitOnceExecuteOnce(&g_qpc_once, fc_qpc_init_cb, NULL, NULL);
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        int64_t sec = now.QuadPart / g_qpc_freq.QuadPart;
        int64_t rem = now.QuadPart % g_qpc_freq.QuadPart;
        int64_t nsec = (rem * 1000000000LL) / g_qpc_freq.QuadPart;
        tp->tv_sec = (time_t)sec;
        tp->tv_nsec = (long)nsec;
        return 0;
    }
    if (clk_id == CLOCK_REALTIME) {
        FILETIME ft;
        GetSystemTimePreciseAsFileTime(&ft);
        int64_t sec = 0;
        int64_t nsec = 0;
        fc_filetime_to_unix(&ft, &sec, &nsec);
        tp->tv_sec = (time_t)sec;
        tp->tv_nsec = (long)nsec;
        return 0;
    }
    errno = EINVAL;
    return -1;
}

int nanosleep(const struct timespec *req, struct timespec *rem) {
    if (!req || req->tv_sec < 0 || req->tv_nsec < 0 || req->tv_nsec >= 1000000000L) {
        errno = EINVAL;
        return -1;
    }
    /* Compute duration BEFORE touching rem because POSIX allows req == rem. */
    int64_t total_100ns = (int64_t)req->tv_sec * 10000000LL + ((int64_t)req->tv_nsec + 99LL) / 100LL;
    if (rem) {
        rem->tv_sec = 0;
        rem->tv_nsec = 0;
    }
    if (total_100ns <= 0) {
        return 0;
    }
    HANDLE timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                          TIMER_ALL_ACCESS);
    if (timer) {
        LARGE_INTEGER due;
        due.QuadPart = -total_100ns;
        if (SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE)) {
            WaitForSingleObject(timer, INFINITE);
            CloseHandle(timer);
            return 0;
        }
        CloseHandle(timer);
    }
    DWORD ms = (DWORD)((total_100ns + 9999LL) / 10000LL);
    if (ms == 0u) {
        ms = 1u;
    }
    Sleep(ms);
    return 0;
}

int usleep(unsigned int usec) {
    struct timespec ts;
    ts.tv_sec = (time_t)(usec / 1000000u);
    ts.tv_nsec = (long)((usec % 1000000u) * 1000u);
    return nanosleep(&ts, NULL);
}

unsigned int sleep(unsigned int seconds) {
    Sleep((DWORD)seconds * 1000u);
    return 0u;
}

int gettimeofday(struct timeval *tv, void *tz) {
    (void)tz;
    if (!tv) {
        errno = EINVAL;
        return -1;
    }
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
        return -1;
    }
    tv->tv_sec = (long)ts.tv_sec;
    tv->tv_usec = (long)(ts.tv_nsec / 1000L);
    return 0;
}

struct tm *localtime_r(const time_t *timep, struct tm *result) {
    if (!timep || !result) return NULL;
    return (localtime_s(result, timep) == 0) ? result : NULL;
}

struct tm *gmtime_r(const time_t *timep, struct tm *result) {
    if (!timep || !result) return NULL;
    return (gmtime_s(result, timep) == 0) ? result : NULL;
}

time_t timegm(struct tm *tm) {
    if (!tm) return (time_t)-1;
    return _mkgmtime(tm);
}

/* ---- Strings & Memory Search ---- */

char *strcasestr(const char *haystack, const char *needle) {
    if (!haystack || !needle) return NULL;
    if (needle[0] == '\0') return (char *)haystack;
    size_t nlen = strlen(needle);
    for (const char *p = haystack; *p != '\0'; ++p) {
        if (_strnicmp(p, needle, nlen) == 0) {
            return (char *)p;
        }
    }
    return NULL;
}

char *strndup(const char *s, size_t n) {
    if (!s) return NULL;
    size_t len = 0u;
    while (len < n && s[len] != '\0') {
        ++len;
    }
    char *out = (char *)malloc(len + 1u);
    if (!out) {
        errno = ENOMEM;
        return NULL;
    }
    if (len > 0u) {
        memcpy(out, s, len);
    }
    out[len] = '\0';
    return out;
}

char *fc_win_strdup(const char *s) {
    if (!s) return NULL;
    size_t len = strlen(s);
    char *out = (char *)malloc(len + 1u);
    if (!out) {
        errno = ENOMEM;
        return NULL;
    }
    memcpy(out, s, len + 1u);
    return out;
}

void *memmem(const void *haystack, size_t haystacklen, const void *needle, size_t needlelen) {
    if (needlelen == 0u) return (void *)haystack;
    if (!haystack || !needle || haystacklen < needlelen) return NULL;
    const uint8_t *h = (const uint8_t *)haystack;
    const uint8_t *n = (const uint8_t *)needle;
    size_t limit = haystacklen - needlelen;
    for (size_t i = 0u; i <= limit; ++i) {
        if (h[i] == n[0] && memcmp(h + i, n, needlelen) == 0) {
            return (void *)(h + i);
        }
    }
    return NULL;
}

char *strtok_r(char *str, const char *delim, char **saveptr) {
    return strtok_s(str, delim, saveptr);
}

ssize_t getline(char **lineptr, size_t *n, FILE *stream) {
    if (!lineptr || !n || !stream) {
        errno = EINVAL;
        return -1;
    }
    if (*lineptr == NULL || *n == 0u) {
        size_t init_cap = 128u;
        char *buf = (char *)malloc(init_cap);
        if (!buf) {
            errno = ENOMEM;
            return -1;
        }
        *lineptr = buf;
        *n = init_cap;
    }
    size_t len = 0u;
    for (;;) {
        int ch = fgetc(stream);
        if (ch == EOF) {
            if (len == 0u) {
                return -1;
            }
            break;
        }
        if (len + 2u > *n) {
            size_t next_cap = (*n <= SIZE_MAX / 2u) ? (*n * 2u) : (len + 2u);
            char *grown = (char *)realloc(*lineptr, next_cap);
            if (!grown) {
                errno = ENOMEM;
                return -1;
            }
            *lineptr = grown;
            *n = next_cap;
        }
        (*lineptr)[len++] = (char)ch;
        if (ch == '\n') {
            break;
        }
    }
    (*lineptr)[len] = '\0';
    return (ssize_t)len;
}

/* ---- Env, Sysconf, Anonymous Mmap, Signals ---- */

int setenv(const char *name, const char *value, int overwrite) {
    if (!name || name[0] == '\0' || strchr(name, '=') != NULL || !value) {
        errno = EINVAL;
        return -1;
    }
    if (!overwrite && getenv(name) != NULL) {
        return 0;
    }
    return (_putenv_s(name, value) == 0) ? 0 : -1;
}

int unsetenv(const char *name) {
    if (!name || name[0] == '\0' || strchr(name, '=') != NULL) {
        errno = EINVAL;
        return -1;
    }
    return (_putenv_s(name, "") == 0) ? 0 : -1;
}

long sysconf(int name) {
    if (name == _SC_CLK_TCK) {
        return 1000L;
    }
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    if (name == _SC_PAGESIZE) {
        return (long)si.dwPageSize;
    }
    if (name == _SC_NPROCESSORS_ONLN) {
        return (long)si.dwNumberOfProcessors;
    }
    errno = EINVAL;
    return -1L;
}

void *mmap(void *addr, size_t length, int prot, int flags, int fd, int64_t offset) {
    (void)addr;
    (void)offset;
    if (length == 0u || (flags & MAP_ANON) == 0 || fd != -1) {
        errno = ENOSYS;
        return MAP_FAILED;
    }
    DWORD wprot = PAGE_READWRITE;
    if (prot == PROT_NONE) {
        wprot = PAGE_NOACCESS;
    } else if ((prot & PROT_WRITE) == 0) {
        wprot = PAGE_READONLY;
    }
    void *p = VirtualAlloc(NULL, length, MEM_COMMIT | MEM_RESERVE, wprot);
    if (!p) {
        errno = ENOMEM;
        return MAP_FAILED;
    }
    return p;
}

int munmap(void *addr, size_t length) {
    (void)length;
    if (!addr || addr == MAP_FAILED) {
        errno = EINVAL;
        return -1;
    }
    return VirtualFree(addr, 0, MEM_RELEASE) ? 0 : -1;
}

int sigemptyset(sigset_t *set) {
    if (!set) return -1;
    *set = 0u;
    return 0;
}

int sigaddset(sigset_t *set, int signum) {
    if (!set || signum <= 0 || signum >= 64) return -1;
    *set |= (1ULL << (unsigned)signum);
    return 0;
}

int sigfillset(sigset_t *set) {
    if (!set) return -1;
    *set = ~(uint64_t)0u;
    return 0;
}

int sigaction(int signum, const struct sigaction *act, struct sigaction *oldact) {
    if (oldact) {
        memset(oldact, 0, sizeof(*oldact));
    }
    if (signum == SIGPIPE || signum == SIGHUP || signum == SIGCHLD ||
        signum == SIGUSR1 || signum == SIGUSR2 || signum == SIGALRM) {
        return 0;
    }
    if (act && (signum == SIGINT || signum == SIGTERM || signum == SIGABRT)) {
        void (*prev)(int) = signal(signum, act->sa_handler);
        if (oldact && prev != SIG_ERR) {
            oldact->sa_handler = prev;
        }
    }
    return 0;
}

/* ---- Subprocess Spawn (posix_spawn + Job Objects + waitpid + kill) ---- */

enum {
    FC_SA_CLOSE = 1,
    FC_SA_DUP2 = 2,
    FC_SA_OPEN = 3
};

static bool fc_sa_push(posix_spawn_file_actions_t *fa, const FcSpawnAction *act) {
    if (fa->count >= fa->cap) {
        size_t next = (fa->cap == 0u) ? 8u : (fa->cap * 2u);
        FcSpawnAction *grown = (FcSpawnAction *)realloc(fa->actions, next * sizeof(FcSpawnAction));
        if (!grown) {
            return false;
        }
        fa->actions = grown;
        fa->cap = next;
    }
    fa->actions[fa->count++] = *act;
    return true;
}

int posix_spawn_file_actions_init(posix_spawn_file_actions_t *fa) {
    if (!fa) return EINVAL;
    memset(fa, 0, sizeof(*fa));
    return 0;
}

int posix_spawn_file_actions_destroy(posix_spawn_file_actions_t *fa) {
    if (!fa) return EINVAL;
    for (size_t i = 0u; i < fa->count; ++i) {
        free(fa->actions[i].path);
    }
    free(fa->actions);
    free(fa->chdir_path);
    memset(fa, 0, sizeof(*fa));
    return 0;
}

int posix_spawn_file_actions_addclose(posix_spawn_file_actions_t *fa, int fd) {
    if (!fa || fd < 0) return EBADF;
    FcSpawnAction act;
    memset(&act, 0, sizeof(act));
    act.kind = FC_SA_CLOSE;
    act.fd1 = fd;
    return fc_sa_push(fa, &act) ? 0 : ENOMEM;
}

int posix_spawn_file_actions_adddup2(posix_spawn_file_actions_t *fa, int fd, int newfd) {
    if (!fa || fd < 0 || newfd < 0) return EBADF;
    FcSpawnAction act;
    memset(&act, 0, sizeof(act));
    act.kind = FC_SA_DUP2;
    act.fd1 = fd;
    act.fd2 = newfd;
    return fc_sa_push(fa, &act) ? 0 : ENOMEM;
}

int posix_spawn_file_actions_addopen(posix_spawn_file_actions_t *fa,
                                     int fd,
                                     const char *path,
                                     int oflag,
                                     mode_t mode) {
    if (!fa || fd < 0 || !path) return EINVAL;
    char *dup = fc_win_strdup(path);
    if (!dup) return ENOMEM;
    FcSpawnAction act;
    memset(&act, 0, sizeof(act));
    act.kind = FC_SA_OPEN;
    act.fd1 = fd;
    act.oflag = oflag;
    act.mode = mode;
    act.path = dup;
    if (!fc_sa_push(fa, &act)) {
        free(dup);
        return ENOMEM;
    }
    return 0;
}

int posix_spawn_file_actions_addchdir_np(posix_spawn_file_actions_t *fa, const char *path) {
    if (!fa || !path) return EINVAL;
    char *dup = fc_win_strdup(path);
    if (!dup) return ENOMEM;
    free(fa->chdir_path);
    fa->chdir_path = dup;
    return 0;
}

int posix_spawn_file_actions_addchdir(posix_spawn_file_actions_t *fa, const char *path) {
    return posix_spawn_file_actions_addchdir_np(fa, path);
}

int posix_spawnattr_init(posix_spawnattr_t *attr) {
    if (!attr) return EINVAL;
    memset(attr, 0, sizeof(*attr));
    return 0;
}

int posix_spawnattr_destroy(posix_spawnattr_t *attr) {
    (void)attr;
    return 0;
}

int posix_spawnattr_setflags(posix_spawnattr_t *attr, short flags) {
    if (!attr) return EINVAL;
    attr->flags = flags;
    return 0;
}

int posix_spawnattr_setpgroup(posix_spawnattr_t *attr, pid_t pgroup) {
    if (!attr) return EINVAL;
    attr->pgroup = pgroup;
    return 0;
}

int posix_spawnattr_setsigdefault(posix_spawnattr_t *attr, const sigset_t *sigdefault) {
    if (!attr || !sigdefault) return EINVAL;
    attr->sigdefault = *sigdefault;
    return 0;
}

int posix_spawnattr_setsigmask(posix_spawnattr_t *attr, const sigset_t *sigmask) {
    if (!attr || !sigmask) return EINVAL;
    attr->sigmask = *sigmask;
    return 0;
}

typedef struct FcProcEntry {
    bool in_use;
    DWORD pid;
    HANDLE hProcess;
    HANDLE hJob;
    int killed_sig;
} FcProcEntry;

#define FC_MAX_PROCS 256

static SRWLOCK g_proc_lock = SRWLOCK_INIT;
static FcProcEntry g_procs[FC_MAX_PROCS];

static bool fc_proc_register(DWORD pid, HANDLE hProcess, HANDLE hJob) {
    AcquireSRWLockExclusive(&g_proc_lock);
    for (int i = 0; i < FC_MAX_PROCS; ++i) {
        if (!g_procs[i].in_use) {
            g_procs[i].in_use = true;
            g_procs[i].pid = pid;
            g_procs[i].hProcess = hProcess;
            g_procs[i].hJob = hJob;
            g_procs[i].killed_sig = 0;
            ReleaseSRWLockExclusive(&g_proc_lock);
            return true;
        }
    }
    ReleaseSRWLockExclusive(&g_proc_lock);
    return false;
}

typedef struct FcWBuf {
    wchar_t *data;
    size_t len;
    size_t cap;
} FcWBuf;

static bool fc_wbuf_reserve(FcWBuf *b, size_t extra) {
    if (b->len + extra + 1u <= b->cap) {
        return true;
    }
    size_t next = (b->cap == 0u) ? 256u : (b->cap * 2u);
    while (next < b->len + extra + 1u) {
        next *= 2u;
    }
    wchar_t *grown = (wchar_t *)realloc(b->data, next * sizeof(wchar_t));
    if (!grown) {
        return false;
    }
    b->data = grown;
    b->cap = next;
    return true;
}

static bool fc_wbuf_append_c(FcWBuf *b, wchar_t c) {
    if (!fc_wbuf_reserve(b, 1u)) return false;
    b->data[b->len++] = c;
    b->data[b->len] = L'\0';
    return true;
}

static bool fc_wbuf_append_w(FcWBuf *b, const wchar_t *s) {
    size_t slen = wcslen(s);
    if (!fc_wbuf_reserve(b, slen)) return false;
    memcpy(b->data + b->len, s, slen * sizeof(wchar_t));
    b->len += slen;
    b->data[b->len] = L'\0';
    return true;
}

/* MSVC CommandLineToArgvW-exact argument quoting. */
static bool fc_wbuf_append_arg_quoted(FcWBuf *b, const wchar_t *arg) {
    bool needs_quote = (arg[0] == L'\0');
    for (const wchar_t *p = arg; *p != L'\0'; ++p) {
        if (*p == L' ' || *p == L'\t' || *p == L'"' || *p == L'\n' || *p == L'\v') {
            needs_quote = true;
            break;
        }
    }
    if (!needs_quote) {
        return fc_wbuf_append_w(b, arg);
    }
    if (!fc_wbuf_append_c(b, L'"')) return false;
    size_t bs = 0u;
    for (const wchar_t *p = arg; *p != L'\0'; ++p) {
        if (*p == L'\\') {
            ++bs;
        } else if (*p == L'"') {
            for (size_t k = 0u; k < bs * 2u + 1u; ++k) {
                if (!fc_wbuf_append_c(b, L'\\')) return false;
            }
            if (!fc_wbuf_append_c(b, L'"')) return false;
            bs = 0u;
        } else {
            for (size_t k = 0u; k < bs; ++k) {
                if (!fc_wbuf_append_c(b, L'\\')) return false;
            }
            bs = 0u;
            if (!fc_wbuf_append_c(b, *p)) return false;
        }
    }
    for (size_t k = 0u; k < bs * 2u; ++k) {
        if (!fc_wbuf_append_c(b, L'\\')) return false;
    }
    return fc_wbuf_append_c(b, L'"');
}

static bool fc_ends_with_ci_w(const wchar_t *s, const wchar_t *suffix) {
    size_t slen = wcslen(s);
    size_t xlen = wcslen(suffix);
    if (slen < xlen) return false;
    return _wcsicmp(s + slen - xlen, suffix) == 0;
}

static wchar_t *fc_resolve_exe_w(const char *path) {
    if (!path || path[0] == '\0') return NULL;
    wchar_t *wraw = fc_utf8_to_wide_alloc(path);
    if (!wraw) return NULL;
    /* Normalize forward slashes to backslashes so cmd.exe /c .cmd execution works cleanly. */
    for (wchar_t *p = wraw; *p != L'\0'; ++p) {
        if (*p == L'/') {
            *p = L'\\';
        }
    }

    bool has_sep = (wcschr(wraw, L'\\') != NULL || wraw[1] == L':');
    static const wchar_t *const EXTS[] = { L"", L".exe", L".cmd", L".bat", L".com" };

    if (has_sep) {
        for (size_t i = 0u; i < sizeof(EXTS) / sizeof(EXTS[0]); ++i) {
            size_t need = wcslen(wraw) + wcslen(EXTS[i]) + 1u;
            wchar_t *cand = (wchar_t *)malloc(need * sizeof(wchar_t));
            if (!cand) {
                free(wraw);
                return NULL;
            }
            wcscpy(cand, wraw);
            wcscat(cand, EXTS[i]);
            DWORD attrs = GetFileAttributesW(cand);
            if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0u) {
                free(wraw);
                return cand;
            }
            free(cand);
        }
        return wraw;
    }

    for (size_t i = 0u; i < sizeof(EXTS) / sizeof(EXTS[0]); ++i) {
        wchar_t found[PATH_MAX];
        DWORD n = SearchPathW(NULL, wraw, EXTS[i][0] ? EXTS[i] : NULL, PATH_MAX, found, NULL);
        if (n > 0u && n < PATH_MAX) {
            free(wraw);
            return _wcsdup(found);
        }
    }
    return wraw;
}

static int fc_wenv_cmp(const void *a, const void *b) {
    const wchar_t *sa = *(const wchar_t *const *)a;
    const wchar_t *sb = *(const wchar_t *const *)b;
    const wchar_t *ea = wcschr(sa, L'=');
    const wchar_t *eb = wcschr(sb, L'=');
    size_t la = ea ? (size_t)(ea - sa) : wcslen(sa);
    size_t lb = eb ? (size_t)(eb - sb) : wcslen(sb);
    size_t lm = (la < lb) ? la : lb;
    int c = _wcsnicmp(sa, sb, lm);
    if (c != 0) return c;
    return (la < lb) ? -1 : ((la > lb) ? 1 : 0);
}

static wchar_t *fc_build_env_block_w(char *const envp[]) {
    if (!envp) {
        return NULL;
    }
    size_t count = 0u;
    while (envp[count] != NULL) {
        ++count;
    }
    wchar_t **witems = (wchar_t **)calloc(count ? count : 1u, sizeof(wchar_t *));
    if (!witems) {
        return NULL;
    }
    size_t total_chars = 2u;
    size_t valid = 0u;
    for (size_t i = 0u; i < count; ++i) {
        wchar_t *wi = fc_utf8_to_wide_alloc(envp[i]);
        if (wi) {
            total_chars += wcslen(wi) + 1u;
            witems[valid++] = wi;
        }
    }
    if (valid > 1u) {
        qsort(witems, valid, sizeof(wchar_t *), fc_wenv_cmp);
    }
    wchar_t *block = (wchar_t *)calloc(total_chars, sizeof(wchar_t));
    if (block) {
        size_t pos = 0u;
        for (size_t i = 0u; i < valid; ++i) {
            size_t len = wcslen(witems[i]);
            memcpy(block + pos, witems[i], (len + 1u) * sizeof(wchar_t));
            pos += len + 1u;
        }
        block[pos] = L'\0';
    }
    for (size_t i = 0u; i < valid; ++i) {
        free(witems[i]);
    }
    free(witems);
    return block;
}

static HANDLE fc_open_nul_inheritable(DWORD access) {
    SECURITY_ATTRIBUTES sa;
    memset(&sa, 0, sizeof(sa));
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    return CreateFileW(L"NUL", access, FILE_SHARE_READ | FILE_SHARE_WRITE,
                       &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
}

static HANDLE fc_dup_inheritable(HANDLE src) {
    if (!src || src == INVALID_HANDLE_VALUE) {
        return INVALID_HANDLE_VALUE;
    }
    HANDLE dst = INVALID_HANDLE_VALUE;
    HANDLE cur = GetCurrentProcess();
    if (!DuplicateHandle(cur, src, cur, &dst, 0, TRUE, DUPLICATE_SAME_ACCESS)) {
        return INVALID_HANDLE_VALUE;
    }
    return dst;
}

static int fc_spawn_impl(pid_t *pid,
                         const char *path,
                         const posix_spawn_file_actions_t *file_actions,
                         const posix_spawnattr_t *attrp,
                         char *const argv[],
                         char *const envp[]) {
    if (!pid || !path || !argv) {
        return EINVAL;
    }
    wchar_t *wexe = fc_resolve_exe_w(path);
    if (!wexe) {
        return ENOENT;
    }
    DWORD exe_attrs = GetFileAttributesW(wexe);
    if (exe_attrs == INVALID_FILE_ATTRIBUTES || (exe_attrs & FILE_ATTRIBUTE_DIRECTORY) != 0u) {
        free(wexe);
        return ENOENT;
    }

    bool is_batch = fc_ends_with_ci_w(wexe, L".cmd") || fc_ends_with_ci_w(wexe, L".bat");
    FcWBuf cmd;
    memset(&cmd, 0, sizeof(cmd));

    wchar_t *app_name = NULL;
    if (is_batch) {
        wchar_t comspec[PATH_MAX];
        DWORD n = GetEnvironmentVariableW(L"COMSPEC", comspec, PATH_MAX);
        if (n == 0u || n >= PATH_MAX) {
            wcscpy(comspec, L"C:\\Windows\\System32\\cmd.exe");
        }
        app_name = _wcsdup(comspec);
        if (!app_name ||
            !fc_wbuf_append_arg_quoted(&cmd, app_name) ||
            !fc_wbuf_append_w(&cmd, L" /d /s /c \"") ||
            !fc_wbuf_append_arg_quoted(&cmd, wexe)) {
            free(app_name);
            free(wexe);
            free(cmd.data);
            return ENOMEM;
        }
        for (size_t i = 1u; argv[0] != NULL && argv[i] != NULL; ++i) {
            wchar_t *wa = fc_utf8_to_wide_alloc(argv[i]);
            bool ok = wa && fc_wbuf_append_c(&cmd, L' ') && fc_wbuf_append_arg_quoted(&cmd, wa);
            free(wa);
            if (!ok) {
                free(app_name);
                free(wexe);
                free(cmd.data);
                return ENOMEM;
            }
        }
        if (!fc_wbuf_append_c(&cmd, L'"')) {
            free(app_name);
            free(wexe);
            free(cmd.data);
            return ENOMEM;
        }
    } else {
        app_name = _wcsdup(wexe);
        if (!app_name || !fc_wbuf_append_arg_quoted(&cmd, wexe)) {
            free(app_name);
            free(wexe);
            free(cmd.data);
            return ENOMEM;
        }
        for (size_t i = 1u; argv[0] != NULL && argv[i] != NULL; ++i) {
            wchar_t *wa = fc_utf8_to_wide_alloc(argv[i]);
            bool ok = wa && fc_wbuf_append_c(&cmd, L' ') && fc_wbuf_append_arg_quoted(&cmd, wa);
            free(wa);
            if (!ok) {
                free(app_name);
                free(wexe);
                free(cmd.data);
                return ENOMEM;
            }
        }
    }
    free(wexe);

    /* Resolve child STDIN(0), STDOUT(1), STDERR(2) handles from file_actions. */
    HANDLE std_h[3] = { INVALID_HANDLE_VALUE, INVALID_HANDLE_VALUE, INVALID_HANDLE_VALUE };
    bool std_set[3] = { false, false, false };

    if (file_actions) {
        for (size_t i = 0u; i < file_actions->count; ++i) {
            const FcSpawnAction *a = &file_actions->actions[i];
            if (a->kind == FC_SA_DUP2 && a->fd2 >= 0 && a->fd2 <= 2) {
                if (std_h[a->fd2] != INVALID_HANDLE_VALUE) {
                    CloseHandle(std_h[a->fd2]);
                    std_h[a->fd2] = INVALID_HANDLE_VALUE;
                }
                intptr_t osfh = _get_osfhandle(a->fd1);
                if (osfh != -1) {
                    std_h[a->fd2] = fc_dup_inheritable((HANDLE)osfh);
                    std_set[a->fd2] = true;
                }
            } else if (a->kind == FC_SA_OPEN && a->fd1 >= 0 && a->fd1 <= 2) {
                if (std_h[a->fd1] != INVALID_HANDLE_VALUE) {
                    CloseHandle(std_h[a->fd1]);
                    std_h[a->fd1] = INVALID_HANDLE_VALUE;
                }
                if (a->path && strcmp(a->path, "/dev/null") == 0) {
                    DWORD acc = ((a->oflag & (_O_WRONLY | _O_RDWR)) != 0)
                                    ? (GENERIC_READ | GENERIC_WRITE)
                                    : GENERIC_READ;
                    std_h[a->fd1] = fc_open_nul_inheritable(acc);
                    std_set[a->fd1] = true;
                } else if (a->path) {
                    wchar_t *wp = fc_utf8_to_wide_alloc(a->path);
                    if (wp) {
                        SECURITY_ATTRIBUTES sa;
                        memset(&sa, 0, sizeof(sa));
                        sa.nLength = sizeof(sa);
                        sa.bInheritHandle = TRUE;
                        DWORD acc = GENERIC_READ;
                        if ((a->oflag & _O_RDWR) != 0) acc = GENERIC_READ | GENERIC_WRITE;
                        else if ((a->oflag & _O_WRONLY) != 0) acc = GENERIC_WRITE;
                        DWORD disp = ((a->oflag & _O_CREAT) != 0) ? CREATE_ALWAYS : OPEN_EXISTING;
                        std_h[a->fd1] = CreateFileW(wp, acc,
                                                    FILE_SHARE_READ | FILE_SHARE_WRITE,
                                                    &sa, disp, FILE_ATTRIBUTE_NORMAL, NULL);
                        free(wp);
                        std_set[a->fd1] = true;
                    }
                }
            }
        }
    }

    static const DWORD STD_IDS[3] = { STD_INPUT_HANDLE, STD_OUTPUT_HANDLE, STD_ERROR_HANDLE };
    for (int s = 0; s < 3; ++s) {
        if (!std_set[s]) {
            HANDLE cur = GetStdHandle(STD_IDS[s]);
            if (cur && cur != INVALID_HANDLE_VALUE) {
                std_h[s] = fc_dup_inheritable(cur);
            }
            if (std_h[s] == INVALID_HANDLE_VALUE) {
                std_h[s] = fc_open_nul_inheritable(s == 0 ? GENERIC_READ : GENERIC_WRITE);
            }
        }
    }

    HANDLE inherit_list[3];
    DWORD inherit_count = 0u;
    for (int s = 0; s < 3; ++s) {
        if (std_h[s] != INVALID_HANDLE_VALUE && std_h[s] != NULL) {
            inherit_list[inherit_count++] = std_h[s];
        }
    }

    STARTUPINFOEXW siex;
    memset(&siex, 0, sizeof(siex));
    siex.StartupInfo.cb = sizeof(siex);
    siex.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    siex.StartupInfo.hStdInput = std_h[0];
    siex.StartupInfo.hStdOutput = std_h[1];
    siex.StartupInfo.hStdError = std_h[2];

    LPPROC_THREAD_ATTRIBUTE_LIST attr_list = NULL;
    SIZE_T attr_size = 0u;
    bool use_attr_list = false;
    if (inherit_count > 0u) {
        InitializeProcThreadAttributeList(NULL, 1, 0, &attr_size);
        if (attr_size > 0u) {
            attr_list = (LPPROC_THREAD_ATTRIBUTE_LIST)malloc(attr_size);
            if (attr_list && InitializeProcThreadAttributeList(attr_list, 1, 0, &attr_size)) {
                if (UpdateProcThreadAttribute(attr_list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                              inherit_list, inherit_count * sizeof(HANDLE),
                                              NULL, NULL)) {
                    siex.lpAttributeList = attr_list;
                    use_attr_list = true;
                } else {
                    DeleteProcThreadAttributeList(attr_list);
                }
            }
        }
    }

    wchar_t *wdir = (file_actions && file_actions->chdir_path)
                        ? fc_utf8_to_wide_alloc(file_actions->chdir_path)
                        : NULL;
    wchar_t *wenv = fc_build_env_block_w(envp);

    DWORD cflags = CREATE_SUSPENDED | CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT;
    if (use_attr_list) {
        cflags |= EXTENDED_STARTUPINFO_PRESENT;
    } else {
        siex.StartupInfo.cb = sizeof(STARTUPINFOW);
    }
    if (attrp && (attrp->flags & POSIX_SPAWN_SETPGROUP) != 0) {
        cflags |= CREATE_NEW_PROCESS_GROUP;
    }

    PROCESS_INFORMATION pi;
    memset(&pi, 0, sizeof(pi));
    BOOL created = CreateProcessW(app_name,
                                  cmd.data,
                                  NULL,
                                  NULL,
                                  inherit_count > 0u ? TRUE : FALSE,
                                  cflags,
                                  wenv,
                                  wdir,
                                  &siex.StartupInfo,
                                  &pi);
    DWORD cerr = created ? 0u : GetLastError();

    if (use_attr_list) {
        DeleteProcThreadAttributeList(attr_list);
    }
    free(attr_list);
    free(wenv);
    free(wdir);
    free(app_name);
    free(cmd.data);
    for (int s = 0; s < 3; ++s) {
        if (std_h[s] != INVALID_HANDLE_VALUE && std_h[s] != NULL) {
            CloseHandle(std_h[s]);
        }
    }

    if (!created) {
        return fc_winerr_to_errno(cerr);
    }

    /* Attach child to a Win32 Job Object so kill(-pid) & host exit clean up entire process tree. */
    HANDLE hJob = CreateJobObjectW(NULL, NULL);
    if (hJob) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli;
        memset(&jeli, 0, sizeof(jeli));
        jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        (void)SetInformationJobObject(hJob, JobObjectExtendedLimitInformation,
                                      &jeli, (DWORD)sizeof(jeli));
        if (!AssignProcessToJobObject(hJob, pi.hProcess)) {
            CloseHandle(hJob);
            hJob = NULL;
        }
    }

    if (!fc_proc_register(pi.dwProcessId, pi.hProcess, hJob)) {
        TerminateProcess(pi.hProcess, 1u);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        if (hJob) CloseHandle(hJob);
        return EAGAIN;
    }

    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);

    *pid = (pid_t)pi.dwProcessId;
    return 0;
}

int posix_spawn(pid_t *pid,
                const char *path,
                const posix_spawn_file_actions_t *file_actions,
                const posix_spawnattr_t *attrp,
                char *const argv[],
                char *const envp[]) {
    return fc_spawn_impl(pid, path, file_actions, attrp, argv, envp);
}

int posix_spawnp(pid_t *pid,
                 const char *file,
                 const posix_spawn_file_actions_t *file_actions,
                 const posix_spawnattr_t *attrp,
                 char *const argv[],
                 char *const envp[]) {
    return fc_spawn_impl(pid, file, file_actions, attrp, argv, envp);
}

pid_t waitpid(pid_t pid, int *status, int options) {
    if (pid <= 0) {
        errno = ECHILD;
        return -1;
    }
    DWORD target = (DWORD)pid;
    HANDLE hProc = NULL;
    int slot_idx = -1;

    AcquireSRWLockShared(&g_proc_lock);
    for (int i = 0; i < FC_MAX_PROCS; ++i) {
        if (g_procs[i].in_use && g_procs[i].pid == target) {
            slot_idx = i;
            hProc = g_procs[i].hProcess;
            break;
        }
    }
    ReleaseSRWLockShared(&g_proc_lock);

    if (slot_idx < 0 || !hProc) {
        errno = ECHILD;
        return -1;
    }

    DWORD wait_ms = ((options & WNOHANG) != 0) ? 0u : INFINITE;
    DWORD wrc = WaitForSingleObject(hProc, wait_ms);
    if (wrc == WAIT_TIMEOUT) {
        return 0;
    }
    if (wrc != WAIT_OBJECT_0) {
        errno = ECHILD;
        return -1;
    }

    DWORD exit_code = 0u;
    (void)GetExitCodeProcess(hProc, &exit_code);

    HANDLE hJob = NULL;
    int killed_sig = 0;
    AcquireSRWLockExclusive(&g_proc_lock);
    if (g_procs[slot_idx].in_use && g_procs[slot_idx].pid == target) {
        killed_sig = g_procs[slot_idx].killed_sig;
        hJob = g_procs[slot_idx].hJob;
        g_procs[slot_idx].in_use = false;
        g_procs[slot_idx].pid = 0u;
        g_procs[slot_idx].hProcess = NULL;
        g_procs[slot_idx].hJob = NULL;
    } else {
        hProc = NULL;
    }
    ReleaseSRWLockExclusive(&g_proc_lock);

    if (hProc) CloseHandle(hProc);
    if (hJob) CloseHandle(hJob);

    if (status) {
        if (killed_sig > 0) {
            *status = killed_sig & 0x7F;
        } else {
            *status = (int)((exit_code & 0xFFu) << 8);
        }
    }
    return pid;
}

int kill(pid_t pid, int sig) {
    if (pid == 0) {
        errno = EINVAL;
        return -1;
    }
    DWORD target = (pid < 0) ? (DWORD)(-pid) : (DWORD)pid;

    HANDLE hProc = NULL;
    HANDLE hJob = NULL;
    bool in_table = false;

    AcquireSRWLockExclusive(&g_proc_lock);
    for (int i = 0; i < FC_MAX_PROCS; ++i) {
        if (g_procs[i].in_use && g_procs[i].pid == target) {
            in_table = true;
            hProc = g_procs[i].hProcess;
            hJob = g_procs[i].hJob;
            if (sig != 0) {
                g_procs[i].killed_sig = sig;
            }
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_proc_lock);

    if (sig == 0) {
        if (in_table && hProc) {
            DWORD ec = 0;
            if (GetExitCodeProcess(hProc, &ec) && ec == STILL_ACTIVE) {
                return 0;
            }
            errno = ESRCH;
            return -1;
        }
        HANDLE ext = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, target);
        if (!ext) {
            errno = ESRCH;
            return -1;
        }
        DWORD ec = 0;
        BOOL alive = GetExitCodeProcess(ext, &ec) && (ec == STILL_ACTIVE);
        CloseHandle(ext);
        if (!alive) {
            errno = ESRCH;
            return -1;
        }
        return 0;
    }

    UINT exit_code = 128u + (UINT)(sig & 0x7F);
    if (in_table) {
        BOOL ok = FALSE;
        if (hJob) {
            ok = TerminateJobObject(hJob, exit_code);
        }
        if (!ok && hProc) {
            ok = TerminateProcess(hProc, exit_code);
        }
        if (!ok) {
            DWORD ec = 0;
            if (hProc && GetExitCodeProcess(hProc, &ec) && ec != STILL_ACTIVE) {
                errno = ESRCH;
                return -1;
            }
        }
        return 0;
    }

    HANDLE ext = OpenProcess(PROCESS_TERMINATE, FALSE, target);
    if (!ext) {
        errno = ESRCH;
        return -1;
    }
    BOOL ok = TerminateProcess(ext, exit_code);
    DWORD err = ok ? 0u : GetLastError();
    CloseHandle(ext);
    if (!ok) {
        errno = fc_winerr_to_errno(err);
        return -1;
    }
    return 0;
}

#else

/* Keep translation unit non-empty if compiled on non-Windows. */
typedef int fc_win32_compat_nonempty_tu;

#endif /* _WIN32 */
