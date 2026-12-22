#pragma once
#include "local.h"

enum { FILES, TERMINAL, CUSTOM, MAX_NODES = CUSTOM + CAP_SERVICES };

struct node {
    struct capsule_service service;
    int client;
    const unsigned char *elf;
    size_t size;
    const char *name;
};

struct deployment {
    struct local_manager local;
    int child_control;
    struct profile profile;
    struct cap_plan plan;
    struct node nodes[MAX_NODES];
    uint32_t dependencies[MAX_NODES], pending, ready;
    int files, terminal;
    unsigned char *payload;
};

int describe(struct cap_plan *p);
