#pragma once
#include "storage_session.h"
#include "../../musl/pachaos/include/pachaos/start.h"
#include "vfs.h"

int ph_volume_start(struct ph_storage_session *, struct ph_vfs *, struct ph_vfs *);
