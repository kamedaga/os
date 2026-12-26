#pragma once
#include "../sessiond/include/plan.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>

_Noreturn void fail(const char *text);
void copy_name(char *dst, const char *name);
void load_config(const char *path);
void finish_capsule(void);
void finish_lan(void);
void load_topology(const char *path);
void new_plan(unsigned operation);
void queue_plan(void);
int topology_up(const char *name, const char *file);
void network_option(const char *key, const char *value);
void network_rule(unsigned kind, const char *text);
void uplink_command(int argc, char **argv);
void wireguard_peer(const char *endpoint, const char *peer, const char *secret);
void uplink_address(const char *text);
uint32_t network_ipv4(const char *text);
uint16_t network_port(const char *text);
void network_command(int argc, char **argv);
void network_route(const char *destination, const char *gateway);
void network_interface(const char *name, const char *lan, const char *address,
                       const char *gateway);
struct cap_image *add_service(const char *name, const char *path);
void pack_program(void);
extern struct cap_plan *plan;
extern size_t used;
