#include <pacha/abi.h>
#pragma once

#include "netd_internal.h"
#include "upper.h"

#include <stdint.h>

struct pacha_service_wait_set;

enum netd_libuinet_state {
    NETD_LIBUINET_UNLINKED = 0,
    NETD_LIBUINET_READY = 1,
    NETD_LIBUINET_ERROR = 2,
};

int netd_libuinet_start(struct netd_runtime *runtime);
/* Admission closes before changing Wi-Fi networks. DHCP uses the separate
 * raw frame path; cached IPv4 sockets must not emit an old LAN's address. */
void netd_libuinet_ipv4_suspend(void);
int netd_libuinet_reconfigure(struct netd_runtime *runtime);
int netd_libuinet_receive_frame(const struct netd_upper_frame *frame);
void netd_libuinet_poll(void);
int netd_libuinet_collect_runtime_wait_sources(
    struct pacha_service_wait_set *wait_set);
enum netd_libuinet_state netd_libuinet_state(void);
uint64_t netd_libuinet_rx_frames(void);
uint64_t netd_libuinet_rx_drops(void);
int netd_libuinet_format_rx_stats(char *text, size_t capacity);

int netd_libuinet_socket_open(
    uint64_t domain,
    uint64_t type,
    uint64_t protocol,
    pacha_fd_t notify_fd,
    uint64_t *out_handle);
int netd_libuinet_socket_dup(uint64_t handle);
int netd_libuinet_socket_connect(uint64_t handle, uint32_t addr_be, uint16_t port_be, uint64_t flags);
int netd_libuinet_socket_bind(uint64_t handle, uint32_t addr_be,
    uint16_t port_be, int reuseaddr, uint32_t *out_addr_be,
    uint16_t *out_port_be);
int netd_libuinet_socket_listen(uint64_t handle, uint32_t backlog);
int netd_libuinet_socket_accept(uint64_t handle, pacha_fd_t notify_fd,
    uint64_t *out_handle, uint32_t *out_peer_addr_be,
    uint16_t *out_peer_port_be, uint32_t *out_local_addr_be,
    uint16_t *out_local_port_be);
int netd_libuinet_socket_send(uint64_t handle, const void *data, size_t len, uint64_t flags, uint32_t addr_be, uint16_t port_be, size_t *out_sent);
int netd_libuinet_socket_recv(uint64_t handle, void *data, size_t capacity,
    uint64_t flags, size_t *out_received, uint32_t *out_addr_be,
    uint16_t *out_port_be);
int netd_libuinet_socket_poll(uint64_t handle, uint32_t events, uint32_t *out_revents, int32_t *out_error);
int netd_libuinet_socket_close(uint64_t handle);
int netd_libuinet_socket_collect_wait_sources(struct pacha_service_wait_set *wait_set);
void netd_libuinet_socket_reap_hangups(
    const struct pacha_service_wait_set *wait_set);
int netd_filed_close_handle(uint64_t handle);

int netd_libuinet_perf_buffers(int large, char *reply, size_t capacity);

/* Event-loop snapshot: only the primary attached link and applied IPv4. */
struct netd_interface_snapshot {
    uint32_t mtu;
    uint8_t mac[6], carrier, admin_up, has_address;
    uint8_t address[4], netmask[4], broadcast[4], gateway[4];
};
int netd_libuinet_interface_snapshot(struct netd_interface_snapshot *out);
