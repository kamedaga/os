#pragma once
#include "../../../../sessiond/include/client.h"
#include <pacha/capsule.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#define CHECK(test) do { if (!(test)) { fprintf(stderr, "manager failed at %s:%d\n", __FILE__, __LINE__); exit(90); } } while (0)

struct shell { uint64_t id; int writer, port; };

static uint64_t now(void)
{
    struct pacha_time time;
    CHECK(!pacha_sys_time_read((struct pacha_value){PACHA_MONOTONIC}, &time));
    return time.ns;
}

static inline struct shell start(const char *profile)
{
    struct pacha_pair pipe;
    struct pacha_pair_create create = {{{-1, 0, PACHA_R_READ | PACHA_R_WAIT | PACHA_R_TRANSFER}, 512}, PACHA_R_WRITE};
    CHECK(!pacha_sys_io_pipe(create, &pipe));
    struct session_request req = {.operation = SESSION_CREATE};
    strcpy(req.profile, profile);
    struct session_response reply;
    CHECK(!session_call_with_input(5, pipe.first, 8, &req, now() + 2000000000, &reply));
    CHECK(!pacha_sys_fd_close(pipe.first));
    CHECK(!reply.status && reply.id);
    return (struct shell){reply.id, pipe.second, -1};
}

static void await(struct shell s, int expected)
{
    uint64_t end = now() + 18000000000;
    while (now() < end) {
        struct session_request req = {.operation = SESSION_QUERY, .id = s.id};
        struct session_response response;
        CHECK(!session_call(5, &req, end, &response));
        if (response.status == PACHA_CLOSED && expected == PACHA_CLOSED) return;
        CHECK(!response.status);
        if ((int)response.state == expected) return;
        pacha_sys_wait_sleep((struct pacha_value){now() + 10000000});
    }
    CHECK(0);
}
