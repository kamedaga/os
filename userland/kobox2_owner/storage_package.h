/* SPDX-License-Identifier: MIT */
#ifndef PACHA_STORAGE_PACKAGE_H
#define PACHA_STORAGE_PACKAGE_H
#include "bootfs.h"
#include "../kobox2_adapter/bootstrap.h"
#include <kobox2/closure_manifest.h>

/* ELFとマニフェストはBootFSから借用する。転送用Memoryはこの構造体が所有し、
 * 装置FDは起動元が保持する。失敗時にもcloseを呼んでからBootFSを閉じる。 */
struct ph_storage_package {
    const unsigned char *sandbox, *manifest;
    const unsigned char *firmware;
    size_t sandbox_size, manifest_size, artifact_count;
    kb2_closure_manifest_t decoded;
    struct ph_package_identity identity;
    struct ph_bootstrap_item *items;
    int ram_root;
    unsigned char *selection;
    const char *root_type;
};

int ph_storage_select(struct ph_storage_package *, const char *type);
int ph_package_open_at(struct ph_storage_package *, const struct ph_bootfs *, const char *, int);
int ph_storage_package_open(struct ph_storage_package *, const struct ph_bootfs *, int ram_root);
int ph_storage_grant(struct ph_storage_package *, uint64_t generation, int device_fd);
int ph_storage_unbind(struct ph_storage_package *);
int ph_storage_package_close(struct ph_storage_package *);
#endif
