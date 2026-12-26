#pragma once

#include "../../kobox2_adapter/net_socket_wire.h"
#include "../../kobox2_owner/storage_session.h"

enum { NET_LISTENER = 7 };

int driver_open(void);
int driver_close(void);

extern struct kobox_net_call *backend;
extern int driver_events;

int driver_request(void);
int driver_command(int operation, int socket, int space);

int lease_open(void);
int lease_update(void);
int lease_owns(int socket);
uint64_t lease_deadline(void);
uint32_t lease_dns(void);
int lease_interface(uint32_t *address, uint32_t *mask);
void lease_close(void);
int network_serve(void);
