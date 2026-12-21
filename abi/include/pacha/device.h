#ifndef PACHA_ABI_DEVICE_H
#define PACHA_ABI_DEVICE_H
#include "base.h"
enum pacha_device_space { PACHA_PORT_IO, PACHA_PCI_CONFIG };
/* listはcursor=0から始め、next=0で終了。PCIのidはsegment:bus:device.function、
 * startは上位16ビットがdevice、下位16ビットがvendor、attributesはclass/revision。 */
enum pacha_resource_kind { PACHA_PCI = 1, PACHA_I8042, PACHA_MMIO_BAR, PACHA_IO_BAR, PACHA_INTERRUPTS, PACHA_DMA_WINDOW };
/* inspect(0〜5)はBARの物理範囲。割込みのattributesは下記の方式のビット集合、
 * bytesはMSI-Xのエントリ数。irqのamountは方式を一つ、MSI-Xのみ上位32ビットに添字。 */
#define PACHA_IRQ_INFO 6
/* inspect(7)のstartはIOVA先頭、bytesはpool上限（0ならDMA不可）、
 * attributesは1回のmapで連結できる総バイト数の上限。 */
#define PACHA_DMA_INFO 7
enum pacha_irq_mode { PACHA_INTX = 1, PACHA_MSI = 2, PACHA_MSIX = 4 };
#define PACHA_MSIX_ENTRY(i) (((uint64_t)(i) << 32) | PACHA_MSIX)
enum pacha_mmio_type { PACHA_UC = 0 };
enum pacha_bar_flags { PACHA_BAR_64 = 1, PACHA_PREFETCH = 2, PACHA_KERNEL_PAGES = 4 };
enum pacha_quiesce { PACHA_IRQ_PAUSE = 0, PACHA_RETIRE = 1 };
enum pacha_direction { PACHA_TO_DEVICE = 1, PACHA_FROM_DEVICE, PACHA_BIDIRECTIONAL };
/* bufferのサイズとIOVA整列、poolの上限はバイト単位。bufferはMemory FDを返す。
 * mapはpoolを対象に、sourcesのMemory範囲を順番に連結する。
 * offsetはページ境界のバイト位置。iovaが0のときだけ空き領域を自動選択する。
 * enableの対象は装置。TOは装置からの読取り、FROMは装置からの書込みを許す。 */
struct pacha_cursor { uint64_t kind, cursor; };
struct pacha_resource { uint64_t id, kind, start, bytes, attributes, next; };
struct pacha_access { uint64_t offset, value; uint32_t space, width, write, reserved; };
struct pacha_mmio { struct pacha_create create; struct pacha_range range; uint64_t attributes; };
struct pacha_buffer { struct pacha_alloc allocation; uint64_t alignment; };
struct pacha_dma_source { int32_t fd; uint32_t pages; uint64_t offset; };
struct pacha_dma { struct pacha_create create; struct pacha_list sources; uint64_t direction, iova; };
struct pacha_dma_result { int32_t fd; uint32_t reserved; uint64_t iova; };
struct pacha_route { int32_t endpoint; uint32_t reserved; uint64_t mask; };
#endif
