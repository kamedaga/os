#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#define PAGE_SHIFT 12
#define IORESOURCE_MEM 0x200
#define U64_MAX UINT64_MAX
typedef uint64_t u64;
struct pci_dev { u64 base, length, flags; };
struct drm_device { struct pci_dev *dev; };
struct drm_gem_object { struct drm_device *dev; };
struct ttm_resource { u64 start; };
struct ttm_buffer_object;
struct funcs { u64 (*io_mem_pfn)(struct ttm_buffer_object *,size_t); };
struct bdev { struct funcs *funcs; };
struct ttm_buffer_object { struct ttm_resource *resource; struct bdev *bdev; };
static bool dev_is_pci(struct pci_dev *p){return p!=NULL;}
static struct pci_dev *to_pci_dev(struct pci_dev *p){return p;}
static u64 pci_resource_start(struct pci_dev *p,int bar){assert(bar==0);return p->base;}
static u64 pci_resource_len(struct pci_dev *p,int bar){assert(bar==0);return p->length;}
static u64 pci_resource_flags(struct pci_dev *p,int bar){assert(bar==0);return p->flags;}
static u64 pages[2250];
static u64 pfn(struct ttm_buffer_object *bo,size_t i){(void)bo;assert(i<2250);return pages[i];}
#include "amdgpu_vram_layout_actual.inc"
int main(void)
{
 struct pci_dev pci={.base=0xd0000000,.length=0x10000000,.flags=IORESOURCE_MEM};
 struct drm_device dev={&pci};struct drm_gem_object object={&dev};
 struct ttm_resource res={.start=0x2000};struct funcs functions={pfn};struct bdev bdev={&functions};
 struct ttm_buffer_object bo={&res,&bdev};
 for(size_t i=0;i<2250;i++)pages[i]=0xd0000+res.start+i;
 assert(vram_pages_in_one_pci_bar(&object,&bo,2250));
 /* Regression from physical scanout: both chunks lie inside BAR0, but the
  * display base differs from the first actual page and the tail wraps back. */
 res.start=0xf36;
 for(size_t i=0;i<2250;i++)pages[i]=0xd0000+(i<2048?0x1000+i:0xe00+i-2048);
 assert(!vram_pages_in_one_pci_bar(&object,&bo,2250));
 res.start=0x2000;for(size_t i=0;i<2250;i++)pages[i]=0xd0000+res.start+i;
 pages[100]++;assert(!vram_pages_in_one_pci_bar(&object,&bo,2250));pages[100]--;
 res.start++;assert(!vram_pages_in_one_pci_bar(&object,&bo,2250));res.start--;
 assert(!vram_pages_in_one_pci_bar(&object,&bo,0));
 res.start=0x10000-2249;assert(!vram_pages_in_one_pci_bar(&object,&bo,2250));res.start=0x2000;
 pci.flags=0;assert(!vram_pages_in_one_pci_bar(&object,&bo,2250));pci.flags=IORESOURCE_MEM;
 pci.length=4096;assert(!vram_pages_in_one_pci_bar(&object,&bo,2250));
 puts("AMDGPU actual VRAM layout: display base/each PFN/BAR bounds and fragmented regression PASS");
}
