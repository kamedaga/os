/* SPDX-License-Identifier: MIT */
#include "../src/exec/linux_lpr/map.c"
#include <assert.h>
#include <elf.h>
#include <patch_scan.h>

struct test_object { uint8_t *bytes; size_t size; unsigned refs; };
struct test_fd { struct test_object *object; uint64_t rights; };
static struct test_object objects[32];
static struct test_fd descriptors[256];
static unsigned next_fd=80, next_object, mapped_entries;
static int duplicate_failure, mapping_failure;

pacha_fd_t pacha_vmo_create(uint64_t size,uint64_t rights,uint32_t flags)
{
    assert(size && !(size&4095) && !(flags & ~PACHA_VMO_CREATE_ZERO_ON_DEMAND) && next_object<32 && next_fd<256);
    struct test_object *object=&objects[next_object++];
    *object=(struct test_object){.bytes=calloc(1,(size_t)size),.size=(size_t)size,.refs=1};
    assert(object->bytes);
    pacha_fd_t fd=(int)next_fd++;
    descriptors[fd]=(struct test_fd){object,rights};
    return fd;
}
void *pacha_mmap(pacha_fd_t fd,uint64_t size,uint64_t prot,uint64_t flags,uint64_t offset)
{
    assert(fd>=80 && (unsigned)fd<next_fd);
    struct test_fd *entry=&descriptors[fd];
    assert(entry->object && flags==PACHA_MMAP_SHARED && !offset);
    assert(size==entry->object->size && prot==(PACHA_PROT_READ|PACHA_PROT_WRITE));
    assert((entry->rights&(PACHA_FD_RIGHT_MAP_READ|PACHA_FD_RIGHT_MAP_WRITE))==
        (PACHA_FD_RIGHT_MAP_READ|PACHA_FD_RIGHT_MAP_WRITE));
    return entry->object->bytes;
}
int pacha_munmap(void *bytes,uint64_t size)
{
    assert(bytes && size);return 0;
}
long pacha_fd_fcntl(pacha_fd_t fd,uint64_t command,uint64_t minimum,uint64_t rights)
{
    assert(command==PACHA_FD_FCNTL_DUP && minimum==16);
    assert(fd>=80 && (unsigned)fd<next_fd && descriptors[fd].object);
    assert(descriptors[fd].rights&PACHA_FD_RIGHT_DUP);
    assert(!(rights&~descriptors[fd].rights));
    if(duplicate_failure) return duplicate_failure;
    assert(next_fd<256);
    pacha_fd_t copy=(int)next_fd++;
    descriptors[copy]=(struct test_fd){descriptors[fd].object,rights};
    ++descriptors[copy].object->refs;
    return copy;
}
int pacha_fd_close(pacha_fd_t fd)
{
    assert(fd>=80 && (unsigned)fd<next_fd && descriptors[fd].object);
    assert(descriptors[fd].rights&PACHA_FD_RIGHT_CLOSE);
    struct test_object *object=descriptors[fd].object;
    descriptors[fd]=(struct test_fd){0};
    assert(object->refs);
    if(!--object->refs) { free(object->bytes);object->bytes=NULL; }
    return 0;
}
/* PROCESS_MAP with the kernel's argument rules (prepareProcessMapRequest):
 * a status, not ENOMEM, is what a caller sees when it breaks one of them. */
struct single_map { pacha_fd_t vmo; uint64_t va, size, prot, offset, flags; };
static struct single_map single_maps[8];
static unsigned single_map_count;
long pacha_process_map_flags(pacha_fd_t process,pacha_fd_t vmo,uint64_t va,
    uint64_t size,uint64_t prot,uint64_t offset,uint64_t flags)
{
    assert(process==60 && single_map_count<8);
    const uint64_t known=PACHA_PROCESS_MAP_PRIVATE|PACHA_PROCESS_MAP_SHARED|
        PACHA_PROCESS_MAP_ANONYMOUS|PACHA_PROCESS_MAP_PKEY_MASK;
    if(flags&~known) return PACHA_SYSCALL_ERR_INVALID;
    if((flags&PACHA_PROCESS_MAP_PRIVATE) && (flags&PACHA_PROCESS_MAP_SHARED))
        return PACHA_SYSCALL_ERR_INVALID;
    if((va&4095) || (offset&4095) || !size) return PACHA_SYSCALL_ERR_INVALID;
    if((flags&PACHA_PROCESS_MAP_ANONYMOUS) &&
        (!(flags&PACHA_PROCESS_MAP_PRIVATE) || vmo || offset)) return PACHA_SYSCALL_ERR_INVALID;
    single_maps[single_map_count++]=(struct single_map){vmo,va,size,prot,offset,flags};
    return (long)va;
}
static uint64_t required_rights(uint64_t prot)
{
    uint64_t rights=PACHA_FD_RIGHT_INSPECT|PACHA_FD_RIGHT_CLOSE;
    if(prot&PACHA_PROT_READ) rights|=PACHA_FD_RIGHT_MAP_READ;
    if(prot&PACHA_PROT_WRITE) rights|=PACHA_FD_RIGHT_MAP_WRITE;
    if(prot&PACHA_PROT_EXEC) rights|=PACHA_FD_RIGHT_MAP_EXEC;
    return rights;
}
int pacha_process_map_batch(pacha_fd_t process,const struct pacha_process_map_batch_entry *entries,
    uint64_t count)
{
    assert(process==60 && count);
    if(mapping_failure) return mapping_failure;
    uint64_t previous=0;
    for(uint64_t i=0;i<count;++i) {
        const struct pacha_process_map_batch_entry *entry=&entries[i];
        assert(entry->vmo_fd<next_fd &&
            (entry->flags&~PACHA_PROCESS_MAP_PKEY_MASK)==PACHA_PROCESS_MAP_PRIVATE);
        const struct test_fd *fd=&descriptors[entry->vmo_fd];
        assert(fd->object && entry->vmo_offset<=fd->object->size &&
            entry->size<=fd->object->size-entry->vmo_offset);
        uint64_t mapping_rights=required_rights(entry->prot)&
            (PACHA_FD_RIGHT_MAP_READ|PACHA_FD_RIGHT_MAP_WRITE|PACHA_FD_RIGHT_MAP_EXEC);
        if(mapping_rights&~fd->rights) return -1;
        assert(fd->rights==required_rights(entry->prot));
        assert(!(entry->target_va&4095) && !(entry->size&4095) &&
            !(entry->vmo_offset&4095) && entry->target_va>=previous);
        previous=entry->target_va+entry->size;
        ++mapped_entries;
    }
    return 0;
}
/* These tests do not patch Linux text; runtime relocation remains real. */
int lpr_patch_scan_syscalls(unsigned char *bytes,uint64_t size,
    uint64_t start,lpr_patch_scan_result_t *out)
{
    (void)bytes;(void)size;(void)start;(void)out;assert(0);return -1;
}
int lpr_patch_scan_syscalls_resolved(unsigned char *bytes,uint64_t size,
    uint64_t start,lpr_patch_scan_ambiguous_fn ambiguous,void *context,
    lpr_patch_scan_result_t *out)
{
    (void)bytes;(void)size;(void)start;(void)ambiguous;(void)context;(void)out;
    assert(0);return -1;
}
/* refuse_guest_wrpkru's scanner: records each executable run it is given. */
static int wrpkru_status;
static unsigned wrpkru_calls;
static uint64_t wrpkru_bytes;
int lpr_patch_scan_wrpkru(uint8_t *bytes, uint64_t size, uint64_t *rewritten)
{
    assert(bytes && rewritten);
    ++wrpkru_calls;
    wrpkru_bytes += size;
    *rewritten = 0;
    return wrpkru_status;
}
static void assert_drained(void)
{
    for(unsigned i=0;i<next_object;++i) assert(!objects[i].refs && !objects[i].bytes);
    for(unsigned i=80;i<next_fd;++i) assert(!descriptors[i].object);
}
static lpr_exec_image_t load_image(const char *path)
{
    FILE *file=fopen(path,"rb");assert(file);
    assert(!fseek(file,0,SEEK_END));long size=ftell(file);assert(size>0);
    assert(!fseek(file,0,SEEK_SET));
    unsigned char *bytes=malloc((size_t)size);assert(bytes);
    assert(fread(bytes,1,(size_t)size,file)==(size_t)size && !fclose(file));
    return (lpr_exec_image_t){bytes,(uint64_t)size};
}
static lpr_exec_image_t synthetic_image(void)
{
    unsigned char *bytes=calloc(1,0x5000);assert(bytes);
    Elf64_Ehdr *header=(Elf64_Ehdr *)bytes;
    memcpy(header->e_ident,ELFMAG,SELFMAG);
    header->e_ident[EI_CLASS]=ELFCLASS64;
    header->e_ident[EI_DATA]=ELFDATA2LSB;
    header->e_ident[EI_VERSION]=EV_CURRENT;
    header->e_type=ET_DYN;header->e_machine=EM_X86_64;header->e_version=EV_CURRENT;
    header->e_phoff=sizeof(*header);header->e_phentsize=sizeof(Elf64_Phdr);
    header->e_phnum=3;
    Elf64_Phdr *headers=(Elf64_Phdr *)(bytes+header->e_phoff);
    headers[0]=(Elf64_Phdr){.p_type=PT_LOAD,.p_flags=PF_R,
        .p_filesz=0x3000,.p_memsz=0x3000,.p_align=4096};
    headers[1]=(Elf64_Phdr){.p_type=PT_LOAD,.p_flags=PF_R|PF_X,
        .p_offset=0x3000,.p_vaddr=0x4000,.p_filesz=0x1000,.p_memsz=0x1000,.p_align=4096};
    headers[2]=(Elf64_Phdr){.p_type=PT_LOAD,.p_flags=PF_R|PF_W,
        .p_offset=0x4000,.p_vaddr=0x6000,.p_filesz=0x1000,.p_memsz=0x2000,.p_align=4096};
    return (lpr_exec_image_t){bytes,0x5000};
}
int main(int argc,char **argv)
{
    assert(argc==1 || argc==2);
    lpr_exec_image_t image=argc==2 ? load_image(argv[1]) : synthetic_image();
    lpr_exec_pending_map_batch_t batch;
    lpr_exec_loaded_t loaded;
    lpr_exec_pending_map_batch_init(&batch);
    if (argc == 1) {
        lpr_exec_image_t overlap = synthetic_image();
        Elf64_Phdr *ph = (Elf64_Phdr *)(overlap.bytes + sizeof(Elf64_Ehdr));
        ph[2].p_vaddr = 0x1800;
        ph[2].p_offset = 0x4800;
        ph[2].p_filesz = 0x100;
        ph[2].p_memsz = 0x1100;
        memset((void *)(overlap.bytes + 0x1800), 0xa5, 0x1200);
        memset((void *)(overlap.bytes + 0x4800), 0x5a, 0x100);
        assert(!prepare_image(&overlap,LPR_IMAGE_MAIN_DYN_BASE_VA,0,0,0,0,&batch,&loaded));
        const uint8_t *bytes=descriptors[batch.entries[0].vmo_fd].object->bytes;
        assert(bytes[0x1800]==0x5a && bytes[0x18ff]==0x5a);
        for(size_t i=0x1900;i<0x2900;++i) assert(!bytes[i]);
        assert(bytes[0x2900]==0xa5);
        lpr_exec_pending_map_batch_discard(&batch);
        assert_drained();
        free((void *)overlap.bytes);
    }
    assert(!prepare_image(&image,LPR_IMAGE_RUNTIME_BASE_VA,0,0,1,0,&batch,&loaded));
    assert(batch.count>=3 && loaded.base==LPR_IMAGE_RUNTIME_BASE_VA);
    assert(batch.entries[0].target_va==LPR_IMAGE_RUNTIME_BASE_VA);
    assert(batch.entries[0].prot==PACHA_PROT_READ);
    unsigned executable=0,writable=0;
    for(uint64_t i=0;i<batch.count;++i) {
        executable+=!!(batch.entries[i].prot&PACHA_PROT_EXEC);
        writable+=!!(batch.entries[i].prot&PACHA_PROT_WRITE);
    }
    assert(executable && writable);
    for(uint64_t i=0;i<batch.count;++i)
        assert(batch.entries[i].flags==PACHA_PROCESS_MAP_PRIVATE);
    assert(loaded.end>loaded.base && !(loaded.end&4095));
    assert(!lpr_exec_pending_map_batch_commit(60,&batch) && mapped_entries>=3);
    assert_drained();
    /* An isolated runtime carries its key on every segment, at the window. */
    assert(!prepare_image(&image,LPR_ISOLATION_WINDOW_BASE,0,0,1,LPR_ISOLATION_PKEY,&batch,&loaded));
    assert(batch.entries[0].target_va==LPR_ISOLATION_WINDOW_BASE);
    for(uint64_t i=0;i<batch.count;++i)
        assert(batch.entries[i].flags==(PACHA_PROCESS_MAP_PRIVATE|
            ((uint64_t)LPR_ISOLATION_PKEY<<PACHA_PROCESS_MAP_PKEY_SHIFT)));
    assert(!lpr_exec_pending_map_batch_commit(60,&batch));
    assert_drained();
    /* An isolated process's guest image is scanned over its executable runs
     * only (the synthetic image has one RX page), never otherwise. */
    assert(wrpkru_calls==0);
    assert(!prepare_image(&image,LPR_IMAGE_MAIN_DYN_BASE_VA,0,1,0,0,&batch,&loaded));
    assert(wrpkru_calls==1 && (argc==2 || wrpkru_bytes==0x1000));
    assert(!lpr_exec_pending_map_batch_commit(60,&batch));
    assert_drained();
    wrpkru_status=1;
    assert(prepare_image(&image,LPR_IMAGE_MAIN_DYN_BASE_VA,0,1,0,0,&batch,&loaded)==-13);
    lpr_exec_pending_map_batch_discard(&batch);assert_drained();
    wrpkru_status=-1;
    assert(prepare_image(&image,LPR_IMAGE_MAIN_DYN_BASE_VA,0,1,0,0,&batch,&loaded)==-12);
    lpr_exec_pending_map_batch_discard(&batch);assert_drained();
    wrpkru_status=0;wrpkru_calls=0;
    assert(!prepare_image(&image,LPR_IMAGE_MAIN_DYN_BASE_VA,0,0,0,0,&batch,&loaded));
    assert(wrpkru_calls==0);
    assert(!lpr_exec_pending_map_batch_commit(60,&batch));
    assert_drained();
    /* Failed commits must close every explicit, attenuated queued reference. */
    assert(!prepare_image(&image,LPR_IMAGE_RUNTIME_BASE_VA,0,0,1,0,&batch,&loaded));
    mapping_failure=-1;
    assert(lpr_exec_pending_map_batch_commit(60,&batch)==-1);
    mapping_failure=0;assert_drained();
    /* A raw positive native status is not a usable fd or successful exec. */
    duplicate_failure=1;
    assert(prepare_image(&image,LPR_IMAGE_RUNTIME_BASE_VA,0,0,1,0,&batch,&loaded)==-1);
    lpr_exec_pending_map_batch_discard(&batch);duplicate_failure=0;assert_drained();
    /* PROT_NONE references need cleanup rights but no extra mapping authority. */
    pacha_fd_t vmo=-1;unsigned char *mapped=NULL;
    assert(!create_segment_vmo(4096,0,&vmo,&mapped));
    pacha_fd_t no_mapping=(int)pacha_fd_fcntl(vmo,PACHA_FD_FCNTL_DUP,16,PACHA_FD_RIGHT_CLOSE);
    const struct pacha_process_map_batch_entry rejected={.vmo_fd=(uint64_t)no_mapping,
        .target_va=0x40000000,.size=4096,.prot=PACHA_PROT_READ,
        .flags=PACHA_PROCESS_MAP_PRIVATE};
    assert(pacha_process_map_batch(60,&rejected,1)==-1);
    assert(!pacha_fd_close(no_mapping));
    assert(!append_map(&batch,vmo,0x40000000,4096,0,0,0));
    assert(descriptors[batch.entries[0].vmo_fd].rights==required_rights(0));
    assert(!pacha_munmap(mapped,4096) && !pacha_fd_close(vmo));
    assert(!lpr_exec_pending_map_batch_commit(60,&batch));assert_drained();
    /* The isolation reserve is private anonymous PROT_NONE with the window's
     * key only on the window part; nothing in it is a VMO offset. */
    const uint64_t key_flags=(uint64_t)LPR_ISOLATION_PKEY<<PACHA_PROCESS_MAP_PKEY_SHIFT;
    const uint64_t image_end=LPR_ISOLATION_WINDOW_BASE+0x123456;
    assert(!lpr_exec_reserve_isolation_layout(60,image_end,LPR_ISOLATION_PKEY));
    assert(single_map_count==4);
    const uint64_t window_rest=lpr_exec_align_down(image_end+4095u);
    const struct { uint64_t va,end,flags; } reserve[]={
        {LPR_ISOLATION_LOW_RESERVE_VA,LPR_LOW_USER_MIN_VA,0},
        {LPR_ISOLATION_GUEST_END,LPR_ISOLATION_WINDOW_BASE,0},
        {window_rest,LPR_ISOLATION_WINDOW_END,key_flags},
        {LPR_ISOLATION_WINDOW_END,LPR_ISOLATION_USER_TOP_VA,0}};
    for(unsigned i=0;i<4;++i) {
        const struct single_map *m=&single_maps[i];
        assert(!m->vmo && m->va==reserve[i].va && m->size==reserve[i].end-reserve[i].va);
        assert(!m->prot && !m->offset);
        assert(m->flags==(PACHA_PROCESS_MAP_PRIVATE|PACHA_PROCESS_MAP_ANONYMOUS|reserve[i].flags));
    }
    /* The zpoline page is a shared RX VMO mapping at VA 0 with the key. */
    single_map_count=0;
    assert(!lpr_exec_install_low_layout(60,0x7e0000001000ull,LPR_ISOLATION_PKEY));
    assert(single_map_count==1 && single_maps[0].vmo>=80 && single_maps[0].va==LPR_ZPOLINE_PAGE_VA);
    assert(single_maps[0].prot==(PACHA_PROT_READ|PACHA_PROT_EXEC) && !single_maps[0].offset);
    assert(single_maps[0].flags==(PACHA_PROCESS_MAP_SHARED|key_flags));
    single_map_count=0;
    assert(!lpr_exec_install_low_layout(60,0x7e0000001000ull,0));
    assert(single_maps[0].flags==PACHA_PROCESS_MAP_SHARED);
    free(image.bytes);
    puts("filed actual LPR ELF private map rights / relocation / reference cleanup: PASS");
}
