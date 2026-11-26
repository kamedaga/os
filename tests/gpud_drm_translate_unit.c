/* SPDX-License-Identifier: MIT */
/* Actual GPU encoder/decoder, with LPR's existing native request layout.
 * This checks frontend translation, not DRM execution or IPC authorization. */
#include "../userland/gpud/drm_translate.h"


static void write_u32(unsigned char *p, uint32_t v) {
    for(unsigned i=0;i<4;++i) p[i]=v>>(i*8);
}
static void write_u64(unsigned char *p, uint64_t v) {
    for(unsigned i=0;i<8;++i) p[i]=v>>(i*8);
}
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

static const struct gpud_drm_binding binding = {.generation = 7,
    .frontend_handle = 51, .session_id = 103};

static uint64_t read_u64(const unsigned char *bytes) {
    uint64_t value = 0;
    for (unsigned int i = 0; i < 8; ++i) value |= (uint64_t)bytes[i] << (8 * i);
    return value;
}

static kb2_gpu_command_t decode_queue(
    const struct gpud_drm_translation *translation, uint32_t queue_class) {
    kb2_gpu_command_t command;
    assert(translation->generation == binding.generation);
    assert(translation->frontend_handle == binding.frontend_handle);
    assert(translation->session_id == binding.session_id);
    assert(kb2_gpu_command_decode(translation->command, translation->command_size,
        binding.generation, KB2_GPU_PROFILE_VIRGL, queue_class,
        &translation->region, translation->region.region_id ? 1 : 0,
        &command) == KB2_PROTOCOL_OK);
    assert(command.session_id == binding.session_id && command.generation == binding.generation);
    assert(translation->queue_class == queue_class);
    assert(!command.flags && !command.deadline_ns);
    assert(!kb2_gpu_command_attachment_count(&command));
    return command;
}

static kb2_gpu_command_t decode(const struct gpud_drm_translation *translation) {
    return decode_queue(translation, KB2_GPU_QUEUE_EXECUTION);
}

static void expect_failure(gpud_drm_ioctl_request_t *request, int error) {
    struct gpud_drm_translation output;
    memset(&output, 0xa5, sizeof(output));
    struct gpud_drm_translation before = output;
    assert(gpud_drm_ioctl_encode(&output, &binding, request, 9) == error);
    assert(!memcmp(&output, &before, sizeof(output)));
}

static void scalar_commands(void) {
    gpud_drm_ioctl_request_t request = {.handle = 51, .request = 0xc010640c,
        .arg_size = 16, .data_size = 16};
    request.data[0] = 12;
    memset(request.data + 8, 0xab, 8); /* Caller output garbage is not an input. */
    struct gpud_drm_translation translation = {0};
    assert(!gpud_drm_ioctl_encode(&translation, &binding, &request, 0));
    kb2_gpu_command_t command = decode(&translation);
    assert(command.command_id == KB2_GPU_DRM_CORE_COMMAND_GET_CAP);
    size_t size;
    const unsigned char *data = kb2_gpu_command_inline_data(&command, &size);
    assert(size == 8 && read_u64(data) == 12 && !command.counts[1]);
    request.request = 0xc0286405;
    request.arg_size = request.data_size = 40;
    memset(request.data, 0xa5, 40);
    write_u32(request.data, 0);
    assert(!gpud_drm_ioctl_encode(&translation, &binding, &request, 0));
    command = decode(&translation);
    data = kb2_gpu_command_inline_data(&command, &size);
    assert(command.command_id == KB2_GPU_DRM_CORE_COMMAND_GET_CLIENT &&
        size == KB2_GPU_DRM_CORE_RECORD_CLIENT_REQUEST_SIZE &&
        !read_u64(data) && !command.counts[1]);
    request.request = 0x4010640d;
    request.arg_size = request.data_size = 16;
    memset(request.data, 0, 16);
    request.data[0] = 12;
    memset(request.data + 8, 0, 8);
    request.data[8] = 1;
    assert(!gpud_drm_ioctl_encode(&translation, &binding, &request, 0));
    command = decode(&translation);
    data = kb2_gpu_command_inline_data(&command, &size);
    assert(command.command_id == KB2_GPU_DRM_CORE_COMMAND_SET_CLIENT_CAP);
    assert(size == 16 && read_u64(data) == 12 && read_u64(data + 8) == 1);
    request.request = 0x40086409;
    request.arg_size = request.data_size = 8;
    request.data[0] = 5;
    assert(!gpud_drm_ioctl_encode(&translation, &binding, &request, 0));
    command = decode(&translation);
    data = kb2_gpu_command_inline_data(&command, &size);
    assert(command.command_id == KB2_GPU_DRM_CORE_COMMAND_GEM_CLOSE && size == 8 && read_u64(data) == 5);
    request.data[0] = 0;
    expect_failure(&request, -EINVAL);
    request.data[0] = 5;
    request.data[4] = 1;
    expect_failure(&request, -EINVAL);
}

static void version_command(void) {
    gpud_drm_ioctl_request_t request = {.handle = 51, .request = 0xc0406400,
        .arg_size = 64, .data_size = sizeof(gpud_drm_version_wire_t)};
    gpud_drm_version_wire_t version = {.name_capacity = UINT64_MAX, .date_capacity = 0, .desc_capacity = 3};
    memcpy(request.data, &version, sizeof(version));
    struct gpud_drm_translation translation = {0};
    assert(!gpud_drm_ioctl_encode(&translation, &binding, &request, 9));
    kb2_gpu_command_t command = decode(&translation);
    assert(command.command_id == KB2_GPU_DRM_CORE_COMMAND_VERSION);
    assert(command.counts[0] == 3 && command.counts[1] == 2);
    const unsigned int capacity[] = {GPUD_DRM_VERSION_NAME_BYTES, 0, 3};
    const unsigned int offset[] = {0, GPUD_DRM_VERSION_NAME_BYTES, GPUD_DRM_VERSION_NAME_BYTES + GPUD_DRM_VERSION_DATE_BYTES};
    size_t present = 0;
    for (size_t i = 0; i < 3; ++i) {
        kb2_gpu_span_t span;
        kb2_gpu_argument_t argument;
        assert(translation.version_capacity[i] == capacity[i]);
        if (!capacity[i]) continue;
        assert(kb2_gpu_command_span(&command, present, &span) == KB2_PROTOCOL_OK);
        assert(kb2_gpu_command_argument(&command, ++present, &argument) == KB2_PROTOCOL_OK);
        assert(span.span_id == i + 1 && span.region_id == 9 && span.offset == offset[i]);
        assert(span.length == capacity[i] && span.element_count == capacity[i]);
        assert(span.rights == KB2_GPU_SPAN_RIGHT_WRITE && span.flags == KB2_GPU_SPAN_FLAG_OUTPUT);
        assert(argument.value == span.span_id && argument.count == capacity[i]);
    }
    memset(request.data, 0xff, sizeof(request.data)); /* Output borrows no frontend storage. */
    (void)decode(&translation);
    assert(gpud_drm_ioctl_encode(&translation, &binding, &request, 0) == -EINVAL);
    memset(request.data, 0, sizeof(request.data));
    assert(!gpud_drm_ioctl_encode(&translation, &binding, &request, 0));
    command = decode(&translation);
    assert(command.counts[0] == 1 && !command.counts[1] && !translation.region.region_id);
}

static void amdgpu_render_profile(void) {
    const struct gpud_drm_binding render = {.generation = 7,
        .frontend_handle = 51, .session_id = 103,
        .profile_kind = KB2_GPU_PROFILE_AMDGPU};
    gpud_drm_ioctl_request_t request = {.handle = 51,
        .request = 0xc010640c, .arg_size = 16, .data_size = 16};
    struct gpud_drm_translation translation = {0};
    assert(!gpud_drm_ioctl_encode(&translation, &render, &request, 0));
    assert(translation.profile_kind == KB2_GPU_PROFILE_AMDGPU);
    kb2_gpu_command_t command;
    assert(kb2_gpu_command_decode(translation.command, translation.command_size,
        render.generation, KB2_GPU_PROFILE_AMDGPU, KB2_GPU_QUEUE_EXECUTION,
        NULL, 0, &command) == KB2_PROTOCOL_OK);
    assert(command.command_set_id == KB2_GPU_DRM_CORE_SET_ID &&
        command.command_id == KB2_GPU_DRM_CORE_COMMAND_GET_CAP);
    request.request = 0xc0286405;
    request.arg_size = request.data_size = 40;
    assert(!gpud_drm_ioctl_encode(&translation, &render, &request, 0));
    assert(translation.command_id == KB2_GPU_DRM_CORE_COMMAND_GET_CLIENT);
    request.request = 0xc0406400;
    request.arg_size = 64;
    request.data_size = sizeof(gpud_drm_version_wire_t);
    assert(!gpud_drm_ioctl_encode(&translation, &render, &request, 0));
    assert(kb2_gpu_command_decode(translation.command, translation.command_size,
        render.generation, KB2_GPU_PROFILE_AMDGPU, KB2_GPU_QUEUE_EXECUTION,
        NULL, 0, &command) == KB2_PROTOCOL_OK);
    assert(command.command_id == KB2_GPU_DRM_CORE_COMMAND_VERSION);
    request.request = GPUD_DRM_IOCTL_VIRTGPU_GETPARAM;
    request.arg_size = request.data_size = 16;
    assert(gpud_drm_ioctl_encode(&translation, &render, &request, 0) == -EOPNOTSUPP);
    request.request = GPUD_DRM_IOCTL_SET_MASTER;
    request.arg_size = request.data_size = 0;
    assert(!gpud_drm_ioctl_encode(&translation, &render, &request, 0));
    assert(translation.queue_class == KB2_GPU_QUEUE_DISPLAY &&
        translation.command_set_id == KB2_GPU_DRM_MODE_SET_ID &&
        translation.command_id == KB2_GPU_DRM_MODE_COMMAND_SET_MASTER);
    assert(kb2_gpu_command_decode(translation.command, translation.command_size,
        render.generation, KB2_GPU_PROFILE_AMDGPU, KB2_GPU_QUEUE_DISPLAY,
        NULL, 0, &command) == KB2_PROTOCOL_OK);
    request.request = GPUD_DRM_IOCTL_DROP_MASTER;
    assert(!gpud_drm_ioctl_encode(&translation, &render, &request, 0));
    assert(translation.queue_class == KB2_GPU_QUEUE_DISPLAY &&
        translation.command_id == KB2_GPU_DRM_MODE_COMMAND_DROP_MASTER);
    assert(kb2_gpu_command_decode(translation.command, translation.command_size,
        render.generation, KB2_GPU_PROFILE_AMDGPU, KB2_GPU_QUEUE_DISPLAY,
        NULL, 0, &command) == KB2_PROTOCOL_OK);
    request.request = GPUD_DRM_IOCTL_MODE_GETRESOURCES;
    gpud_drm_kms_resources_wire_t resources = {0};
    resources.value.count_crtcs = 1;
    request.arg_size = sizeof(resources.value);
    request.data_size = sizeof(gpud_drm_kms_resources_wire_t);
    memcpy(request.data, &resources, sizeof(resources));
    assert(!gpud_drm_ioctl_encode(&translation, &render, &request, 9));
    assert(translation.queue_class == KB2_GPU_QUEUE_DISPLAY &&
        translation.command_id == KB2_GPU_DRM_MODE_COMMAND_GET_RESOURCES);
    assert(kb2_gpu_command_decode(translation.command, translation.command_size,
        render.generation, KB2_GPU_PROFILE_AMDGPU, KB2_GPU_QUEUE_DISPLAY,
        &translation.region, 1, &command) == KB2_PROTOCOL_OK);
    memset(request.data, 0, sizeof(resources));
    assert(!gpud_drm_ioctl_encode(&translation, &render, &request, 9));
    assert(!translation.region.region_id);
    assert(kb2_gpu_command_decode(translation.command, translation.command_size,
        render.generation, KB2_GPU_PROFILE_AMDGPU, KB2_GPU_QUEUE_DISPLAY,
        NULL, 0, &command) == KB2_PROTOCOL_OK);
    request.request = GPUD_DRM_IOCTL_MODE_SETCRTC;
    assert(gpud_drm_ioctl_encode(&translation, &render, &request, 9) == -EINVAL);
}

static void amdgpu_atomic_multi_output(void) {
    const struct gpud_drm_binding render = {.generation = 7,
        .frontend_handle = 51, .session_id = 103,
        .profile_kind = KB2_GPU_PROFILE_AMDGPU};
    gpud_drm_ioctl_request_t request = {.handle = 51,
        .request = GPUD_DRM_IOCTL_MODE_ATOMIC, .arg_size = 56,
        .data_size = sizeof(gpud_drm_mode_atomic_wire_t)};
    gpud_drm_mode_atomic_wire_t wire = {.flags =
        GPUD_DRM_MODE_PAGE_FLIP_EVENT | GPUD_DRM_MODE_ATOMIC_NONBLOCK,
        .count_objs = 42, .total_props = 84,
        .user_data = UINT64_C(0x123456789abcdef0)};
    for (unsigned i = 0; i < wire.count_objs; ++i) {
        wire.objects[i] = 100 + i;
        wire.object_prop_counts[i] = i < 6 ? 8 : 1;
    }
    for (unsigned i = 0; i < wire.total_props; ++i) {
        wire.props[i] = 200 + i;
        wire.prop_values[i] = 300 + i;
    }
    memcpy(request.data, &wire, sizeof(wire));
    struct gpud_drm_translation translation = {0};
    assert(!gpud_drm_ioctl_encode(&translation, &render, &request, 9));
    kb2_gpu_command_t command;
    assert(kb2_gpu_command_decode(translation.command, translation.command_size,
        render.generation, KB2_GPU_PROFILE_AMDGPU, KB2_GPU_QUEUE_DISPLAY,
        &translation.region, 1, &command) == KB2_PROTOCOL_OK);
    size_t length = 0;
    const unsigned char *data = kb2_gpu_command_inline_data(&command, &length);
    assert(command.command_id == KB2_GPU_DRM_MODE_COMMAND_ATOMIC);
    assert(length == KB2_GPU_DRM_MODE_RECORD_ATOMIC_REQUEST_SIZE);
    assert(read_u64(data + KB2_GPU_DRM_MODE_RECORD_ATOMIC_REQUEST_EVENT_TOKEN_OFFSET) ==
        wire.user_data);
    assert(translation.staged_input_size == wire.count_objs *
        KB2_GPU_DRM_MODE_RECORD_ATOMIC_OBJECT_SIZE + wire.total_props *
        KB2_GPU_DRM_MODE_RECORD_ATOMIC_PROPERTY_SIZE);
    wire.flags = GPUD_DRM_MODE_ATOMIC_NONBLOCK;
    memcpy(request.data, &wire, sizeof(wire));
    assert(gpud_drm_ioctl_encode(&translation, &render, &request, 9) == -EINVAL);
}

static void amdgpu_va_libdrm_direction(void) {
    const struct gpud_drm_binding render = {.generation = 7,
        .frontend_handle = 51, .session_id = 103,
        .profile_kind = KB2_GPU_PROFILE_AMDGPU};
    gpud_drm_ioctl_request_t request = {.handle = 51,
        .request = GPUD_DRM_IOCTL_AMDGPU_GEM_VA,
        .arg_size = 64, .data_size = 64};
    write_u32(request.data, 1);
    write_u32(request.data + 8, 1);
    write_u32(request.data + 12, 14);
    write_u64(request.data + 16, 0x100000);
    write_u64(request.data + 32, 32768);
    struct gpud_drm_translation native = {0}, libdrm = {0};
    assert(!gpud_drm_ioctl_encode(&native, &render, &request, 0));
    request.request = GPUD_DRM_IOCTL_AMDGPU_GEM_VA_RDWR;
    assert(!gpud_drm_ioctl_encode(&libdrm, &render, &request, 0));
    assert(native.command_size == libdrm.command_size);
    assert(!memcmp(native.command, libdrm.command, native.command_size));
    request.data[40] = 1;
    assert(gpud_drm_ioctl_encode(&libdrm, &render, &request, 0) == -EINVAL);
    request.data[40] = 0;
    request.arg_size = 63;
    assert(gpud_drm_ioctl_encode(&libdrm, &render, &request, 0) == -EINVAL);
    request.arg_size = 64;
    request.request = UINT32_C(0x80406448);
    assert(gpud_drm_ioctl_encode(&libdrm, &render, &request, 0) == -EOPNOTSUPP);
}

static void amdgpu_job_translation(void) {
    const struct gpud_drm_binding render = {.generation = 7,
        .frontend_handle = 51, .session_id = 103,
        .profile_kind = KB2_GPU_PROFILE_AMDGPU};
    gpud_drm_ioctl_request_t request = {.handle = 51};
    struct gpud_drm_translation translation = {0};
    kb2_gpu_command_t command;
    gpud_drm_amdgpu_info_t info = {.return_size =
        KB2_GPU_DRM_AMDGPU_RECORD_INFO_DEVICE_SIZE,
        .query = KB2_GPU_DRM_AMDGPU_INFO_QUERY_DEVICE_INFO};

    request.request = GPUD_DRM_IOCTL_AMDGPU_INFO;
    request.arg_size = request.data_size = sizeof(info);
    request.aux_size = info.return_size;
    memcpy(request.data, &info, sizeof(info));
    assert(!gpud_drm_ioctl_encode(&translation, &render, &request, 9));
    assert(kb2_gpu_command_decode(translation.command,
        translation.command_size, render.generation,
        KB2_GPU_PROFILE_AMDGPU, KB2_GPU_QUEUE_EXECUTION,
        &translation.region, 1, &command) == KB2_PROTOCOL_OK);
    assert(command.command_id == KB2_GPU_DRM_AMDGPU_COMMAND_INFO);
    info.return_pointer = 1;
    memcpy(request.data, &info, sizeof(info));
    assert(gpud_drm_ioctl_encode(&translation, &render, &request, 9) == -EINVAL);

    info = (gpud_drm_amdgpu_info_t){
        .return_size = KB2_GPU_DRM_AMDGPU_RECORD_INFO_HW_IP_SIZE,
        .query = KB2_GPU_DRM_AMDGPU_INFO_QUERY_HW_IP_INFO,
        .selector = {2, 0, 0, 0}};
    request.aux_size = info.return_size;
    memcpy(request.data, &info, sizeof(info));
    assert(!gpud_drm_ioctl_encode(&translation, &render, &request, 9));

    info = (gpud_drm_amdgpu_info_t){.return_size=128,
        .query=KB2_GPU_DRM_AMDGPU_INFO_QUERY_READ_MMR_REGISTER,
        .selector={0x263e,32,UINT32_MAX,0}};
    request.aux_size=info.return_size;
    memcpy(request.data,&info,sizeof(info));
    assert(!gpud_drm_ioctl_encode(&translation,&render,&request,9));
    assert(!kb2_gpu_command_decode(translation.command, translation.command_size,
        render.generation, KB2_GPU_PROFILE_AMDGPU, KB2_GPU_QUEUE_EXECUTION,
        &translation.region,1,&command));
    kb2_gpu_span_t mmr_span;
    assert(!kb2_gpu_command_span(&command,0,&mmr_span));
    assert(mmr_span.element_count==32 && mmr_span.length==128);
    info.selector[1]=129;
    memcpy(request.data,&info,sizeof(info));
    assert(gpud_drm_ioctl_encode(&translation,&render,&request,9)==-EINVAL);
    info.selector[1]=32; info.selector[0]=UINT32_MAX;
    memcpy(request.data,&info,sizeof(info));
    assert(gpud_drm_ioctl_encode(&translation,&render,&request,9)==-EINVAL);

    request = (gpud_drm_ioctl_request_t){.handle = 51,
        .request = GPUD_DRM_IOCTL_AMDGPU_GEM_CREATE,
        .arg_size = 32, .data_size = 32};
    request.data[1] = 0x10; /* 4096 bytes in little endian. */
    request.data[16] = 2; /* GTT, not device-specific PCI selection. */
    assert(!gpud_drm_ioctl_encode(&translation, &render, &request, 0));
    assert(kb2_gpu_command_decode(translation.command,
        translation.command_size, render.generation,
        KB2_GPU_PROFILE_AMDGPU, KB2_GPU_QUEUE_EXECUTION,
        NULL, 0, &command) == KB2_PROTOCOL_OK);
    assert(command.command_id == KB2_GPU_DRM_AMDGPU_COMMAND_GEM_CREATE);

    gpud_drm_amdgpu_cs_wire_t cs = {.ctx_id = 1,
        .chunk_count = 2, .parts = {
            {KB2_GPU_DRM_AMDGPU_RECORD_CS_CHUNK_IB, 1, 0, 32},
            {KB2_GPU_DRM_AMDGPU_RECORD_CS_CHUNK_BO_HANDLE, 2, 32, 16}}};
    request = (gpud_drm_ioctl_request_t){.handle = 51,
        .request = GPUD_DRM_IOCTL_AMDGPU_CS,
        .arg_size = sizeof(gpud_drm_amdgpu_cs_t),
        .data_size = sizeof(cs),
        .aux_size = KB2_GPU_DRM_AMDGPU_RECORD_CS_CHUNK_IB_SIZE +
            2 * KB2_GPU_DRM_AMDGPU_RECORD_CS_CHUNK_BO_HANDLE_SIZE};
    memcpy(request.data, &cs, sizeof(cs));
    assert(!gpud_drm_ioctl_encode(&translation, &render, &request, 9));
    assert(kb2_gpu_command_decode(translation.command,
        translation.command_size, render.generation,
        KB2_GPU_PROFILE_AMDGPU, KB2_GPU_QUEUE_EXECUTION,
        &translation.region, 1, &command) == KB2_PROTOCOL_OK);
    assert(command.command_id == KB2_GPU_DRM_AMDGPU_COMMAND_CS &&
        command.counts[0] == 3 && command.counts[1] == 2);
    request.aux_size--;
    assert(gpud_drm_ioctl_encode(&translation, &render, &request, 9) == -EINVAL);
}

static void mesa_static_requests(void) {
    const struct gpud_drm_binding render = {.generation=7,.frontend_handle=51,
        .session_id=103,.profile_kind=KB2_GPU_PROFILE_AMDGPU};
    const uint32_t queries[]={14,20,25,33,34};
    const uint32_t sizes[]={8,24,96,192,40};
    struct gpud_drm_translation translation;
    kb2_gpu_command_t command;
    for(unsigned i=0;i<5;++i) {
        gpud_drm_ioctl_request_t request={.handle=51,.request=GPUD_DRM_IOCTL_AMDGPU_INFO,
            .arg_size=32,.data_size=32,.aux_size=sizes[i]};
        gpud_drm_amdgpu_info_t info={.query=queries[i],.return_size=sizes[i]};
        if(i==0) { info.selector[0]=4; info.selector[2]=2; }
        memcpy(request.data,&info,sizeof(info));
        assert(!gpud_drm_ioctl_encode(&translation,&render,&request,9));
        assert(!kb2_gpu_command_decode(translation.command,translation.command_size,
            render.generation,KB2_GPU_PROFILE_AMDGPU,KB2_GPU_QUEUE_EXECUTION,
            &translation.region,1,&command));
        kb2_gpu_span_t span;
        assert(!kb2_gpu_command_span(&command,0,&span));
        assert(span.length==sizes[i] && span.element_count==(i==4?10u:1u));
        info.selector[3]=1; memcpy(request.data,&info,sizeof(info));
        assert(gpud_drm_ioctl_encode(&translation,&render,&request,9)<0);
    }
    for(unsigned operation=3;operation<=4;++operation) {
        gpud_drm_ioctl_request_t request={.handle=51,.request=GPUD_DRM_IOCTL_AMDGPU_CTX,
            .arg_size=16,.data_size=16};
        write_u32(request.data,operation); write_u32(request.data+8,7);
        assert(!gpud_drm_ioctl_encode(&translation,&render,&request,0));
    }
    gpud_drm_ioctl_request_t metadata={.handle=51,.request=GPUD_DRM_IOCTL_AMDGPU_GEM_METADATA,
        .arg_size=288,.data_size=288};
    write_u32(metadata.data,7); write_u32(metadata.data+4,1);
    write_u32(metadata.data+24,256);
    memset(metadata.data+28,0x5a,256);
    assert(!gpud_drm_ioctl_encode(&translation,&render,&metadata,0));
    assert(!kb2_gpu_command_decode(translation.command,translation.command_size,
        render.generation,KB2_GPU_PROFILE_AMDGPU,KB2_GPU_QUEUE_EXECUTION,NULL,0,&command));
    size_t metadata_size;
    const unsigned char *md=kb2_gpu_command_inline_data(&command,&metadata_size);
    assert(metadata_size==288 && !md[28] && md[32]==0x5a && md[287]==0x5a);
    write_u32(metadata.data+24,257);
    assert(gpud_drm_ioctl_encode(&translation,&render,&metadata,0)==-EINVAL);
    gpud_drm_ioctl_request_t idle={.handle=51,.request=GPUD_DRM_IOCTL_AMDGPU_GEM_WAIT_IDLE,
        .arg_size=16,.data_size=16};
    write_u32(idle.data,7);
    assert(!gpud_drm_ioctl_encode(&translation,&render,&idle,0));
    write_u64(idle.data+8,UINT64_MAX);
    assert(!gpud_drm_ioctl_encode(&translation,&render,&idle,0));
}

static void malformed_requests(void) {
    gpud_drm_ioctl_request_t request = {.handle = 51, .request = 0xc010640c,
        .arg_size = 16, .data_size = 16};
    request.handle = 52; expect_failure(&request, -EACCES); request.handle = 51;
    request.request |= UINT64_C(1) << 32; expect_failure(&request, -EINVAL);
    request.request = 0x8010640c; expect_failure(&request, -EOPNOTSUPP); /* Wrong direction. */
    request.request = 0xc008640c; expect_failure(&request, -EOPNOTSUPP); /* Wrong ABI size. */
    request.request = 0xc010640c;
    request.arg_size = 15; expect_failure(&request, -EINVAL); request.arg_size = 16;
    request.data_size = 15; expect_failure(&request, -EINVAL); request.data_size = 16;
    request.reserved0 = 1; expect_failure(&request, -EINVAL); request.reserved0 = 0;
    request.aux_size = 4096; expect_failure(&request, -EOPNOTSUPP); request.aux_size = 0;
    request.fd_flags = GPUD_DRM_IOCTL_FD_INPUT_WAIT; expect_failure(&request, -EOPNOTSUPP);
}

static void virtgpu_input_commands(void) {
    gpud_drm_ioctl_request_t request = {
        .handle = 51, .request = GPUD_DRM_IOCTL_VIRTGPU_EXECBUFFER,
        .arg_size = sizeof(gpud_drm_virtgpu_execbuffer_t),
        .data_size = sizeof(gpud_drm_virtgpu_execbuffer_t), .aux_size = 12};
    gpud_drm_virtgpu_execbuffer_t exec = {
        .size = 4, .bo_handles = 8, .num_bo_handles = 1, .fence_fd = -1};
    memcpy(request.data, &exec, sizeof(exec));
    struct gpud_drm_translation translation = {0};
    assert(!gpud_drm_ioctl_encode(&translation, &binding, &request, 9));
    kb2_gpu_command_t command = decode(&translation);
    assert(command.command_set_id == KB2_GPU_DRM_VIRTGPU_SET_ID &&
        command.command_id == KB2_GPU_DRM_VIRTGPU_COMMAND_EXECBUFFER &&
        command.counts[0] == 3 && command.counts[1] == 2 &&
        translation.region.rights == KB2_GPU_SPAN_RIGHT_READ &&
        translation.region.length == request.aux_size);
    kb2_gpu_span_t span;
    assert(!kb2_gpu_command_span(&command, 0, &span) && !span.offset && span.length == 4);
    assert(!kb2_gpu_command_span(&command, 1, &span) && span.offset == 8 && span.length == 4);
    exec.fence_fd = 0;
    memcpy(request.data, &exec, sizeof(exec));
    expect_failure(&request, -EINVAL);

    gpud_drm_virtgpu_context_wire_t context = {
        .parameter_mask = GPUD_DRM_VIRTGPU_CONTEXT_HAS_CAPSET_ID, .capset_id = 1};
    request = (gpud_drm_ioctl_request_t) {
        .handle = 51, .request = GPUD_DRM_IOCTL_VIRTGPU_CONTEXT_INIT,
        .arg_size = sizeof(gpud_drm_virtgpu_context_init_t),
        .data_size = sizeof(context)};
    memcpy(request.data, &context, sizeof(context));
    assert(!gpud_drm_ioctl_encode(&translation, &binding, &request, 9));
    command = decode(&translation);
    assert(command.command_set_id == KB2_GPU_DRM_VIRTGPU_SET_ID &&
        command.command_id == KB2_GPU_DRM_VIRTGPU_COMMAND_CONTEXT_INIT &&
        command.counts[0] == 1 && !command.counts[1] &&
        !translation.region.region_id);
    context.parameter_mask = GPUD_DRM_VIRTGPU_CONTEXT_HAS_POLL_RINGS_MASK;
    context.poll_ring_mask = 1;
    memcpy(request.data, &context, sizeof(context));
    expect_failure(&request, -EINVAL);
}

static void dumb_buffer_commands(void) {
    gpud_drm_ioctl_request_t request = {
        .handle = 51,
        .request = GPUD_DRM_IOCTL_MODE_CREATE_DUMB,
        .arg_size = sizeof(gpud_drm_mode_create_dumb_t),
        .data_size = sizeof(gpud_drm_mode_create_dumb_t),
    };
    gpud_drm_mode_create_dumb_t create = {
        .height = 61,
        .width = 79,
        .bpp = 32,
        .handle = UINT32_MAX,
        .pitch = UINT32_MAX,
        .size = UINT64_MAX,
    };
    memcpy(request.data, &create, sizeof(create));
    struct gpud_drm_translation translation = {0};
    assert(!gpud_drm_ioctl_encode(&translation, &binding, &request, 0));
    kb2_gpu_command_t command = decode_queue(
        &translation, KB2_GPU_QUEUE_DISPLAY);
    size_t size;
    const unsigned char *data = kb2_gpu_command_inline_data(&command, &size);
    assert(command.command_set_id == KB2_GPU_DRM_MODE_SET_ID &&
        command.command_id == KB2_GPU_DRM_MODE_COMMAND_CREATE_DUMB &&
        size == KB2_GPU_DRM_MODE_RECORD_DUMB_CREATE_REQUEST_SIZE);
    assert(data[0] == 61 && data[4] == 79 && data[8] == 32 && !data[12]);

    create.height = 0;
    memcpy(request.data, &create, sizeof(create));
    expect_failure(&request, -EINVAL);
    create.height = 61;
    create.flags = 1;
    memcpy(request.data, &create, sizeof(create));
    expect_failure(&request, -EINVAL);

    gpud_drm_mode_map_dumb_t map = {
        .handle = 27,
        .offset = UINT64_MAX,
    };
    request.request = GPUD_DRM_IOCTL_MODE_MAP_DUMB;
    request.arg_size = request.data_size = sizeof(map);
    memcpy(request.data, &map, sizeof(map));
    assert(!gpud_drm_ioctl_encode(&translation, &binding, &request, 0));
    command = decode_queue(&translation, KB2_GPU_QUEUE_DISPLAY);
    data = kb2_gpu_command_inline_data(&command, &size);
    assert(command.command_set_id == KB2_GPU_DRM_MODE_SET_ID &&
        command.command_id == KB2_GPU_DRM_MODE_COMMAND_MAP_DUMB &&
        size == KB2_GPU_DRM_MODE_RECORD_MAP_REQUEST_SIZE);
    assert(data[0] == 27 && data[4] ==
        (KB2_GPU_SPAN_RIGHT_READ | KB2_GPU_SPAN_RIGHT_WRITE));
    assert(translation.mapping_handle == 27);
    map.pad = 1;
    memcpy(request.data, &map, sizeof(map));
    expect_failure(&request, -EINVAL);
}

static void legacy_framebuffer_commands(void) {
    gpud_drm_mode_fb_cmd_t framebuffer = {
        .width = 1280,
        .height = 720,
        .pitch = 5120,
        .bpp = 32,
        .depth = 24,
        .handle = 27,
    };
    gpud_drm_ioctl_request_t request = {
        .handle = binding.frontend_handle,
        .request = GPUD_DRM_IOCTL_MODE_ADDFB,
        .arg_size = sizeof(framebuffer),
        .data_size = sizeof(framebuffer),
    };
    memcpy(request.data, &framebuffer, sizeof(framebuffer));
    struct gpud_drm_translation translation = {0};
    assert(!gpud_drm_ioctl_encode(&translation, &binding, &request, 0));
    kb2_gpu_command_t command = decode_queue(
        &translation, KB2_GPU_QUEUE_DISPLAY);
    size_t size;
    const unsigned char *data = kb2_gpu_command_inline_data(&command, &size);
    assert(command.command_set_id == KB2_GPU_DRM_MODE_SET_ID &&
        command.command_id == KB2_GPU_DRM_MODE_COMMAND_ADD_FB &&
        size == KB2_GPU_DRM_MODE_RECORD_FB_LEGACY_CREATE_SIZE);
    assert(read_u64(data) == 1 && data[8] == 0 && data[9] == 5 &&
        data[12] == 0xd0 && data[13] == 2 &&
        data[16] == 0 && data[17] == 20 && data[20] == 32 &&
        data[24] == 24 && data[28] == 27 && !data[32]);

    framebuffer.fb_id = 1;
    memcpy(request.data, &framebuffer, sizeof(framebuffer));
    expect_failure(&request, -EINVAL);

    const uint32_t fb_id = 43;
    request.request = GPUD_DRM_IOCTL_MODE_RMFB;
    request.arg_size = request.data_size = sizeof(fb_id);
    memcpy(request.data, &fb_id, sizeof(fb_id));
    assert(!gpud_drm_ioctl_encode(&translation, &binding, &request, 0));
    command = decode_queue(&translation, KB2_GPU_QUEUE_DISPLAY);
    data = kb2_gpu_command_inline_data(&command, &size);
    assert(command.command_set_id == KB2_GPU_DRM_MODE_SET_ID &&
        command.command_id == KB2_GPU_DRM_MODE_COMMAND_REMOVE_FB &&
        size == KB2_GPU_DRM_MODE_RECORD_OBJECT_ID_REQUEST_SIZE &&
        read_u64(data) == 1 && data[8] == fb_id && !data[12]);

    memset(request.data, 0, sizeof(fb_id));
    expect_failure(&request, -EINVAL);

    uint32_t close_args[2] = {fb_id, 0};
    request.request = GPUD_DRM_IOCTL_MODE_CLOSEFB;
    request.arg_size = request.data_size = sizeof(close_args);
    memcpy(request.data, close_args, sizeof(close_args));
    assert(!gpud_drm_ioctl_encode(&translation, &binding, &request, 0));
    command = decode_queue(&translation, KB2_GPU_QUEUE_DISPLAY);
    data = kb2_gpu_command_inline_data(&command, &size);
    assert(command.command_id == KB2_GPU_DRM_MODE_COMMAND_CLOSE_FB &&
        size == KB2_GPU_DRM_MODE_RECORD_OBJECT_ID_REQUEST_SIZE &&
        read_u64(data) == 1 && data[8] == fb_id && !data[12]);
    request.arg_size = 4;
    expect_failure(&request, -EINVAL);
    request.arg_size = 8;
    request.data_size = 4;
    expect_failure(&request, -EINVAL);
    request.data_size = 8;
    close_args[1] = 1;
    memcpy(request.data, close_args, sizeof(close_args));
    expect_failure(&request, -EINVAL);
    close_args[0] = close_args[1] = 0;
    memcpy(request.data, close_args, sizeof(close_args));
    expect_failure(&request, -EINVAL);
}

static void get_crtc_command(void) {
    gpud_drm_kms_crtc_wire_t crtc = {
        .value = {.crtc_id = 12},
    };
    gpud_drm_ioctl_request_t request = {
        .handle = binding.frontend_handle,
        .request = GPUD_DRM_IOCTL_MODE_GETCRTC,
        .arg_size = sizeof(crtc.value),
        .data_size = sizeof(crtc),
    };
    memcpy(request.data, &crtc, sizeof(crtc));
    struct gpud_drm_translation translation = {0};
    assert(!gpud_drm_ioctl_encode(&translation, &binding, &request, 9));
    kb2_gpu_command_t command = decode_queue(
        &translation, KB2_GPU_QUEUE_DISPLAY);
    size_t size;
    const unsigned char *data = kb2_gpu_command_inline_data(&command, &size);
    kb2_gpu_span_t span;
    assert(command.command_set_id == KB2_GPU_DRM_MODE_SET_ID &&
        command.command_id == KB2_GPU_DRM_MODE_COMMAND_GET_CRTC &&
        size == KB2_GPU_DRM_MODE_RECORD_CRTC_GET_REQUEST_SIZE &&
        read_u64(data) == 1 && data[8] == 12 && !data[12] &&
        command.counts[0] == 2 && command.counts[1] == 1 &&
        !kb2_gpu_command_span(&command, 0, &span) &&
        span.region_id == 9 &&
        span.length == KB2_GPU_DRM_MODE_RECORD_MODE_INFO_SIZE &&
        span.rights == KB2_GPU_SPAN_RIGHT_WRITE);

    crtc.value.crtc_id = 0;
    memcpy(request.data, &crtc, sizeof(crtc));
    expect_failure(&request, -EINVAL);
}

static void dirty_fb_command(void) {
    gpud_drm_mode_fb_dirty_t dirty = {
        .fb_id = 43,
        .color = UINT32_C(0x12345678),
        .num_clips = 1,
    };
    gpud_drm_ioctl_request_t request = {
        .handle = binding.frontend_handle,
        .request = GPUD_DRM_IOCTL_MODE_DIRTYFB,
        .arg_size = sizeof(dirty),
        .data_size = sizeof(dirty),
        .aux_size = sizeof(gpud_drm_mode_rectangle_t),
    };
    memcpy(request.data, &dirty, sizeof(dirty));
    struct gpud_drm_translation translation = {0};
    assert(!gpud_drm_ioctl_encode(&translation, &binding, &request, 9));
    kb2_gpu_command_t command = decode_queue(
        &translation, KB2_GPU_QUEUE_DISPLAY);
    size_t size;
    const unsigned char *data = kb2_gpu_command_inline_data(&command, &size);
    kb2_gpu_span_t span;
    assert(command.command_set_id == KB2_GPU_DRM_MODE_SET_ID &&
        command.command_id == KB2_GPU_DRM_MODE_COMMAND_DIRTY_FB &&
        size == KB2_GPU_DRM_MODE_RECORD_DIRTY_FB_REQUEST_SIZE &&
        read_u64(data) == 1 && data[8] == 43 &&
        data[16] == 0x78 && data[17] == 0x56 &&
        data[18] == 0x34 && data[19] == 0x12 && data[20] == 1 &&
        command.counts[0] == 2 && command.counts[1] == 1 &&
        !kb2_gpu_command_span(&command, 0, &span) &&
        span.region_id == 9 && !span.offset &&
        span.length == sizeof(gpud_drm_mode_rectangle_t) &&
        span.rights == KB2_GPU_SPAN_RIGHT_READ &&
        span.record_schema_id == KB2_GPU_DRM_MODE_RECORD_RECTANGLE);

    dirty = (gpud_drm_mode_fb_dirty_t){0};
    request.aux_size = 0;
    memcpy(request.data, &dirty, sizeof(dirty));
    assert(!gpud_drm_ioctl_encode(&translation, &binding, &request, 0));
    command = decode_queue(&translation, KB2_GPU_QUEUE_DISPLAY);
    data = kb2_gpu_command_inline_data(&command, &size);
    assert(command.command_set_id == KB2_GPU_DRM_MODE_SET_ID &&
        command.command_id == KB2_GPU_DRM_MODE_COMMAND_DIRTY_FB &&
        size == KB2_GPU_DRM_MODE_RECORD_DIRTY_FB_REQUEST_SIZE &&
        !data[KB2_GPU_DRM_MODE_RECORD_DIRTY_FB_REQUEST_FB_ID_OFFSET] &&
        !data[KB2_GPU_DRM_MODE_RECORD_DIRTY_FB_REQUEST_FB_ID_OFFSET + 1] &&
        !data[KB2_GPU_DRM_MODE_RECORD_DIRTY_FB_REQUEST_FB_ID_OFFSET + 2] &&
        !data[KB2_GPU_DRM_MODE_RECORD_DIRTY_FB_REQUEST_FB_ID_OFFSET + 3] &&
        command.counts[0] == 1 && !command.counts[1]);

    dirty.clips_ptr = 1;
    memcpy(request.data, &dirty, sizeof(dirty));
    expect_failure(&request, -EINVAL);
}

static void magic_commands(void) {
    gpud_drm_ioctl_request_t request = {.handle = binding.frontend_handle,
        .request = GPUD_DRM_IOCTL_GET_MAGIC, .arg_size = 4, .data_size = 4};
    struct gpud_drm_translation translation;
    assert(!gpud_drm_ioctl_encode(&translation, &binding, &request, 0));
    kb2_gpu_command_t command = decode_queue(&translation, KB2_GPU_QUEUE_DISPLAY);
    assert(command.command_set_id == KB2_GPU_DRM_MODE_SET_ID &&
        command.command_id == KB2_GPU_DRM_MODE_COMMAND_GET_MAGIC);
    size_t size;
    (void)kb2_gpu_command_inline_data(&command, &size);
    assert(size == 0);
    request.request = GPUD_DRM_IOCTL_AUTH_MAGIC;
    request.data[0] = 0x34;
    request.data[1] = 0x12;
    assert(!gpud_drm_ioctl_encode(&translation, &binding, &request, 0));
    command = decode_queue(&translation, KB2_GPU_QUEUE_DISPLAY);
    const unsigned char *data = kb2_gpu_command_inline_data(&command, &size);
    assert(command.command_id == KB2_GPU_DRM_MODE_COMMAND_AUTH_MAGIC &&
        size == 4 && data[0] == 0x34 && data[1] == 0x12);
    request.arg_size = 8;
    expect_failure(&request, -EINVAL);
}

static void inline_ioctl_bounds(void) {
    gpud_drm_ioctl_request_t request = {.handle = binding.frontend_handle,
        .request = GPUD_DRM_IOCTL_VIRTGPU_WAIT, .arg_size = 8, .data_size = 8};
    request.data[0] = 1;
    assert(gpud_drm_ioctl_can_inline(&request));
    struct gpud_drm_translation translation;
    assert(!gpud_drm_ioctl_encode(&translation, &binding, &request, 0));
    kb2_gpu_command_t command;
    assert(kb2_gpu_command_decode(translation.command, translation.command_size,
        binding.generation, KB2_GPU_PROFILE_VIRGL, KB2_GPU_QUEUE_EXECUTION,
        NULL, 0, &command) == KB2_PROTOCOL_OK);
    assert(command.command_id == KB2_GPU_DRM_VIRTGPU_COMMAND_WAIT &&
        command.deadline_ns == UINT64_MAX);
    request.data[4] = GPUD_DRM_VIRTGPU_WAIT_NOWAIT;
    assert(gpud_drm_ioctl_can_inline(&request));
    assert(!gpud_drm_ioctl_encode(&translation, &binding, &request, 0));
    assert(kb2_gpu_command_decode(translation.command, translation.command_size,
        binding.generation, KB2_GPU_PROFILE_VIRGL, KB2_GPU_QUEUE_EXECUTION,
        NULL, 0, &command) == KB2_PROTOCOL_OK);
    assert(command.deadline_ns == 1);
    /* Inline eligibility does not replace DRM validation. */
    request.data[4] = 2;
    assert(gpud_drm_ioctl_can_inline(&request));
    expect_failure(&request, -EINVAL);
    request.data[4] = 0;
    request.aux_size = 4096;
    assert(!gpud_drm_ioctl_can_inline(&request));
    request.aux_size = 0;
    request.fd_flags = GPUD_DRM_IOCTL_FD_INPUT_WAIT;
    assert(!gpud_drm_ioctl_can_inline(&request));
    request.fd_flags = 0;
    request.reserved0 = 1;
    assert(!gpud_drm_ioctl_can_inline(&request));
    request.reserved0 = 0;
    request.data_size = 9;
    assert(!gpud_drm_ioctl_can_inline(&request));
    request.data_size = 8;
    request.arg_size = 9;
    assert(!gpud_drm_ioctl_can_inline(&request));
    request.arg_size = 8;
    request.request |= UINT64_C(1) << 32;
    assert(!gpud_drm_ioctl_can_inline(&request));
    request.request = GPUD_DRM_IOCTL_VIRTGPU_GETPARAM;
    request.arg_size = request.data_size = 16;
    assert(!gpud_drm_ioctl_can_inline(&request));
    request.request = GPUD_DRM_IOCTL_GET_MAGIC;
    request.arg_size = request.data_size = 4;
    assert(gpud_drm_ioctl_can_inline(&request));
    request.request = GPUD_DRM_IOCTL_SET_MASTER;
    request.arg_size = request.data_size = 0;
    assert(gpud_drm_ioctl_can_inline(&request));
}

static void common_syncobj_profiles(void) {
    const uint32_t profiles[] = {KB2_GPU_PROFILE_VIRGL, KB2_GPU_PROFILE_I915, KB2_GPU_PROFILE_AMDGPU};
    const uint32_t requests[] = {0xc02864c3, 0xc01064c4, 0xc01064c5};
    for (unsigned int p = 0; p < 3; ++p) for (unsigned int i = 0; i < 3; ++i) {
        struct gpud_drm_binding sync_binding = binding;
        sync_binding.profile_kind = profiles[p];
        gpud_drm_ioctl_request_t request = {.handle = binding.frontend_handle,
            .request = requests[i], .arg_size = i ? 16 : 40,
            .data_size = i ? 16 : 40, .aux_size = 4};
        write_u32(request.data + (i ? 8 : 16), 1);
        if (!i) write_u64(request.data + 8, UINT64_MAX);
        struct gpud_drm_translation translation;
        assert(!gpud_drm_ioctl_encode(&translation, &sync_binding, &request, 9));
        kb2_gpu_command_t command;
        assert(kb2_gpu_command_decode(translation.command, translation.command_size,
            binding.generation, profiles[p], KB2_GPU_QUEUE_EXECUTION,
            &translation.region, 1, &command) == KB2_PROTOCOL_OK);
        assert(command.command_set_id == KB2_GPU_DRM_CORE_SET_ID);
        assert(command.deadline_ns == (i ? 0 : UINT64_MAX));
        assert(translation.region.length == 4);
        --request.aux_size;
        assert(gpud_drm_ioctl_encode(&translation, &sync_binding, &request, 9) == -EINVAL);
    }
}

static void display_timing_commands(void) {
    const uint32_t profiles[] = {KB2_GPU_PROFILE_VIRGL, KB2_GPU_PROFILE_I915, KB2_GPU_PROFILE_AMDGPU};
    for (unsigned int i = 0; i < 3; ++i) {
        struct gpud_drm_binding timing_binding = binding;
        timing_binding.profile_kind = profiles[i];
        gpud_drm_ioctl_request_t request = {.handle = binding.frontend_handle,
            .request = GPUD_DRM_IOCTL_CRTC_GET_SEQUENCE,
            .arg_size = sizeof(gpud_drm_crtc_get_sequence_t),
            .data_size = sizeof(gpud_drm_crtc_get_sequence_t)};
        write_u32(request.data, 86);
        struct gpud_drm_translation translation;
        assert(!gpud_drm_ioctl_encode(&translation, &timing_binding, &request, 0));
        kb2_gpu_command_t command;
        assert(kb2_gpu_command_decode(translation.command, translation.command_size,
            binding.generation, profiles[i], KB2_GPU_QUEUE_DISPLAY,
            NULL, 0, &command) == KB2_PROTOCOL_OK);
        assert(command.command_id == KB2_GPU_DRM_MODE_COMMAND_CRTC_GET_SEQUENCE);
        request.request = GPUD_DRM_IOCTL_WAIT_VBLANK;
        memset(request.data, 0, sizeof(gpud_drm_wait_vblank_t));
        request.arg_size = request.data_size = sizeof(gpud_drm_wait_vblank_t);
        write_u32(request.data, 1); /* Relative zero reads the current counter. */
        assert(!gpud_drm_ioctl_encode(&translation, &timing_binding, &request, 0));
        assert(kb2_gpu_command_decode(translation.command, translation.command_size,
            binding.generation, profiles[i], KB2_GPU_QUEUE_DISPLAY,
            NULL, 0, &command) == KB2_PROTOCOL_OK);
        assert(command.command_id == KB2_GPU_DRM_MODE_COMMAND_WAIT_VBLANK &&
            command.deadline_ns == UINT64_MAX);
    }
}

static void i915_private_requests_are_not_other_drivers(void) {
    struct gpud_drm_binding intel = binding;
    intel.profile_kind = KB2_GPU_PROFILE_I915;
    const uint32_t private_requests[] = {
        GPUD_DRM_IOCTL_VIRTGPU_GETPARAM, GPUD_DRM_IOCTL_AMDGPU_INFO,
        0x40406469u, /* I915_GEM_EXECBUFFER2 must never become virtio exec. */
    };
    for (size_t i = 0; i < sizeof(private_requests)/sizeof(private_requests[0]); ++i) {
        gpud_drm_ioctl_request_t request = {.handle = binding.frontend_handle,
            .request = private_requests[i], .arg_size = 16, .data_size = 16};
        struct gpud_drm_translation translation;
        memset(&translation, 0xa5, sizeof(translation));
        const struct gpud_drm_translation before = translation;
        const int result=gpud_drm_ioctl_encode(&translation, &intel, &request, 0);
        assert(result == (private_requests[i]==GPUD_DRM_IOCTL_I915_GEM_MMAP_OFFSET ||
             private_requests[i]==GPUD_DRM_IOCTL_I915_EXECBUFFER ||
             private_requests[i]==GPUD_DRM_IOCTL_I915_EXECBUFFER_WR ? -EINVAL : -EOPNOTSUPP));
        assert(!memcmp(&translation, &before, sizeof(before)));
    }
    gpud_drm_i915_getparam_wire_t wire = {.parameter = 4};
    gpud_drm_ioctl_request_t request = {.handle = intel.frontend_handle,
        .request = GPUD_DRM_IOCTL_I915_GETPARAM,
        .arg_size = sizeof(gpud_drm_i915_getparam_t), .data_size = sizeof(wire)};
    memcpy(request.data, &wire, sizeof(wire));
    struct gpud_drm_translation translation;
    assert(!gpud_drm_ioctl_encode(&translation, &intel, &request, 0));
    assert(translation.command_set_id == KB2_GPU_DRM_I915_SET_ID &&
        translation.command_id == KB2_GPU_DRM_I915_COMMAND_GETPARAM &&
        translation.generation == intel.generation &&
        translation.frontend_handle == intel.frontend_handle &&
        translation.session_id == intel.session_id);
    request.data_size = sizeof(gpud_drm_i915_getparam_t);
    assert(gpud_drm_ioctl_encode(&translation, &intel, &request, 0) == -EINVAL);
    request.data_size = sizeof(wire);
    request.data[4] = 1;
    assert(gpud_drm_ioctl_encode(&translation, &intel, &request, 0) == -EINVAL);
}

int main(void) {
    i915_private_requests_are_not_other_drivers();
    common_syncobj_profiles();
    display_timing_commands();
    inline_ioctl_bounds();
    magic_commands();
    scalar_commands();
    version_command();
    amdgpu_render_profile();
    amdgpu_atomic_multi_output();
    amdgpu_job_translation();
    amdgpu_va_libdrm_direction();
    mesa_static_requests();
    malformed_requests();
    virtgpu_input_commands();
    dumb_buffer_commands();
    legacy_framebuffer_commands();
    get_crtc_command();
    dirty_fb_command();
    puts("gpud LPR DRM request translation: PASS canonical GPU commands (not service execution)");
    return 0;
}
