#ifndef WIN7_LPR_SOCKET_H
#define WIN7_LPR_SOCKET_H

#include <stdbool.h>
#include <stdint.h>
#include <winsock2.h>

int64_t win7_socket_create(uint64_t family, uint64_t type, uint64_t protocol);
int win7_socket_export(uintptr_t socket, DWORD target, WSAPROTOCOL_INFOW *info);
int64_t win7_socket_import(const WSAPROTOCOL_INFOW *info);
int win7_socket_close(uintptr_t socket);
int64_t win7_socket_io(uintptr_t socket, void *buffer, uint64_t size, uint64_t flags,
                       bool write, bool nonblocking);
int64_t win7_socket_call(uint64_t nr, uintptr_t socket, uint64_t b, uint64_t c,
                         uint64_t d, uint64_t e, uint64_t f, bool nonblocking);
int16_t win7_socket_events(uintptr_t socket, int16_t events);

#endif
