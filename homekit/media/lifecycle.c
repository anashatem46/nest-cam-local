#include "session.h"
#include <assert.h>
#include <stdio.h>
static void released(void *v) { ++*(unsigned *)v; }
int main(void) {
    unsigned freed=0;
    session_pool p={0};
    relay_client v={.mtu=1200,.pt=99,.synced=true};
    uint8_t x[16]={1},y[16]={2},z[16]={3};
    assert(!reserve(&p,0,x,0));
    for (unsigned i=0;i<10000;i++) {
        uint64_t t=i*100000ULL;
        stream_slot *a=reserve(&p,1,x,t),*b=reserve(&p,2,y,t);
        assert(a && b && !reserve(&p,3,z,t));
        assert(!activate(a,2,x,t,v,&freed,released));
        assert(!activate(a,1,y,t,v,&freed,released));
        assert(activate(a,1,x,t,v,&freed,released) && !a->video.synced);
        assert(!activate(a,1,x,t,v,&freed,released));
        assert(activate(b,2,y,t,v,&freed,released));
        assert(talk(&p,1,x,true) && !talk(&p,2,y,true));
        assert(!end_stream(&p,2,x) && !feedback(a,2,t));
        sweep(&p,1,t);
        assert(talk(&p,2,y,true) && feedback(b,2,t+1000));
        assert(!reserve(&p,3,y,t+1000));
        sweep(&p,0,t+30000);
        assert(b->playing);
        sweep(&p,0,t+31000);
        assert(!b->owner && !b->speaker && freed==2*(i+1));
        a=reserve(&p,1,x,t+32000);
        assert(!activate(a,1,x,t+42000,v,&freed,released));
        sweep(&p,0,t+42000);
        assert(reserve(&p,1,x,t+42001));
        assert(end_stream(&p,1,x) && !end_stream(&p,1,x));
    }
    printf("PASS 10000 cycles %u releases pool=%zu bytes\n",freed,sizeof p);
}
