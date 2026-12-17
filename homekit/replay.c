/* Offline stdin/stdout test program. Never send this plaintext to a network. */
#include "media/relay.h"
#ifdef __arm__
/* Linux ARM EABI, no target libc/startup files needed for this fixture. */
static int transfer(int fd, void *buf, unsigned n) {
    register int a asm("r0")=fd;
    register void *b asm("r1")=buf;
    register unsigned c asm("r2")=n;
    register int call asm("r7")=fd ? 4 : 3;
    asm volatile("svc 0" : "+r"(a) : "r"(b),"r"(c),"r"(call) : "memory","cc");
    return a;
}
#else
#include <unistd.h>
static int transfer(int fd, void *buf, unsigned n) {
    return fd ? (int)write(fd,buf,n) : (int)read(fd,buf,n);
}
#endif
static int exact(int fd, uint8_t *p, unsigned n) {
    unsigned done=0;
    while (done<n) {
        int k=transfer(fd,p+done,n-done);
        if (k<=0) return k==0 && !done ? 0 : -1;
        done+=(unsigned)k;
    }
    return 1;
}
static bool packet(void *unused,uint8_t *p,size_t n) {
    (void)unused;
    uint8_t h[]={'$',0,n>>8,n};
    return exact(1,h,4)==1 && exact(1,p,n)==1;
}
static relay_source src;
static relay_client dst={.ssrc=22,.mtu=1024,.pt=99};
static int replay(void) {
    uint8_t h[4],buf[PACKET_LIMIT];
    bool emitted=false;
    for (;;) {
        int k=exact(0,h,4);
        if (!k) return emitted && src.discard ? 0 : 1;
        if (k<0 || h[0]!='$' || h[1]!=0) return 2;
        unsigned len=h[2]*256u+h[3];
        if (len>sizeof buf || exact(0,buf,len)!=1) return 3;
        relay_result state=relay_feed(&src,buf,len);
        if (state==LOST) return 4;
        if (state==READY && (dst.synced || (src.idr && src.nsps && src.npps))) {
            if (!relay_emit(&src,&dst,packet,0)) return 5;
            emitted=true;
        }
    }
}
#ifdef __arm__
__attribute__((noreturn)) void _start(void) {
    register int status asm("r0")=replay();
    register int call asm("r7")=1;
    asm volatile("svc 0" :: "r"(status),"r"(call) : "memory");
    __builtin_unreachable();
}
#else
int main(void) { return replay(); }
#endif
