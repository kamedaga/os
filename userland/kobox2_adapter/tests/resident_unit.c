/* Execute production supply, accounting, pressure and balloon transitions. */
#include <sys/wait.h>
#include <sys/resource.h>
#include <unistd.h>
#include <signal.h>
#include "resident_linux_mock.h"
#include "../../../kobox2/linux-sandbox/kobox/memory/reporting.c"
static uint64_t fail_pfn=2048;
static int native_error=KOBOX_RESIDENT_ALLOC,discard_error;
static unsigned calls,largest,notifications,discard_ms,discards;
static int populate(void *ctx,uint64_t first,uint64_t count) {
 (void)ctx;++calls;if(count>largest)largest=count;
 for(uint64_t i=first;i<first+count;i++) {
  if(i>=fail_pfn)return native_error;
  model_pages[i].resident=true;
 }
 return 0;
}
static int discard_pages(void *ctx,const struct kobox_linux_memory_range *r,size_t count) {
 (void)ctx;
 ++discards;
 jiffies+=msecs_to_jiffies(discard_ms);
 assert(count==1 && !model_pages[r->first_page].free);
 for (unsigned i=0;i<r->page_count;++i) {
  assert(!model_pages[r->first_page+i].free);
  if (!discard_error || (discard_error==-2 && i<r->page_count/2))
   model_pages[r->first_page+i].resident=false;
 }
 return discard_error;
}
static int wake(void *ctx){(void)ctx;++notifications;return 0;}
/* Exercise a burst without changing the supply cursor of the failure tests. */
static void read_reserve(void) {
 pid_t child=fork();assert(child>=0);
 if(!child) {
  unsigned before=calls;
  unsigned long reserve=low_wmark_pages(&model_zone)+KOBOX_RESIDENT_BATCH+16;
  model_zone.free=reserve;
  kobox_linux_resident_prepare_read(16);
  assert(calls==before);
  --model_zone.free;
  kobox_linux_resident_prepare_read(16);
  assert(nr_free_pages()==reserve+KOBOX_RESIDENT_BATCH);
  assert(calls==before+2 && largest==KOBOX_RESIDENT_BATCH);
  kobox_linux_resident_prepare_read(128);
  assert(calls==before+2);
  _exit(0);
 }
 int status;assert(waitpid(child,&status,0)==child);
 assert(WIFEXITED(status) && !WEXITSTATUS(status));
}
static void rejects_unadmitted(unsigned pfn) {
 pid_t child=fork();assert(child>=0);
 if(!child) {
  struct rlimit limit={0,0};setrlimit(RLIMIT_CORE,&limit);
  kobox_linux_resident_assert_page(&model_pages[pfn]);
  _exit(0);
 }
 int status;assert(waitpid(child,&status,0)==child);
 assert(WIFSIGNALED(status) && WTERMSIG(status)==SIGABRT);
}
int main(void) {
 assert(kobox_resident_initial_bytes(2ULL<<30,16<<20,16<<20,64<<20)==(96ULL<<20));
 assert(kobox_resident_initial_bytes(80ULL<<20,16<<20,16<<20,64<<20)==(80ULL<<20));
 assert(kobox_resident_initial_bytes(2ULL<<30,0,(128ULL<<20)+1,0)==(146ULL<<20));
 assert(!kobox_resident_initial_bytes(4097,0,0,0));
 assert(!kobox_resident_initial_bytes(1ULL<<30,0,2ULL<<30,0));
 assert(!kobox_resident_initial_bytes(1ULL<<30,0,0,UINT64_MAX));
 struct kobox_linux_memory_host_operations ops={.populate=populate,.discard=discard_pages};
 struct kobox_linux_memory_layout m={.operations=&ops,.initial_resident_size=64<<12,.ram_size=1025<<12};
 for(unsigned i=0;i<2048;i++)model_pages[i].reserved=true;
 for(unsigned i=0;i<64;i++){model_pages[i].resident=true;free_reserved_page(&model_pages[i]);}
 assert(!kobox_linux_reporting_start(&m));
 assert(kobox_linux_resident_capacity()==1025);
 supply_run(NULL);assert(supply_cursor==320 && model_total==320 && largest==256);
 assert(admitted_end==320);
 read_reserve();
 kobox_linux_resident_assert_page(&model_pages[319]);
 rejects_unadmitted(320); /* Reserved, unpopulated tail. */
 model_pages[320].reserved=false;
 rejects_unadmitted(320); /* Missing reserved bit cannot bypass admission. */
 model_pages[320].reserved=true;
 /* Exhaust resources after a partial native batch. Only proven prefix publishes. */
 model_zone.free=0;fail_pfn=320;
 assert(kobox_linux_resident_capacity()==1025);
 supply_run(NULL);assert(supply_cursor==320 && model_total==320 && model_pages[320].reserved);
 jiffies+=5000;fail_pfn=333;
 supply_run(NULL);assert(supply_cursor==333 && model_total==333);
 assert(model_pages[333].reserved && !model_pages[333].free);
 unsigned old=calls;supply_run(NULL);assert(calls==old); /* cooldown */
 kobox_linux_resident_prepare_read(16);assert(calls==old);
 jiffies+=5000;fail_pfn=2048;
 /* A burst can require multiple batches while the periodic low-watermark
  * worker is idle. Only the shortage is admitted, even on the last batch. */
 old=calls;
 kobox_linux_resident_ensure_free(1025);
 assert(calls==old); /* Consumed pages make the target impossible. */
 unsigned long free_before=model_zone.free;
 model_cache_frees=true;
 kobox_linux_resident_ensure_free(free_before + 1);
 assert(calls==old+1 && supply_cursor==334 && nr_free_pages()==free_before+1);
 model_cache_frees=false;
 old=calls;
 kobox_linux_resident_ensure_free(free_before + 300);
 assert(supply_cursor==633 && nr_free_pages()==free_before+300 && calls==old+2);
 kobox_linux_resident_ensure_free(free_before + 300);
 assert(calls==old+2);
 /* A burst may exhaust the initial pool before the periodic worker runs. */
 unsigned long reclaimed=0;
 model_zone.free=0;
 assert(model_oom_notifier->notifier_call(model_oom_notifier,0,&reclaimed)==NOTIFY_OK);
 assert(reclaimed==256 && supply_cursor==889);
 model_zone.free=0;supply_run(NULL);
 assert(supply_cursor==1025 && model_total==1025); /* final short batch */
 /* Restore accurate free counter after the simulated low watermark. */
 model_zone.free=0;for(unsigned i=0;i<1025;i++)model_zone.free+=model_pages[i].free;
 long total=model_total;
 assert(!kobox_linux_pressure_start(wake,NULL));
 assert(!kobox_linux_pressure_submit(8,100*NSEC_PER_MSEC));pressure_run(NULL);
 assert(pressure_result.reported_ok_pages==8 && notifications==1);
 assert(model_total==total-8 && !list_empty(&balloon));
 for(struct list_head *p=balloon.next;p!=&balloon;p=p->next){struct page *pg=(void *)((char *)p - offsetof(struct page,lru));assert(!pg->resident && !pg->free);}
 jiffies+=5000;supply_warm=true;fail_pfn=0;
 supply_run(NULL);assert(model_total==total-8 && !list_empty(&balloon));
 jiffies+=5000;fail_pfn=3;supply_warm=true;
 supply_run(NULL);assert(model_total==total-5 && !list_empty(&balloon));
 jiffies+=5000;fail_pfn=2048;supply_warm=true;
 supply_run(NULL);assert(model_total==total && list_empty(&balloon));
 /* Busy shared page stays held, and only a later populate can release it. */
 discard_error=-2;assert(balloon_inflate(1)==0 && model_total==total-1);
 discard_error=0;jiffies+=5000;kobox_linux_resident_ensure_free(total);
 assert(model_total==total && list_empty(&balloon));
 discard_error=-3;assert(balloon_inflate(8)==0 && model_total==total-1);
 discard_error=0;jiffies+=5000;supply_warm=true;supply_run(NULL);
 assert(model_total==total && list_empty(&balloon));
 /* Spare remains resident even if native requests more. Driver-held DMA
  * pages do not appear in the mock free set and cannot enter balloon. */
 long actual_free=model_zone.free;
 model_zone.free=low_wmark_pages(&model_zone)+KOBOX_RESIDENT_BATCH-1;
 unsigned before_discard=calls;
 assert(!balloon_inflate(1024) && list_empty(&balloon));
 assert(calls==before_discard && model_total==total);
 model_zone.free=actual_free;
 /* Idle trimming waits after growth, retains a free reserve, and never
  * publishes a partially populated block, even after partial discard. */
 jiffies=last_supply;
 trim_idle_locked();
 assert(held_pages==0);
 jiffies+=5*HZ;
 unsigned previous_discards=discards;
 discard_ms=2;
 discard_error=-2;
 trim_idle_locked();
 assert(discards==previous_discards+1); /* A slow discard yields to normal work. */
 discard_ms=0;
 assert(held_pages>=KOBOX_RESIDENT_BATCH && model_total==total-(long)held_pages);
 struct page *head=list_first_entry(&balloon,struct page,lru);
 unsigned first_count=1U << page_private(head);
 assert(!head->resident && head[first_count-1].resident);
 u64 held_before=held_pages;
 fail_pfn=page_to_pfn(head)+1;
 assert(supply_batch_locked(2)==1 && head->free && !head[1].free);
 assert(held_pages==held_before-1);
 discard_error=0;
 fail_pfn=2048;
 jiffies+=5*HZ;
 kobox_linux_resident_ensure_free(actual_free);
 assert(list_empty(&balloon));
 jiffies+=5*HZ;
 trim_idle_locked();
 assert(held_pages && nr_free_pages()>=initial_free+KOBOX_RESIDENT_BATCH);
 kobox_linux_resident_ensure_free(actual_free);
 assert(held_pages==0 && model_total==total && nr_free_pages()==(unsigned long)actual_free);
 /* Fatal MAP/INVALID are never interpreted as resource exhaustion. */
 uint64_t cursor=1025;fail_pfn=0;native_error=-4;
 assert(kobox_resident_supply(&m,&cursor,1026,resident_populate,resident_publish)==-4);
 assert(cursor==1025 && model_pages[1025].reserved);
 assert(!kobox_linux_resident_test_start() && resident_probe_work.delay==20000);
 long free_before_probe=model_zone.free;
 resident_probe_run(NULL);assert(!list_empty(&resident_probe_pages) && model_total==total);
 resident_probe_failed=true;resident_probe_run(NULL);
 assert(list_empty(&resident_probe_pages) && model_zone.free==free_before_probe);
 puts("resident: reserved/publication, batch tail, partial ALLOC, cooldown, pressure balloon, failed/successful deflate, busy/fatal PASS");
}
