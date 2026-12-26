#pragma once
#include "manager.h"

enum { LOCAL_INFO = 0x53000000, QUERY_PORT = 10, IMAGE_FD = 11 };
struct local_info {
    char name[CAP_NAME];
    size_t image_size;
    int files, terminal, network;
};

struct local_manager {
    struct capsule_service service;
    int control, query;
};

const struct local_info *local_info(void);
int local_prepare(void);
int local_start(struct local_manager *local, struct session *s, int files, int terminal);
void local_close(struct local_manager *local);
