#include "pci.h"

enum {
    EXT_ACS = 0x0d, EXT_ATS = 0x0f, EXT_SRIOV = 0x10, EXT_PRI = 0x13, EXT_PASID = 0x1b,
    ROOT_PORT = 4, NO_SNOOP = 1 << 11,
    SOURCE_VALIDATION = 1, BLOCK_TRANSLATED = 2, REDIRECT_REQUEST = 4,
    REDIRECT_COMPLETION = 8, UPSTREAM = 16, DIRECT_TRANSLATED = 64,
    REQUIRED = SOURCE_VALIDATION | REDIRECT_REQUEST | REDIRECT_COMPLETION | UPSTREAM,
};

static bool extensions(struct pci_function *p)
{
    if (!p->pcie)
        return true;
    if (!p->ecam)
        return false;
    /* 未使用の能力は許す。設定空間はカーネルだけが変更できるので、確認後に
     * ドライバが変換キャッシュ、仮想機能、別のアドレス空間を有効にできない。 */
    unsigned left = (4096 - 0x100) / 4;
    for (unsigned at = 0x100; at; --left) {
        if (!left || at < 0x100 || (at & 3))
            return false;
        uint32_t h = config_read(p, at, 4);
        switch ((uint16_t)h) {
        case EXT_ACS:
            if (at > 4088 || p->acs)
                return false;
            p->acs = (uint16_t)at;
            break;
        case EXT_ATS: case EXT_PASID: case EXT_PRI: case EXT_SRIOV: {
            unsigned offset = (uint16_t)h == EXT_SRIOV ? 8 : (uint16_t)h == EXT_PRI ? 4 : 6;
            unsigned mask = (uint16_t)h == EXT_ATS ? 0x8000 : 1;
            if (at + offset > 4094 || (config_read(p, at + offset, 2) & mask))
                return false;
            break;
        }
        case 0xffff:
            return false;
        }
        at = h >> 20;
    }
    return true;
}

static bool idle(struct pci_function *p)
{
    return !p->slot.held && config_read(p, 0, 4) == p->slot.info.start &&
           !(config_read(p, 4, 2) & PCI_MASTER) && !pci_pending(p);
}

static bool siblings(const struct pci_function *a, const struct pci_function *b)
{
    return (a->slot.info.id >> 3) == (b->slot.info.id >> 3);
}

static unsigned express_type(struct pci_function *p)
{
    return (config_read(p, p->pcie + 2, 2) >> 4) & 15;
}

static bool direct_port(struct pci_function *p)
{
    /* 直下の00.0だけがいる一段のリンクに限る。下流バス全体のコンテキスト表を
     * この機能のpoolに持たせるので、同じバスの別デバイスは一つも許せない。 */
    unsigned bus = (unsigned)p->slot.info.id >> 8;
    if (!p->pcie || express_type(p) != 0 || (config_read(p, 0xe, 1) & 0x80))
        return false;
    struct pci_function *port = NULL;
    for (unsigned i = 0; i < pci_bus.count; ++i) {
        struct pci_function *b = &functions[i];
        if (b == p)
            continue;
        if (b->slot.info.id >> 8 == bus)
            return false;
        if (b->slot.info.id > 255 || b->slot.info.attributes >> 16 != 0x0604)
            continue;
        unsigned first = config_read(b, 0x19, 1), last = config_read(b, 0x1a, 1);
        if (bus < first || bus > last)
            continue;
        /* Subordinateが大きくても未使用バスの予約は許す。直結先は必ずSecondary。 */
        if (port || first != bus || config_read(b, 0x18, 1))
            return false;
        port = b;
    }
    if (!port || !port->covered || !port->acs || express_type(port) != ROOT_PORT)
        return false;
    if ((config_read(port, port->acs + 4, 2) & REQUIRED) != REQUIRED)
        return false;
    p->port = port;
    return true;
}

static bool isolated(struct pci_function *p, const struct remap_plan *plans)
{
    if (!p->usable || !p->covered || !idle(p))
        return false;
    if (p->slot.info.id >= 256) {
        /* 二次バスの番号は列挙して初めて分かる。上流ポートの担当に限って照合する。 */
        if (!direct_port(p))
            return false;
        p->unit_index = p->port->unit_index;
        return pci_covered(&plans[p->unit_index], (uint16_t)p->slot.info.id, false);
    }
    /* 複合機能はスロット単位で排他し、選んだ機能にだけ変換表を公開する。
     * 予約された兄弟や所属の違う機能をまとめて許可することはできない。 */
    for (unsigned i = 0; i < pci_bus.count; ++i) {
        struct pci_function *other = &functions[i];
        if (!siblings(p, other))
            continue;
        if (!other->covered || other->unit_index != p->unit_index ||
            (!other->usable && !other->passive) || !idle(other))
            return false;
    }
    return true;
}

void pci_isolation(const struct remap_plan *plans, unsigned count)
{
    for (unsigned i = 0; i < pci_bus.count; ++i) {
        struct pci_function *p = &functions[i];
        uint64_t id = p->slot.info.id;
        p->covered = count && id <= UINT16_MAX && extensions(p);
        if (!p->covered || id >= 256)
            continue;
        bool bridge = p->slot.info.attributes >> 16 == 0x0604;
        unsigned matches = 0;
        for (unsigned j = 0; j < count; ++j) {
            if (pci_covered(&plans[j], (uint16_t)id, bridge)) {
                p->unit_index = j;
                ++matches;
            }
        }
        p->covered = matches == 1;
    }
    /* ドメイン0は予約し、委譲可能な機能だけにユニット内の番号を割り振る。 */
    uint16_t last[MAX_REMAPPERS] = {0};
    for (unsigned i = 0; i < pci_bus.count; ++i) {
        struct pci_function *p = &functions[i];
        p->domain_id = isolated(p, plans) ? ++last[p->unit_index] : 0;
    }
}

int pci_exclusive(struct pci_function *p)
{
    if (!p->domain_id)
        return OK;
    for (unsigned i = 0; i < pci_bus.count; ++i) {
        struct pci_function *peer = &functions[i];
        if (peer == p || !siblings(p, peer))
            continue;
        if (peer->slot.owner)
            return BUSY;
        if (!idle(peer))
            return IO;
    }
    /* ファームウェアが変換器を使用中など、バスマスタを許可できない構成では
     * BARの取得だけでルートポートやキャッシュの設定を変えない。 */
    if (!p->slot.dma && !(p->slot.modes & (PACHA_MSI | PACHA_MSIX)))
        return OK;
    if (p->port) {
        /* 装置間の直接転送でIOMMUを迂回させない。制御を読み戻すまでBMEを許可しない。 */
        struct pci_function *b = p->port;
        if (config_read(b, 0, 4) != b->slot.info.start ||
            config_read(b, 0x19, 1) != p->slot.info.id >> 8)
            return IO;
        unsigned cap = config_read(b, b->acs + 4, 2);
        if ((cap & REQUIRED) != REQUIRED)
            return IO;
        unsigned old = config_read(b, b->acs + 6, 2);
        unsigned value = (old | REQUIRED | (cap & BLOCK_TRANSLATED)) & ~(unsigned)DIRECT_TRANSLATED;
        if (value != old) {
            config_write(b, b->acs + 6, 2, value);
            if (config_read(b, b->acs + 6, 2) != value)
                return IO;
        }
    }
    if (p->pcie) {
        unsigned at = p->pcie + 8;
        unsigned control = config_read(p, at, 2);
        if (control & NO_SNOOP) {
            config_write(p, at, 2, control & ~(unsigned)NO_SNOOP);
            if (config_read(p, at, 2) & NO_SNOOP)
                return IO;
        }
    }
    return OK;
}
