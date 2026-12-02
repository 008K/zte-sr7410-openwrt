/* Optional cold-boot extension initialization; network is NOT started here. */
#include "bindings.h"
#include "../module-v3/module.h"
#include "../module-v3/sha256.h"
extern uint8_t __bootstrap_start[];
static void cp(uint8_t *d,const uint8_t *s,uint32_t n){while(n--)*d++=*s++;}
static int eq(const uint8_t *a,const uint8_t *b,uint32_t n){while(n--)if(*a++!=*b++)return 0;return 1;}
static uint64_t gd(void){uint64_t p;__asm__ volatile("mov %0,x18":"=r"(p));return p;}
static void sync(uint64_t a,uint64_t n){
    uint64_t ctr,line,p,end=a+n;__asm__ volatile("mrs %0,ctr_el0":"=r"(ctr));line=4ull<<((ctr>>16)&15);
    for(p=a&~(line-1);p<end;p+=line)__asm__ volatile("dc cvac,%0"::"r"(p):"memory");
    __asm__ volatile("dsb sy":::"memory");line=4ull<<(ctr&15);
    for(p=a&~(line-1);p<end;p+=line)__asm__ volatile("ic ivau,%0"::"r"(p):"memory");
    __asm__ volatile("dsb sy;isb":::"memory");
}
static int address(uint64_t p,uint64_t n){return p>=0xa0000000ull && p<0xc0000000ull && n<=0xc0000000ull-p;}
int prefix_boot(void){
    uint64_t g=gd(),base,bd,low,high,raw,aligned;uint8_t hash[32];SHA256_CTX ctx;
    typedef int (*loop_fn)(void);typedef void *(*malloc_fn)(unsigned long);typedef void (*free_fn)(void *);
    typedef void (*hash_init_fn)(SHA256_CTX *);typedef void (*hash_update_fn)(SHA256_CTX *,const BYTE *,size_t);
    typedef void (*hash_final_fn)(SHA256_CTX *,BYTE *);
    struct rescue_manifest *m;struct rescue_report *report;
    if(!address(g,0x200))return 0;
    base=*(uint64_t *)(uintptr_t)(g+0x70);
    if(!address(base,0x2f0000) || *(uint64_t *)(uintptr_t)(g+0x98)!=base-0x84000000ull)return 0;
    /* Always restore the native boot loop before optional work can fail. */
    cp((uint8_t *)(uintptr_t)(base+LOOP_OFFSET),original_loop,16);sync(base+LOOP_OFFSET,16);
    bd=*(uint64_t *)(uintptr_t)g;
    if(!address(bd,0x88) || *(uint64_t *)(uintptr_t)(bd+0x78)!=0x80000000ull
        || *(uint64_t *)(uintptr_t)(bd+0x80)!=0x40000000ull)goto resume;
    low=*(uint64_t *)(uintptr_t)(base+0xe4f48);high=*(uint64_t *)(uintptr_t)(base+0xe4f38);
    if(!address(low,1)||high!=base||low>=high||BLOB_SIZE>32768)goto resume;
    ((hash_init_fn)(uintptr_t)(BLOB_SOURCE+OFF_SHA256_INIT))(&ctx);
    ((hash_update_fn)(uintptr_t)(BLOB_SOURCE+OFF_SHA256_UPDATE))(&ctx,(const BYTE *)(uintptr_t)BLOB_SOURCE,BLOB_SIZE);
    ((hash_final_fn)(uintptr_t)(BLOB_SOURCE+OFF_SHA256_FINAL))(&ctx,hash);
    if(!eq(hash,expected_blob_hash,32))goto resume;
    raw=(uint64_t)(uintptr_t)((malloc_fn)(uintptr_t)(base+0x105a8))(BLOB_SIZE+4095u);
    if(!raw)goto resume;
    aligned=(raw+4095)&~4095ull;
    if(raw<low||raw>=high){
        ((free_fn)(uintptr_t)(base+0x10374))((void *)(uintptr_t)raw);goto resume;
    }
    if(BLOB_SIZE+4095u>high-raw||aligned<raw||aligned+BLOB_SIZE>raw+BLOB_SIZE+4095u){
        ((free_fn)(uintptr_t)(base+0x10374))((void *)(uintptr_t)raw);goto resume;
    }
    cp((uint8_t *)(uintptr_t)aligned,(const uint8_t *)(uintptr_t)BLOB_SOURCE,BLOB_SIZE);
    m=(struct rescue_manifest *)(uintptr_t)(aligned+OFF_MODULE_MANIFEST);
    m->boot_base=base;m->module_base=aligned;m->dram_start=0x80000000ull;m->dram_end=0xc0000000ull;
    m->load_address=0x90000000ull;m->load_capacity=64u*1024u*1024u;m->service_timeout_ms=600000;
    m->reserved_count=1;m->reserved[0].start=low;m->reserved[0].end=0xc0000000ull;
    m->heap_owned=1;m->allocation_base=raw;m->allocation_bytes=BLOB_SIZE+4095u;
    m->return_handler=0;m->guards=0;m->boot_nonce=0;
    m->ip[0]=192;m->ip[1]=168;m->ip[2]=77;m->ip[3]=1;
    m->mask[0]=255;m->mask[1]=255;m->mask[2]=255;m->mask[3]=0;
    m->client_ip[0]=192;m->client_ip[1]=168;m->client_ip[2]=77;m->client_ip[3]=2;
    report=(struct rescue_report *)(uintptr_t)(aligned+OFF_MODULE_REPORT);report->installed=1;
    sync(aligned,BLOB_SIZE);
    *(volatile uint64_t *)(uintptr_t)(base+0xcc688)=aligned+OFF_MODULE_FRONTEND;
    sync(base+0xcc688,8);
resume:
    return ((loop_fn)(uintptr_t)(base+LOOP_OFFSET))();
}
