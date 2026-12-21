#include "internal.h"

#include <stdlib.h>
#include <string.h>

typedef struct address_range {
    uint64_t begin, end;
    unsigned image;
} address_range_t;

typedef struct image_span {
    uint64_t begin, end, alignment;
} image_span_t;

static int compare_ranges(const void *a, const void *b)
{
    const address_range_t *left = a, *right = b;
    return (left->begin > right->begin) - (left->begin < right->begin);
}

static int collect_image(const lpr_exec_layout_image_t *image,
                         unsigned index,
                         uint64_t floor,
                         uint64_t ceiling,
                         address_range_t *ranges,
                         size_t *count,
                         image_span_t *span)
{
    if (!image->phdrs || !image->phnum || image->phent < LPR_EXEC_PHDR_BYTES ||
        (image->type != LPR_EXEC_ELF_TYPE_EXEC && image->type != LPR_EXEC_ELF_TYPE_DYN))
        return -8;
    *span = (image_span_t){UINT64_MAX, 0, LPR_IMAGE_PAGE_SIZE};
    for (uint16_t i = 0; i < image->phnum; ++i) {
        const unsigned char *ph = image->phdrs + (size_t)i * image->phent;
        if (lpr_exec_rd32(ph) != LPR_EXEC_PT_LOAD)
            continue;
        uint64_t begin, end;
        const int status = lpr_exec_load_range(ph, image->size, &begin, &end);
        if (status)
            return status;
        if (begin == end)
            continue;
        const uint64_t align = lpr_exec_rd64(ph + 48);
        if (align > 1 && ((align & (align - 1)) ||
                          ((lpr_exec_rd64(ph + 8) ^ lpr_exec_rd64(ph + 16)) & (align - 1))))
            return -8;
        if (align > span->alignment)
            span->alignment = align;
        if (begin < span->begin)
            span->begin = begin;
        if (end > span->end)
            span->end = end;
        if (image->type == LPR_EXEC_ELF_TYPE_EXEC) {
            if (begin < floor || end > ceiling)
                return -8;
            ranges[(*count)++] = (address_range_t){begin, end, index};
        }
    }
    return span->end > span->begin ? 0 : -8;
}

/* Sweep the occupied ranges in order, skipping directly to the end of
 * a collision. All segments of a position-independent image keep one bias. */
static int find_bias(image_span_t span,
                     const address_range_t *ranges,
                     size_t count,
                     uint64_t first,
                     uint64_t ceiling,
                     uint64_t *out)
{
    const uint64_t mask = span.alignment - 1;
    for (size_t i = 0; i <= count; ++i) {
        if (first > UINT64_MAX - mask)
            return -12;
        const uint64_t bias = (first + mask) & ~mask;
        if (span.end > ceiling || bias > ceiling - span.end)
            return -12;
        if (i == count || bias + span.end <= ranges[i].begin) {
            *out = bias;
            return 0;
        }
        if (bias + span.begin < ranges[i].end)
            first = ranges[i].end - span.begin;
    }
    return -12;
}

static int place_image(image_span_t span,
                       address_range_t *ranges,
                       size_t *count,
                       uint64_t floor,
                       uint64_t ceiling,
                       uint64_t preferred,
                       uint64_t *out)
{
    const uint64_t minimum = span.begin < floor ? floor - span.begin : 0;
    int status =
        find_bias(span, ranges, *count, preferred > minimum ? preferred : minimum, ceiling, out);
    if (status && preferred > minimum)
        status = find_bias(span, ranges, *count, minimum, ceiling, out);
    if (status)
        return status;

    const address_range_t placed = {.begin = *out + span.begin, .end = *out + span.end};
    size_t i = 0;
    while (i < *count && ranges[i].begin < placed.begin)
        ++i;
    memmove(ranges + i + 1, ranges + i, (*count - i) * sizeof(*ranges));
    ranges[i] = placed;
    ++*count;
    return 0;
}

int lpr_exec_choose_layout(const lpr_exec_layout_image_t *main,
                           const lpr_exec_layout_image_t *interp,
                           const lpr_exec_layout_image_t *lpr,
                           int isolated,
                           uint64_t stack_entropy,
                           lpr_exec_layout_t *out)
{
    if (!main || !lpr || !out || lpr->type != LPR_EXEC_ELF_TYPE_DYN)
        return -22;
    const uint64_t floor = isolated ? LPR_LOW_USER_MIN_VA : LPR_ISOLATION_LOW_RESERVE_VA;
    const uint64_t ceiling = isolated ? LPR_ISOLATION_GUEST_END : LPR_ISOLATION_USER_TOP_VA;
    /* Only fixed PT_LOADs use one range per header. Movable images use
     * one range each, including their internal gaps. */
    const size_t capacity = (size_t)main->phnum + (interp ? interp->phnum : 0) + 4u;
    address_range_t *ranges = malloc(capacity * sizeof(*ranges));
    if (!ranges)
        return -12;
    size_t count = 0;
    image_span_t main_span, interp_span, lpr_span;
    lpr_exec_layout_t layout = {0};
    int status = collect_image(main, 0, floor, ceiling, ranges, &count, &main_span);
    if (!status && interp)
        status = collect_image(interp, 1, floor, ceiling, ranges, &count, &interp_span);
    if (!status)
        status = collect_image(lpr, 2, floor, ceiling, ranges, &count, &lpr_span);
    if (status)
        goto done;

    qsort(ranges, count, sizeof(*ranges), compare_ranges);
    uint64_t fixed_end[2] = {0};
    for (size_t i = 0; i < count; ++i) {
        const address_range_t *range = &ranges[i];
        /* Rounded segments within one ELF can share a page. Separate
         * fixed images cannot share it. */
        if (range->begin < fixed_end[1u - range->image]) {
            status = -8;
            goto done;
        }
        if (range->end > fixed_end[range->image])
            fixed_end[range->image] = range->end;
    }

    if (isolated) {
        layout.lpr_bias = LPR_ISOLATION_WINDOW_BASE;
        if ((layout.lpr_bias & (lpr_span.alignment - 1)) ||
            lpr_span.end >= LPR_ISOLATION_WINDOW_SIZE)
            status = -8;
    } else {
        status = place_image(
            lpr_span, ranges, &count, floor, ceiling, LPR_IMAGE_RUNTIME_BASE_VA, &layout.lpr_bias);
    }
    if (!status && main->type == LPR_EXEC_ELF_TYPE_DYN)
        status = place_image(main_span,
                             ranges,
                             &count,
                             floor,
                             ceiling,
                             LPR_IMAGE_MAIN_DYN_BASE_VA,
                             &layout.main_bias);
    if (!status && interp && interp->type == LPR_EXEC_ELF_TYPE_DYN)
        status = place_image(interp_span,
                             ranges,
                             &count,
                             floor,
                             ceiling,
                             LPR_IMAGE_INTERP_DYN_BASE_VA,
                             &layout.interp_bias);
    if (!status) {
        const image_span_t stack = {0, LPR_EXEC_LINUX_STACK_SIZE, LPR_IMAGE_PAGE_SIZE};
        const uint64_t preferred = 0x0000040000000000ull + (stack_entropy & 0x000000fffffff000ull);
        status = place_image(stack, ranges, &count, floor, ceiling, preferred, &layout.stack_base);
    }
    if (!status)
        *out = layout;
done:
    free(ranges);
    return status;
}
