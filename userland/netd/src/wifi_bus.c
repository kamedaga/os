/* SPDX-License-Identifier: MIT */
#define _GNU_SOURCE
#include "wifi_bus.h"
#include "wifi_files.h"
#include "kobox2_nic.h"
#include "boot/wifi_control.h"
#include <filed_client/client.h>
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <stdio.h>

/* FileD owns the two nonblocking pipes. Only netd can reach the NIC's
 * management channel. The root-owned relay lives in NETD_WIFI_DIRECTORY. */
static struct {
    uint64_t reader, writer, generation, delay;
    size_t input_size, output_size, output_offset;
    unsigned char request[4096], reply[KOBOX_WIFI_CONTROL_BYTES];
    int running, saw_writer;
} bus;
#define PREFIX (sizeof(KOBOX_WIFI_BUS_EXCHANGE) - 1)

static void report_transport(pacha_fd_t ep, uint64_t generation, const char *stage, int error)
{
    static uint64_t previous_generation;
    static const char *previous_stage;
    static int previous_error;
    if (stage == previous_stage && error == previous_error && generation == previous_generation)
        return;
    char line[96];
    int length = snprintf(line, sizeof(line), "stage=%s\nstatus=%d\n", stage, error);
    if (length > 0 && (size_t)length < sizeof(line) &&
        !netd_wifi_file_write(ep, "bus-status", line, (size_t)length)) {
        previous_stage = stage;
        previous_error = error;
        previous_generation = generation;
    }
}

static int pipe_call(pacha_fd_t ep, kb2_fs_request_t request, const char *path,
    const void *input, void *output, size_t size, kb2_fs_response_t *response)
{
    int error = filedfs_call(ep, &request, path, NULL, input, input ? size : 0,
        output, output ? size : 0, response, NULL, 0, NULL, NULL);
    return error ? error : response->result < 0 ? (int)response->result : 0;
}

static int open_pipe(pacha_fd_t ep, const char *path, int flags, uint64_t *handle)
{
    kb2_fs_response_t response;
    kb2_fs_request_t request = {.opcode = KB2_FILESYSTEM_OP_OPENAT2,
        .flags = flags | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW, .resolve = 4};
    int error = pipe_call(ep, request, path, NULL, NULL, 0, &response);
    if (!error) *handle = response.handle;
    return error;
}

static void close_pipes(pacha_fd_t ep)
{
    kb2_fs_response_t response;
    uint64_t handles[] = {bus.reader, bus.writer};
    for (unsigned i = 0; i < 2; ++i) {
        if (handles[i]) {
            kb2_fs_request_t request = {.opcode = KB2_FILESYSTEM_OP_CLOSE, .handle = handles[i]};
            pipe_call(ep, request, NULL, NULL, NULL, 0, &response);
        }
    }
    if (bus.running && bus.generation == netd_kobox2_wifi_generation()) {
        unsigned char reply;
        size_t received;
        netd_kobox2_wifi_command(KOBOX_WIFI_BUS_RESET, sizeof(KOBOX_WIFI_BUS_RESET)-1,
            &reply, sizeof(reply), &received);
    }
    memset(&bus, 0, sizeof(bus));
}

static int pump(pacha_fd_t ep, int *activity)
{
    kb2_fs_response_t response;
    if (bus.output_size) {
        size_t pending = bus.output_size - bus.output_offset;
        if (pending > 4096) pending = 4096;
        kb2_fs_request_t request = {.opcode = KB2_FILESYSTEM_OP_WRITE,
            .handle = bus.writer, .length = pending};
        int error = pipe_call(ep, request, NULL, bus.reply + bus.output_offset, NULL,
            pending, &response);
        if (error == -EAGAIN) return 0;
        if (error) return error;
        if (response.result <= 0 || (size_t)response.result > pending) return -EIO;
        bus.output_offset += response.result;
        *activity = 1;
        if (bus.output_offset < bus.output_size) return 0;
        bus.output_offset = bus.output_size = 0;
    }
    if (!bus.input_size) {
        size_t capacity = sizeof(bus.request) - PREFIX;
        kb2_fs_request_t request = {.opcode = KB2_FILESYSTEM_OP_READ,
            .handle = bus.reader, .length = capacity};
        int error = pipe_call(ep, request, NULL, NULL, bus.request + PREFIX, capacity, &response);
        if (error && error != -EAGAIN) return error;
        if (error == -EAGAIN) bus.saw_writer = 1;
        if (!error) {
            if (response.data_length > capacity || response.result != response.data_length)
                return -EPROTO;
            if (!response.result && bus.saw_writer) return -EPIPE;
            if (response.result) bus.saw_writer = 1;
            bus.input_size = response.data_length;
        }
    }
    memcpy(bus.request, KOBOX_WIFI_BUS_EXCHANGE, PREFIX);
    size_t received;
    int error = netd_kobox2_wifi_command(bus.request, PREFIX + bus.input_size,
        bus.reply, sizeof(bus.reply), &received);
    if (error == -EAGAIN) return 0;
    if (error) return error;
    uint32_t consumed;
    if (received < sizeof(consumed)) return -EPROTO;
    memcpy(&consumed, bus.reply, sizeof(consumed));
    if (consumed > bus.input_size) return -EPROTO;
    if (consumed) {
        bus.input_size -= consumed;
        memmove(bus.request + PREFIX, bus.request + PREFIX + consumed, bus.input_size);
    }
    bus.running = 1;
    if (received > sizeof(consumed)) {
        bus.output_offset = sizeof(consumed);
        bus.output_size = received;
    }
    *activity |= consumed || bus.output_size;
    return 0;
}

void netd_wifi_bus_tick(pacha_fd_t ep, uint64_t ticks)
{
    uint64_t generation = netd_kobox2_wifi_generation();
    if (bus.generation && generation != bus.generation) close_pipes(ep);
    if (!generation) return;
    if (bus.delay > ticks) { bus.delay -= ticks; return; }
    bus.generation = generation;
    int error = 0;
    const char *stage = "open-to-guest";
    if (!bus.reader) error = open_pipe(ep, NETD_WIFI_DIRECTORY "/to-guest", O_RDONLY, &bus.reader);
    if (!error && !bus.writer) {
        stage = "open-from-guest";
        error = open_pipe(ep, NETD_WIFI_DIRECTORY "/from-guest", O_WRONLY, &bus.writer);
    }
    if (!error) stage = "exchange";
    int activity = 0;
    for (unsigned i = 0; !error && i < 4; ++i) {
        int moved = 0;
        error = pump(ep, &moved);
        if (!moved) break;
        activity = 1;
    }
    if (!error) stage = bus.running ? "connected" : "waiting-for-supplicant";
    report_transport(ep, generation, stage, error);
    if (error) close_pipes(ep);
    bus.delay = error ? 100 : activity ? 1 : 5;
}
