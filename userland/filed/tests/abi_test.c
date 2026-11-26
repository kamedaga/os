/* SPDX-License-Identifier: MIT */
#include "filed/payload.h"
#include "../src/exec/linux_lpr/script.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void wr64(uint8_t *p,uint64_t value)
{
    for(unsigned i=0;i<8;++i) p[i]=(uint8_t)(value>>(8*i));
}
int main(void)
{
    size_t argc=257,envc=97,string_size=70001;
    char *strings=malloc(string_size);
    assert(strings);
    memset(strings,'x',string_size-1);strings[string_size-1]=0;
    filed_exec_string_ref_t *refs=calloc(argc+envc,sizeof(*refs));
    assert(refs);
    for(size_t i=0;i<argc+envc;++i) refs[i]=(filed_exec_string_ref_t){0,string_size};
    filed_exec_path_t request={.path="/tmp/script",.flags=FILED_EXEC_LINUX_LPR,
        .argc=argc,.envc=envc,.argv=refs,.envp=refs+argc,
        .strings=strings,.string_bytes=string_size};
    uint8_t *encoded=NULL;size_t size=0;
    assert(filed_exec_payload_encode(&request,&encoded,&size)==0);
    assert(size>16*1024*1024);
    filed_exec_path_t decoded;
    assert(filed_exec_payload_decode(encoded,size,request.path,19,request.flags,&decoded)==0);
    assert(decoded.argc==argc && decoded.envc==envc && decoded.dir_handle==19);
    assert(strlen(filed_exec_string(&decoded,decoded.argv[argc-1]))==string_size-1);
    filed_exec_payload_destroy(&decoded);
    uint8_t saved[16];
    memcpy(saved,encoded+KB2_FILESYSTEM_EXEC_PAYLOAD_ENVP_OFFSET_OFFSET,16);
    memcpy(encoded+KB2_FILESYSTEM_EXEC_PAYLOAD_ENVP_OFFSET_OFFSET,
        encoded+KB2_FILESYSTEM_EXEC_PAYLOAD_ARGV_OFFSET_OFFSET,8);
    assert(filed_exec_payload_decode(encoded,size,request.path,19,request.flags,&decoded)==-22);
    memcpy(encoded+KB2_FILESYSTEM_EXEC_PAYLOAD_ENVP_OFFSET_OFFSET,saved,16);
    assert(filed_exec_payload_decode(encoded,size,request.path,19,request.flags+1,&decoded)==-22);
    wr64(encoded+KB2_FILESYSTEM_EXEC_PAYLOAD_ARGC_OFFSET,UINT64_MAX);
    assert(filed_exec_payload_decode(encoded,size,request.path,19,request.flags,&decoded)==-22);
    free(encoded);
    assert(lpr_exec_rewrite_script_request(&request,"/bin/interpreter","--flag","/tmp/script")==0);
    assert(request.argc==argc+2 && request.envc==envc);
    assert(strcmp(filed_exec_string(&request,request.argv[0]),"/bin/interpreter")==0);
    assert(strcmp(filed_exec_string(&request,request.argv[1]),"--flag")==0);
    assert(strcmp(filed_exec_string(&request,request.argv[2]),"/tmp/script")==0);
    assert(strlen(filed_exec_string(&request,request.argv[request.argc-1]))==string_size-1);
    filed_exec_payload_destroy(&request);
    free(strings);free(refs);
    char short_string[]="bad";
    filed_exec_string_ref_t invalid={0,4};
    request=(filed_exec_path_t){.argv=&invalid,.argc=1,.strings=short_string,.string_bytes=3};
    assert(filed_exec_payload_encode(&request,&encoded,&size)==-22);

    /* Runtime variant: carried next to flags, validated on both sides,
     * only with FILED_EXEC_LINUX_LPR, and moved along by a script rewrite. */
    char vstrings[]="/tmp/s\0isolated\0bad/name\0";
    filed_exec_string_ref_t varg={0,7};
    request=(filed_exec_path_t){.path="/tmp/s",.flags=FILED_EXEC_LINUX_LPR,.argc=1,
        .argv=&varg,.strings=vstrings,.string_bytes=sizeof(vstrings),
        .lpr_variant={7,9}};
    assert(filed_exec_payload_encode(&request,&encoded,&size)==0);
    assert(filed_exec_payload_decode(encoded,size,request.path,0,request.flags,&decoded)==0);
    assert(strcmp(filed_exec_string(&decoded,decoded.lpr_variant),"isolated")==0);
    assert(lpr_exec_rewrite_script_request(&decoded,"/bin/sh","","/tmp/s")==0);
    assert(strcmp(filed_exec_string(&decoded,decoded.lpr_variant),"isolated")==0);
    filed_exec_payload_destroy(&decoded);
    /* Tampered wire variants: a path separator, no LPR flag, overlap. */
    uint8_t *tampered=malloc(size);
    assert(tampered);
    memcpy(tampered,encoded,size);
    const uint64_t voff=KB2_FILESYSTEM_EXEC_PAYLOAD_LPR_VARIANT_OFFSET_OFFSET;
    uint64_t at=0;
    for(unsigned i=0;i<8;++i) at|=(uint64_t)tampered[voff+i]<<(8*i);
    tampered[at+1]='/';
    assert(filed_exec_payload_decode(tampered,size,request.path,0,request.flags,&decoded)==-22);
    memcpy(tampered,encoded,size);
    wr64(tampered+KB2_FILESYSTEM_EXEC_PAYLOAD_FLAGS_OFFSET,0);
    assert(filed_exec_payload_decode(tampered,size,request.path,0,0,&decoded)==-22);
    memcpy(tampered,encoded,size);
    wr64(tampered+voff,KB2_FILESYSTEM_EXEC_PAYLOAD_SIZE);
    assert(filed_exec_payload_decode(tampered,size,request.path,0,request.flags,&decoded)==-22);
    free(tampered);
    free(encoded);
    request.lpr_variant=(filed_exec_string_ref_t){16,9};
    assert(filed_exec_payload_encode(&request,&encoded,&size)==-22);
    request.lpr_variant=(filed_exec_string_ref_t){7,9};
    request.flags=0;
    assert(filed_exec_payload_encode(&request,&encoded,&size)==-22);
    assert(filed_exec_lpr_variant_valid("default",7));
    assert(filed_exec_lpr_variant_valid("a-0",3));
    assert(!filed_exec_lpr_variant_valid("A",1) && !filed_exec_lpr_variant_valid("..",2));
    assert(!filed_exec_lpr_variant_valid("",0));
    assert(!filed_exec_lpr_variant_valid("0123456789012345678901234567890123",32));
    puts("filed dynamic exec ABI: PASS");
    return 0;
}
