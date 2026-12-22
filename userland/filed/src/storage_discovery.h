#pragma once
#include "filed/runtime.h"

struct storage_pci {
    uint32_t address, identity, class_revision;
};

int storage_identify(struct storage_pci *);
int storage_publish(filed_runtime_t *, const struct storage_pci *);
