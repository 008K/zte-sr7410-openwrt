#include "module.h"
static uint32_t read32(const uint8_t *p)
{ return ((uint32_t)p[0]<<24)|((uint32_t)p[1]<<16)|((uint32_t)p[2]<<8)|p[3]; }
static int word(const uint8_t *p, uint32_t n, const char *s)
{ uint32_t i=0; while(i<n && s[i] && p[i]==(uint8_t)s[i]) i++; return i<n && !p[i] && !s[i]; }
int fit_validate(const uint8_t *p, uint32_t received)
{
    uint32_t total,structure,strings,ss,ns,reserve,i,depth=0,images=0,configs=0,data=0;
    uint32_t in_images=0,in_configs=0,tag,n,k,name,ended=0,roots=0;
    if(received<40 || read32(p)!=0xd00dfeedu) return 0;
    total=read32(p+4); structure=read32(p+8); strings=read32(p+12); reserve=read32(p+16);
    ss=read32(p+36); ns=read32(p+32);
    if(total>received || total<56 || structure<40 || strings<40 || reserve<40 || (structure&3) || (reserve&7)
        || structure>total || strings>total || ss>total-structure || ns>total-strings
        || read32(p+20)<17 || read32(p+24)>17 || ss<4 || !ns) return 0;
    if(!(structure+ss<=strings || strings+ns<=structure)) return 0;
    i=reserve;
    while(i<=total-16) {
        if(!read32(p+i)&&!read32(p+i+4)&&!read32(p+i+8)&&!read32(p+i+12)) break;
        i+=16;
    }
    if(i>total-16 || !(i+16<=structure || structure+ss<=reserve)
        || !(i+16<=strings || strings+ns<=reserve)) return 0;
    i=0;
    while(i<=ss-4) {
        tag=read32(p+structure+i);i+=4;
        if(tag==1) {
            k=i; while(i<ss && p[structure+i]) i++;
            if(i==ss || i-k>255 || depth>=16) return 0;
            if(!depth && (i!=k || roots++)) return 0;
            if(depth==1 && word(p+structure+k,i-k+1,"images")) { images++;in_images=2; }
            if(depth==1 && word(p+structure+k,i-k+1,"configurations")) { configs++;in_configs=2; }
            depth++; i=(i+4)&~3u;
            if(i>ss) return 0;
        } else if(tag==2) {
            if(!depth) return 0;
            if(depth==in_images) in_images=0;
            if(depth==in_configs) in_configs=0;
            depth--;
        } else if(tag==3) {
            if(!depth || i>ss || ss-i<8) return 0;
            n=read32(p+structure+i);name=read32(p+structure+i+4);i+=8;
            if(n>ss-i || name>=ns) return 0;
            k=name;while(k<ns && p[strings+k]) k++;
            if(k==ns) return 0;
            if(in_images && depth>=3 && n && word(p+strings+name,ns-name,"data")) data++;
            if(in_images && (word(p+strings+name,ns-name,"data-offset")||word(p+strings+name,ns-name,"data-position"))) return 0;
            i=(i+n+3)&~3u;if(i>ss) return 0;
        } else if(tag==4) {
            continue;
        } else if(tag==9) {
            if(depth) return 0;
            ended=1;break;
        } else return 0;
    }
    return ended && images==1 && configs==1 && data>0;
}
