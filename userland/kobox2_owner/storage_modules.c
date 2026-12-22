// SPDX-License-Identifier: MIT
#include "storage_package.h"
#include "../storage/include/storage/bootstrap.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>

/* 指定された FS 以外のファイルシステムだけを起点から外す。
 * コントローラや未知の起点は維持し、依存先は元の宣言からたどる。 */
static int required_root(kb2_closure_string_t name, const char *type)
{
    char fs[8] = {0};
    if (name.length >= sizeof fs) return 1;
    memcpy(fs, name.data, name.length);
    return !storage_root_fstype_valid(fs) || !strcmp(type, fs);
}

static int select_modules(struct ph_storage_package *pkg, const char *type,
                          kb2_closure_manifest_dependency_t *edges, size_t count)
{
    const kb2_closure_manifest_t *m = &pkg->decoded;
    size_t n = pkg->artifact_count;
    kb2_closure_manifest_artifact_t nodes[PH_BOOTSTRAP_MAX_ARTIFACTS];
    kb2_closure_manifest_binding_t bindings[PH_BOOTSTRAP_MAX_ARTIFACTS];
    unsigned ids[PH_BOOTSTRAP_MAX_ARTIFACTS + 1] = {0};
    for (size_t i = 0; i < n; ++i) {
        if (kb2_closure_manifest_artifact(m, i, &nodes[i]) || nodes[i].node_id != i + 1)
            return -EBADMSG;
        if (!(nodes[i].flags & KB2_CLOSURE_ARTIFACT_FLAG_ROOT)) continue;
        if (required_root(nodes[i].namespace_name, type)) ids[i + 1] = 1;
        else nodes[i].flags &= ~KB2_CLOSURE_ARTIFACT_FLAG_ROOT;
    }
    for (size_t i = 0; i < count; ++i) {
        if (kb2_closure_manifest_dependency(m, i, &edges[i]) ||
            !edges[i].consumer_node_id || edges[i].consumer_node_id > n ||
            !edges[i].provider_node_id || edges[i].provider_node_id > n) return -EBADMSG;
    }
    int changed;
    do {
        changed = 0;
        for (size_t i = 0; i < count; ++i) {
            unsigned provider = edges[i].provider_node_id;
            if (ids[edges[i].consumer_node_id] && !ids[provider]) {
                ids[provider] = 1;
                changed = 1;
            }
        }
    } while (changed);

    /* 順序とダイジェストを保ち、残すノードを参照する辺と装置の
     * バインディングに同じ番号変換を適用する。権限は追加しない。 */
    size_t kept = 0, deps = 0, bound = 0;
    for (size_t i = 0; i < n; ++i) {
        if (!ids[i + 1]) continue;
        nodes[kept] = nodes[i];
        nodes[kept].node_id = ids[i + 1] = kept + 1;
        ++kept;
    }
    if (kept == n) return 0;
    if (!ids[1] || kept < 2) return -EBADMSG;
    for (size_t i = 0; i < count; ++i) {
        unsigned from = ids[edges[i].consumer_node_id];
        if (from) edges[deps++] = (kb2_closure_manifest_dependency_t){from, ids[edges[i].provider_node_id]};
    }
    for (size_t i = 0; i < kb2_closure_manifest_binding_count(m); ++i) {
        kb2_closure_manifest_binding_t b;
        if (kb2_closure_manifest_binding(m, i, &b) || !b.node_id || b.node_id > n) return -EBADMSG;
        b.node_id = ids[b.node_id];
        if (b.node_id) bindings[bound++] = b;
    }
    kb2_closure_manifest_resource_t resource;
    if (kb2_closure_manifest_resource(m, 0, &resource)) return -EBADMSG;
    kb2_closure_manifest_source_t source = {
        .artifacts = nodes, .artifact_count = kept, .dependencies = edges, .dependency_count = deps,
        .bindings = bindings, .binding_count = bound, .resources = &resource, .resource_count = 1,
    };
    size_t size;
    if (kb2_closure_manifest_encoded_size(&source, &size)) return -EBADMSG;
    pkg->selection = malloc(size);
    if (!pkg->selection) return -ENOMEM;
    if (kb2_closure_manifest_encode(pkg->selection, size, &pkg->manifest_size, &source) ||
        kb2_closure_manifest_decode(pkg->selection, pkg->manifest_size, &pkg->decoded)) return -EBADMSG;
    pkg->manifest = pkg->selection;
    pkg->artifact_count = kept;
    return 0;
}

int ph_storage_select(struct ph_storage_package *pkg, const char *type)
{
    const kb2_closure_manifest_t *m = &pkg->decoded;
    /* シンボルによる追加の依存関係がある形式はパッケージ全体を使う。 */
    if (kb2_closure_manifest_export_count(m) || kb2_closure_manifest_import_count(m) ||
        kb2_closure_manifest_binding_count(m) > pkg->artifact_count) return 0;
    size_t count = kb2_closure_manifest_dependency_count(m);
    if (!count) return 0;
    kb2_closure_manifest_dependency_t *edges = calloc(count, sizeof *edges);
    if (!edges) return -ENOMEM;
    int rc = select_modules(pkg, type, edges, count);
    free(edges);
    return rc;
}
