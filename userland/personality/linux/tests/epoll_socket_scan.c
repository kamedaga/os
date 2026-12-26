/* native SDK の生成後、リポジトリ直下から実行する。
 * clang -I.artifacts/phase3-root/sdk/include -Imusl/pachaos/include \
 *   -ffunction-sections -Wl,--gc-sections -fsanitize=address,undefined \
 *   userland/personality/linux/tests/epoll_socket_scan.c -o /tmp/epoll_socket_scan
 */
#include "../src/epoll.c"
#include <assert.h>
#include <stdio.h>

static int calls, probes, peeks, samples;
static int state[16];

void unix_poll(const int32_t *ids, unsigned count, int16_t *ready)
{
    assert(count && count <= UNIX_POLL_MAX);
    ++calls;
    for (unsigned i = 0; i < count; ++i) {
        ++probes;
        ready[i] = state[ids[i]];
    }
}

int sample(struct description *d, int index, unsigned events)
{
    (void)d; (void)index; (void)events;
    ++samples;
    return 0;
}

int peek_ready(struct description *d, int index, unsigned events)
{
    (void)d; (void)index; (void)events;
    ++peeks;
    return 0;
}

int main(void)
{
    struct description desc[14] = {0};
    struct interest items[14] = {0};
    struct description queue = {.kind = QUEUE, .local = items};
    struct epoll_event out[14];
    for (int i = 0; i < 14; ++i) {
        desc[i].kind = i == 10 ? SIGNALS : LOCAL_SOCKET;
        desc[i].token = i + 1;
        items[i].source = &desc[i];
        items[i].event.events = EPOLLIN;
        items[i].event.data.fd = i;
        if (i != 13) items[i].next = &items[i + 1];
    }
    items[1].disabled = 1;
    /* 無効な登録は飛ばす。シグナルを境にソケットの並びが分かれる。 */
    state[2] = POLLIN;
    assert(epoll_readable(&queue) == 0 && calls == 3 && probes == 12 && peeks == 1);
    state[1] = POLLOUT;
    state[3] = POLLIN;
    state[9] = POLLIN;
    state[14] = POLLHUP;
    /* 1 件だけ取得しても、先読みした ET の状態を確定してはならない。 */
    items[2].event.events |= EPOLLONESHOT;
    items[8].event.events |= EPOLLET;
    assert(epoll_readable(&queue) == POLLIN && !items[2].disabled);
    assert(collect_local(&queue, out, 1) == 1 && out[0].data.fd == 2);
    assert(items[2].disabled && !items[8].active);
    assert(collect_local(&queue, out, 14) == 2 && samples == 1);
    assert(out[0].data.fd == 8 && out[1].data.fd == 13 && out[1].events == POLLHUP);
    state[14] = 0;
    assert(collect_local(&queue, out, 14) == 0);
    state[9] = 0;
    assert(collect_local(&queue, out, 14) == 0);
    state[9] = POLLIN;
    assert(collect_local(&queue, out, 14) == 1 && out[0].data.fd == 8);
    puts("epoll scan: bounds, readiness, masks, mixed sources, ONESHOT, ET, rotation PASS");
}
