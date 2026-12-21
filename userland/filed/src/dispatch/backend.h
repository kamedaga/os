/* SPDX-License-Identifier: MIT */
#pragma once
#include "files.h"
#include "../../../kobox2_owner/volume.h"
#include <errno.h>

/* BootFSとデバイスのFDはrootから借りる。キューはサンドボックス停止後に解放する。 */
struct filed_storage_owner {
    struct ph_storage_session session;
    uint64_t last_lane;
};
