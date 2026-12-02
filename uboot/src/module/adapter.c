#include "module.h"
#include "native_bindings.h"
#include "rescue_protocol.h"
#include "sha256.h"

extern uint8_t __module_start[],__module_end[],__bss_start[],__bss_end[];
struct rescue_manifest module_manifest __attribute__((section(".contract"),used))={
    .magic=RESCUE_MANIFEST_MAGIC,.version=1,.size=sizeof(struct rescue_manifest)
};
struct rescue_report module_report;
static struct rescue_state core;
static uint8_t tx_frame[1536] __attribute__((aligned(64)));
static uint8_t saved_code[16];
typedef int (*void_int_fn)(void);
typedef unsigned long (*timer_fn)(unsigned long);
typedef void (*puts_fn)(const char *);
typedef int (*command_fn)(void *,int,int,char *const []);

static void cp(uint8_t *d,const uint8_t *s,uint32_t n) { while(n--) *d++=*s++; }
static void clear(uint8_t *d,uint32_t n) { while(n--) *d++=0; }
static int eq(const uint8_t *a,const uint8_t *b,uint32_t n) { while(n--) if(*a++!=*b++) return 0;return 1; }
static int str_eq(const char *a,const char *b) { uint32_t i;for(i=0;i<64;i++){if(a[i]!=b[i])return 0;if(!a[i])return 1;}return 0; }
static uint64_t gd(void) { uint64_t p;__asm__ volatile("mov %0, x18":"=r"(p));return p; }
static uint64_t native(uint32_t o) { return module_manifest.boot_base+o; }
static void say(const char *s) { ((puts_fn)(uintptr_t)native(NATIVE_PUTS))(s); }
static uint32_t now(void) { return (uint32_t)((timer_fn)(uintptr_t)native(NATIVE_GET_TIMER))(0); }
static int overlap(uint64_t a,uint64_t b,uint64_t c,uint64_t d) { return a<d && c<b; }
static int ram(uint64_t p,uint64_t n) {
    return n && p>=module_manifest.dram_start && p<module_manifest.dram_end && n<=module_manifest.dram_end-p;
}
static void data_clean(uint64_t a,uint64_t n) {
    uint64_t ctr,line,end=a+n;__asm__ volatile("mrs %0, ctr_el0":"=r"(ctr));line=4ull<<((ctr>>16)&15);
    for(a&=~(line-1);a<end;a+=line) __asm__ volatile("dc cvac, %0"::"r"(a):"memory");
    __asm__ volatile("dsb sy":::"memory");
}
static void code_sync(uint64_t a,uint64_t n) {
    uint64_t ctr,line,p,end=a+n;data_clean(a,n);__asm__ volatile("mrs %0, ctr_el0":"=r"(ctr));line=4ull<<(ctr&15);
    for(p=a&~(line-1);p<end;p+=line) __asm__ volatile("ic ivau, %0"::"r"(p):"memory");
    __asm__ volatile("dsb sy; isb":::"memory");
}
static int pins_ok(void) {
    uint32_t i,j,position=0;SHA256_CTX c;uint8_t hash[32],canonical[8];
    if(!ram(module_manifest.boot_base,NATIVE_TEXT_SIZE))return 0;
    sha256_init(&c);
    for(i=0;i<sizeof(text_relocations)/sizeof(text_relocations[0]);i++){
        uint32_t offset=text_relocations[i].offset;uint64_t current=0;
        if(offset<position || offset+8>NATIVE_TEXT_SIZE)return 0;
        for(j=0;j<8;j++)current|=(uint64_t)*(uint8_t *)(uintptr_t)(module_manifest.boot_base+offset+j)<<(j*8);
        if(current!=(uint64_t)text_relocations[i].value+module_manifest.boot_base-0x84000000ull)return 0;
        sha256_update(&c,(const uint8_t *)(uintptr_t)(module_manifest.boot_base+position),offset-position);
        for(j=0;j<8;j++)canonical[j]=(uint8_t)((uint64_t)text_relocations[i].value>>(j*8));
        sha256_update(&c,canonical,8);position=offset+8;
    }
    sha256_update(&c,(const uint8_t *)(uintptr_t)(module_manifest.boot_base+position),NATIVE_TEXT_SIZE-position);sha256_final(&c,hash);
    if(!eq(hash,native_text_sha256,32))return 0;
    for(i=0;i<sizeof(native_pins)/sizeof(native_pins[0]);i++)
        if(!ram(native(native_pins[i].offset),16)||!eq((const uint8_t *)(uintptr_t)native(native_pins[i].offset),native_pins[i].bytes,16))return 0;
    return 1;
}
static int manifest_ok(void) {
    uint32_t i;int owns=0;uint64_t start=(uint64_t)(uintptr_t)__module_start,end=(uint64_t)(uintptr_t)__module_end;
    uint64_t load=module_manifest.load_address,cap=module_manifest.load_capacity,g=gd();
    if(module_manifest.magic!=RESCUE_MANIFEST_MAGIC || module_manifest.version!=1 || module_manifest.size!=sizeof(module_manifest)
        || (module_manifest.guards&REQUIRED_GUARDS)!=REQUIRED_GUARDS || !module_manifest.boot_nonce
        || module_manifest.module_base!=start || !ram(start,end-start) || !ram(load,cap) || !ram(g,0x200)
        || (g&7) || (load&63) || cap>64u*1024u*1024u || !cap || module_manifest.reserved_count>8
        || !ram(native(NATIVE_DEVICE_SLOT),8) || module_manifest.service_timeout_ms<1000 || module_manifest.service_timeout_ms>600000)
        return 0;
    if(overlap(load,load+cap,start,end) || start<module_manifest.dram_start+0x4000000ull
        || load<module_manifest.dram_start+0x4000000ull) return 0;
    if(overlap(start,end,module_manifest.boot_base,module_manifest.dram_end)
        || overlap(load,load+cap,module_manifest.boot_base,module_manifest.dram_end)) return 0;
    if(module_manifest.heap_owned){
        uint64_t a=module_manifest.allocation_base,n=module_manifest.allocation_bytes;
        uint64_t low=*(uint64_t *)(uintptr_t)native(0xe4f48),high=*(uint64_t *)(uintptr_t)native(0xe4f38);
        owns=module_manifest.heap_owned==1 && ram(a,n) && low<high && a>=low && a<high && n<=high-a && a<=start && end<=a+n;
        if(!owns)return 0;
    }
    for(i=0;i<module_manifest.reserved_count;i++) {
        struct interval r=module_manifest.reserved[i];
        if(r.start>=r.end || !ram(r.start,r.end-r.start) || (!owns && overlap(start,end,r.start,r.end)) || overlap(load,load+cap,r.start,r.end))return 0;
    }
    for(i=0;i<32;i++) if(module_manifest.expected_sha256[i])break;
    if(i==32 || (module_manifest.peer_mac[0]&1)
        || (module_manifest.return_handler && module_manifest.return_handler!=0x840f8000ull))return 0;
    for(i=0;i<6;i++) if(module_manifest.peer_mac[i])break;
    return i!=6 && pins_ok();
}
static uint64_t device(void) { return *(volatile uint64_t *)(uintptr_t)native(NATIVE_DEVICE_SLOT); }
static int device_ok(void) {
    uint64_t d=device(),a,b,c,e;
    if(!ram(d,0x60)||!eq((const uint8_t *)(uintptr_t)d,(const uint8_t *)"eth0",5)
        ||!eq((const uint8_t *)(uintptr_t)(d+0x14),module_manifest.server_mac,6))return 0;
    a=*(uint64_t *)(uintptr_t)(d+0x30);b=*(uint64_t *)(uintptr_t)(d+0x38);
    c=*(uint64_t *)(uintptr_t)(d+0x40);e=*(uint64_t *)(uintptr_t)(d+0x48);
    return (a==native(0x2a744)&&b==native(0x2ac1c)&&c==native(0x2a86c)&&e==native(0x2a784))
        || (a==native(0x2480c)&&b==native(0x24620)&&c==native(0x24bec)&&e==native(0x24864));
}
static void restore_code(void) {
    if(module_report.code_hooked){cp((uint8_t *)(uintptr_t)native(NATIVE_PACKET_PROCESS),saved_code,16);
        code_sync(native(NATIVE_PACKET_PROCESS),16);module_report.code_hooked=0;module_report.original_instruction_restored=1;}
}
static void install_packet_hook(void) {
    uint8_t *p=(uint8_t *)(uintptr_t)native(NATIVE_PACKET_PROCESS);
    cp(saved_code,p,16);*(uint32_t *)p=0x58000050u;*(uint32_t *)(p+4)=0xd61f0200u;
    *(uint64_t *)(p+8)=(uint64_t)(uintptr_t)module_packet_hook;code_sync((uint64_t)(uintptr_t)p,16);module_report.code_hooked=1;
}
static int tx(void *unused,const uint8_t *p,uint32_t n) {
    int rc;typedef int (*send_fn)(void *,int);(void)unused;
    if(n>sizeof(tx_frame))return -1;cp(tx_frame,p,n);data_clean((uint64_t)(uintptr_t)tx_frame,n);
    rc=((send_fn)(uintptr_t)native(NATIVE_ETH_SEND))(tx_frame,(int)n);return rc;
}
void module_packet_hook(uint8_t *p,uint32_t n) {
    if(module_report.running && n>=14 && eq(p+6,module_manifest.peer_mac,6))rescue_receive(&core,p,n,now());
}
static void digest_report(void) {
    SHA256_CTX ctx;char out[82];uint32_t i;static const char digits[]="0123456789abcdef";
    sha256_init(&ctx);sha256_update(&ctx,(const uint8_t *)(uintptr_t)module_manifest.load_address,module_report.received);
    sha256_final(&ctx,module_report.sha256);module_report.sha_ok=eq(module_report.sha256,module_manifest.expected_sha256,32);
    module_report.fit_ok=module_report.sha_ok && fit_validate((const uint8_t *)(uintptr_t)module_manifest.load_address,module_report.received);
    cp((uint8_t *)out,(const uint8_t *)"RAM SHA256=",11);
    for(i=0;i<32;i++){out[11+i*2]=digits[module_report.sha256[i]>>4];out[12+i*2]=digits[module_report.sha256[i]&15];}
    out[75]='\n';out[76]=0;say(out);
    say(module_report.fit_ok?"RAM SHA256/FORMAT OK; native bootm start verification required before explicit boot.\n":"RAM IMAGE REJECTED; do not boot.\n");
}
static int service(void) {
    struct rescue_config c;uint32_t started,t;int rc;
    if(!manifest_ok()||!device_ok())return -10;
    clear((uint8_t *)&c,sizeof(c));cp(c.mac,module_manifest.server_mac,6);cp(c.ip,module_manifest.ip,4);
    cp(c.mask,module_manifest.mask,4);cp(c.client_ip,module_manifest.client_ip,4);
    c.ram=(uint8_t *)(uintptr_t)module_manifest.load_address;c.ram_capacity=module_manifest.load_capacity;c.tx=tx;
    if(rescue_init(&core,&c))return -11;
    module_report.received=module_report.sha_ok=module_report.fit_ok=0;module_report.original_instruction_restored=0;
    ((void_int_fn)(uintptr_t)native(NATIVE_NET_INIT))();
    rc=((void_int_fn)(uintptr_t)native(NATIVE_ETH_INIT))();
    if(rc<0 || !device_ok()){
        ((void_int_fn)(uintptr_t)native(NATIVE_ETH_HALT))();
        module_report.error=rc<0?rc:-14;return module_report.error;
    }
    install_packet_hook();module_report.running=1;started=now();say("RAM DHCP/ARP/TFTP active; Ctrl-C exits.\n");
    rc=-12;
    while(1) {
        int r=((void_int_fn)(uintptr_t)native(NATIVE_ETH_RX))();t=now();rescue_tick(&core,t);
        if(r<0 && r!=-11){rc=r;break;}
        if(core.last_tx_error<0){rc=core.last_tx_error;break;}
        if(core.transfer==RESCUE_COMPLETE){rc=0;break;}
        if(((void_int_fn)(uintptr_t)native(NATIVE_CTRL_C))()){rc=-4;break;}
        if(t-started>=module_manifest.service_timeout_ms){rc=-110;break;}
    }
    module_report.running=0;restore_code();((void_int_fn)(uintptr_t)native(NATIVE_ETH_HALT))();module_report.error=rc;
    if(!rc){module_report.received=core.received;data_clean(module_manifest.load_address,core.received);digest_report();if(!module_report.fit_ok)rc=-13;}
    module_report.error=rc;return rc;
}
int module_install(void *command,int flags,int argc,char *const argv[]) {
    uint64_t table=native(NATIVE_CMD_TABLE);(void)flags;(void)argc;(void)argv;
    if((uint64_t)(uintptr_t)command!=table || !manifest_ok())return -20;
    if(*(uint64_t *)(uintptr_t)(table+0x18)!=(uint64_t)(uintptr_t)module_install)return -21;
    clear(__bss_start,(uint32_t)(__bss_end-__bss_start));
    *(volatile uint64_t *)(uintptr_t)(table+0x18)=(uint64_t)(uintptr_t)module_command;
    data_clean(table+0x18,8);module_report.installed=1;say("RAM rescue installed. Use netdebug ramrescue; netdebug uninstall restores.\n");return 0;
}
int module_command(void *command,int flags,int argc,char *const argv[]) {
    if(argc==2 && str_eq(argv[1],"ramrescue"))return service();
    if(argc==2 && str_eq(argv[1],"uninstall")) {
        if(module_report.running)return -30;restore_code();
        *(volatile uint64_t *)(uintptr_t)(native(NATIVE_CMD_TABLE)+0x18)=module_manifest.return_handler?
            module_manifest.return_handler:native(NATIVE_NETDEBUG);
        data_clean(native(NATIVE_CMD_TABLE)+0x18,8);module_report.installed=0;say("RAM rescue uninstalled.\n");return 0;
    }
    return ((command_fn)(uintptr_t)native(NATIVE_NETDEBUG))(command,flags,argc,argv);
}
static int digit(char c){if(c>='0'&&c<='9')return c-'0';if(c>='a'&&c<='f')return c-'a'+10;if(c>='A'&&c<='F')return c-'A'+10;return -1;}
int module_frontend(void *command,int flags,int argc,char *const argv[]){
    typedef char *(*getenv_fn)(const char *);getenv_fn get=(getenv_fn)(uintptr_t)native(0xb5b8);
    if(argc==2 && str_eq(argv[1],"ramrescue")){
        const char *guard=get("ramguard"),*hash=get("ramsha"),*peer=get("rampeer");uint32_t i;uint64_t d=device();
        if(!guard||!str_eq(guard,"15")||!hash||!peer||!ram(d,0x60))return -40;
        for(i=0;i<64;i++)if(!hash[i]||digit(hash[i])<0)return -41;
        if(hash[64])return -41;
        for(i=0;i<32;i++)module_manifest.expected_sha256[i]=(uint8_t)((digit(hash[i*2])<<4)|digit(hash[i*2+1]));
        for(i=0;i<17;i++)if(!peer[i])return -42;
        for(i=0;i<6;i++){
            int a=digit(peer[i*3]),b=digit(peer[i*3+1]);if(a<0||b<0)return -42;
            if(i<5 && peer[i*3+2]!=':' && peer[i*3+2]!='-')return -42;
            module_manifest.peer_mac[i]=(uint8_t)((a<<4)|b);
        }
        if(peer[17])return -42;
        cp(module_manifest.server_mac,(const uint8_t *)(uintptr_t)(d+0x14),6);
        module_manifest.guards=15;module_manifest.boot_nonce=now()|1u;
    }
    return module_command(command,flags,argc,argv);
}
