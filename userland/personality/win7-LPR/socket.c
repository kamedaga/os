#include <winsock2.h>
#include <ws2tcpip.h>
#include <limits.h>

#include <personality/linux_lpr.h>
#include "process.h"
#include "socket.h"

/* WinSock return values are translated here, before publishing a Linux fd. */
static int linux_error(int error)
{
    switch (error) {
    case WSAEINTR: return -4;
    case WSAEACCES: return -13;
    case WSAEFAULT: return -14;
    case WSAEINVAL: return -22;
    case WSAEMFILE: return -24;
    case WSAEWOULDBLOCK: return -11;
    case WSAEINPROGRESS: return -115;
    case WSAEALREADY: return -114;
    case WSAENOTSOCK: return -88;
    case WSAEDESTADDRREQ: return -89;
    case WSAEMSGSIZE: return -90;
    case WSAEPROTOTYPE: return -91;
    case WSAENOPROTOOPT: return -92;
    case WSAEPROTONOSUPPORT: return -93;
    case WSAEOPNOTSUPP: return -95;
    case WSAEAFNOSUPPORT: return -97;
    case WSAEADDRINUSE: return -98;
    case WSAEADDRNOTAVAIL: return -99;
    case WSAENETUNREACH: return -101;
    case WSAECONNABORTED: return -103;
    case WSAECONNRESET: return -104;
    case WSAENOBUFS: return -105;
    case WSAEISCONN: return -106;
    case WSAENOTCONN: return -107;
    case WSAESHUTDOWN: return -32;
    case WSAETIMEDOUT: return -110;
    case WSAECONNREFUSED: return -111;
    case WSAEHOSTUNREACH: return -113;
    default: return -5;
    }
}

enum {
    LINUX_MSG_PEEK = 2, LINUX_MSG_DONTWAIT = 0x40, LINUX_MSG_NOSIGNAL = 0x4000,
    LINUX_MSG_SUPPORTED = LINUX_MSG_PEEK | LINUX_MSG_DONTWAIT | LINUX_MSG_NOSIGNAL,
};

static int wait_socket(SOCKET socket, bool write)
{
    for (;;) {
        fd_set descriptors, errors;
        FD_ZERO(&descriptors);
        FD_ZERO(&errors);
        FD_SET(socket, &descriptors);
        FD_SET(socket, &errors);
        struct timeval timeout = {.tv_usec = 20000};
        int result = select(0, write ? NULL : &descriptors, write ? &descriptors : NULL,
                            &errors, &timeout);
        if (result == SOCKET_ERROR) return linux_error(WSAGetLastError());
        if (result) return 0;
        /* Unpin the socket in VFS before the dispatcher handles guest retirement. */
        if (win7_process_image_retired()) return -4;
    }
}

static int socket_startup(void)
{
    static SRWLOCK lock = SRWLOCK_INIT;
    static bool started;
    AcquireSRWLockExclusive(&lock);
    int status = 0;
    if (!started) {
        WSADATA version;
        int error = WSAStartup(MAKEWORD(2, 2), &version);
        if (error) status = linux_error(error);
        else started = true;
    }
    ReleaseSRWLockExclusive(&lock);
    return status;
}

int64_t win7_socket_create(uint64_t family, uint64_t type, uint64_t protocol)
{
    if (family != 2 && family != 10) return -97;
    if ((type & ~0x80800ull) != 1 || (protocol && protocol != IPPROTO_TCP)) return -93;
    int status = socket_startup();
    if (status) return status;
    SOCKET socket = WSASocketW(family == 2 ? AF_INET : AF_INET6, SOCK_STREAM, protocol,
                               NULL, 0, 0);
    if (socket == INVALID_SOCKET) return linux_error(WSAGetLastError());
    /* Per-call MSG_DONTWAIT must work without changing the shared Linux OFD. */
    u_long enabled = 1;
    if (ioctlsocket(socket, FIONBIO, &enabled) == SOCKET_ERROR) {
        int status = linux_error(WSAGetLastError());
        closesocket(socket);
        return status;
    }
    return (intptr_t)socket;
}

int win7_socket_export(uintptr_t socket, DWORD target, WSAPROTOCOL_INFOW *info)
{
    return WSADuplicateSocketW(socket, target, info) == 0 ? 0 : linux_error(WSAGetLastError());
}

int64_t win7_socket_import(const WSAPROTOCOL_INFOW *info)
{
    int status = socket_startup();
    if (status) return status;
    WSAPROTOCOL_INFOW native = *info;
    SOCKET socket = WSASocketW(FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO,
                               &native, 0, 0);
    return socket == INVALID_SOCKET ? linux_error(WSAGetLastError()) : (intptr_t)socket;
}

int win7_socket_close(uintptr_t socket)
{
    return closesocket(socket) == 0 ? 0 : linux_error(WSAGetLastError());
}

int64_t win7_socket_io(uintptr_t socket, void *buffer, uint64_t size, uint64_t flags,
                       bool write, bool nonblocking)
{
    if (flags & ~(uint64_t)LINUX_MSG_SUPPORTED) return -95;
    if (size && !buffer) return -14;
    if (!size) return 0;
    int length = size > INT_MAX ? INT_MAX : (int)size;
    for (;;) {
        int result = write ? send(socket, buffer, length, 0) :
                             recv(socket, buffer, length, flags & LINUX_MSG_PEEK ? MSG_PEEK : 0);
        if (result >= 0) return result;
        int error = WSAGetLastError();
        if (error != WSAEWOULDBLOCK || nonblocking || (flags & LINUX_MSG_DONTWAIT))
            return linux_error(error);
        int status = wait_socket(socket, write);
        if (status) return status;
    }
}

static int connect_socket(SOCKET socket, const uint8_t *address, uint64_t length, bool nonblocking)
{
    if (!address) return -14;
    if (length < 2) return -22;
    unsigned family = address[0] | address[1] << 8;
    unsigned size = family == 2 ? sizeof(struct sockaddr_in) :
                    family == 10 ? sizeof(struct sockaddr_in6) : 0;
    if (!size) return -97;
    if (length < size) return -22;
    struct sockaddr_storage native;
    for (unsigned i = 0; i < size; ++i) ((uint8_t *)&native)[i] = address[i];
    native.ss_family = family == 2 ? AF_INET : AF_INET6;
    if (!connect(socket, (const struct sockaddr *)&native, size)) return 0;
    int error = WSAGetLastError();
    if (error != WSAEWOULDBLOCK) return linux_error(error);
    if (nonblocking) return -115;
    int status = wait_socket(socket, true);
    if (status) return status;
    int optlen = sizeof(error);
    if (getsockopt(socket, SOL_SOCKET, SO_ERROR, (char *)&error, &optlen) != 0)
        return linux_error(WSAGetLastError());
    return error ? linux_error(error) : 0;
}

static int socket_name(SOCKET socket, bool peer, uint8_t *out, uint32_t *length)
{
    if (!out || !length) return -14;
    struct sockaddr_storage native;
    int size = sizeof(native);
    int status = peer ? getpeername(socket, (struct sockaddr *)&native, &size) :
                        getsockname(socket, (struct sockaddr *)&native, &size);
    if (status) return linux_error(WSAGetLastError());
    if (native.ss_family == AF_INET6) native.ss_family = 10;
    uint32_t copy = *length < (uint32_t)size ? *length : (uint32_t)size;
    for (uint32_t i = 0; i < copy; ++i) out[i] = ((const uint8_t *)&native)[i];
    *length = size;
    return 0;
}

static int socket_option(SOCKET socket, bool set, uint64_t level, uint64_t option,
                         void *value, uint64_t length)
{
    if (!value || (!set && !length)) return -14;
    int native_level, native_option;
    if (level == 1) {
        native_level = SOL_SOCKET;
        switch (option) {
        case 2: native_option = SO_REUSEADDR; break;
        case 3: native_option = SO_TYPE; break;
        case 4: native_option = SO_ERROR; break;
        case 7: native_option = SO_SNDBUF; break;
        case 8: native_option = SO_RCVBUF; break;
        case 9: native_option = SO_KEEPALIVE; break;
        default: return -92;
        }
    } else if (level == IPPROTO_TCP && option == 1) {
        native_level = IPPROTO_TCP;
        native_option = TCP_NODELAY;
    } else return -92;

    if (set) {
        if (length < sizeof(int)) return -22;
        return setsockopt(socket, native_level, native_option, value, sizeof(int)) == 0
            ? 0 : linux_error(WSAGetLastError());
    }
    uint32_t *out_length = (void *)(uintptr_t)length;
    int result = 0, size = sizeof(result);
    if (getsockopt(socket, native_level, native_option, (char *)&result, &size) != 0)
        return linux_error(WSAGetLastError());
    if (native_option == SO_ERROR && result) result = -linux_error(result);
    uint32_t copy = *out_length < sizeof(result) ? *out_length : sizeof(result);
    for (uint32_t i = 0; i < copy; ++i) ((uint8_t *)value)[i] = ((uint8_t *)&result)[i];
    *out_length = copy;
    return 0;
}

struct linux_message {
    uintptr_t name;
    uint32_t name_length;
    uint32_t padding;
    uintptr_t iov;
    uint64_t iov_count;
    uintptr_t control;
    uint64_t control_length;
    uint32_t flags;
};

struct linux_socket_iovec {
    uintptr_t base;
    uint64_t length;
};

_Static_assert(sizeof(struct linux_message) == 56, "Linux x86-64 msghdr");

static int64_t transfer_message(SOCKET socket, struct linux_message *message,
                                uint64_t flags, bool write, bool nonblocking)
{
    if (!message) return -14;
    if (message->iov_count > 64 || (flags & ~(uint64_t)LINUX_MSG_SUPPORTED)) return -95;
    if (message->iov_count && !message->iov) return -14;
    if (write && (message->name || message->control_length)) return -95;

    WSABUF buffers[64];
    const struct linux_socket_iovec *iov = (const void *)message->iov;
    DWORD count = 0;
    uint64_t available = INT_MAX;
    for (uint64_t i = 0; i < message->iov_count && available; ++i) {
        uint64_t length = iov[i].length < available ? iov[i].length : available;
        if (!length) continue;
        if (!iov[i].base) return -14;
        buffers[count++] = (WSABUF){(ULONG)length, (char *)iov[i].base};
        available -= length;
    }

    DWORD transferred = 0;
    while (count) {
        DWORD native_flags = flags & LINUX_MSG_PEEK ? MSG_PEEK : 0;
        int status = write ? WSASend(socket, buffers, count, &transferred, 0, NULL, NULL) :
                             WSARecv(socket, buffers, count, &transferred, &native_flags, NULL, NULL);
        if (status == 0) break;
        int error = WSAGetLastError();
        if (error != WSAEWOULDBLOCK || nonblocking || (flags & LINUX_MSG_DONTWAIT))
            return linux_error(error);
        status = wait_socket(socket, write);
        if (status) return status;
    }
    if (!write) {
        message->flags = 0;
        message->control_length = 0;
        message->name_length = 0;
    }
    return transferred;
}

int64_t win7_socket_call(uint64_t nr, uintptr_t socket, uint64_t b, uint64_t c,
                        uint64_t d, uint64_t e, uint64_t f, bool nonblocking)
{
    switch (nr) {
    case LPR_LINUX_SYS_SHUTDOWN:
        if (b > 2) return -22;
        return shutdown(socket, (int)b) == 0 ? 0 : linux_error(WSAGetLastError());
    case LPR_LINUX_SYS_CONNECT:
        return connect_socket(socket, (const uint8_t *)b, c, nonblocking);
    case LPR_LINUX_SYS_GETSOCKNAME:
    case LPR_LINUX_SYS_GETPEERNAME:
        return socket_name(socket, nr == LPR_LINUX_SYS_GETPEERNAME, (uint8_t *)b, (uint32_t *)c);
    case LPR_LINUX_SYS_SETSOCKOPT:
    case LPR_LINUX_SYS_GETSOCKOPT:
        return socket_option(socket, nr == LPR_LINUX_SYS_SETSOCKOPT, b, c, (void *)d, e);
    case LPR_LINUX_SYS_SENDMSG:
    case LPR_LINUX_SYS_RECVMSG:
        return transfer_message(socket, (struct linux_message *)b, c, nr == LPR_LINUX_SYS_SENDMSG,
                                nonblocking);
    case LPR_LINUX_SYS_SENDTO:
    case LPR_LINUX_SYS_RECVFROM:
        if (e || f) return -95;
        return win7_socket_io(socket, (void *)b, c, d, nr == LPR_LINUX_SYS_SENDTO, nonblocking);
    default:
        return -38;
    }
}

int16_t win7_socket_events(uintptr_t socket, int16_t events)
{
    fd_set readable, writable, exceptional;
    FD_ZERO(&readable);
    FD_ZERO(&writable);
    FD_ZERO(&exceptional);
    if (events & 1) FD_SET(socket, &readable);
    if (events & 4) FD_SET(socket, &writable);
    FD_SET(socket, &exceptional);
    struct timeval now = {0};
    int result = select(0, &readable, &writable, &exceptional, &now);
    if (result == SOCKET_ERROR) return 8;
    return (FD_ISSET(socket, &readable) ? 1 : 0) |
           (FD_ISSET(socket, &writable) ? 4 : 0) |
           (FD_ISSET(socket, &exceptional) ? 8 : 0);
}
