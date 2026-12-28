#include "v2.h"
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <ctype.h>
#include <inttypes.h>
static int s16(const unsigned char *p){
    unsigned v=p[0]|(unsigned)p[1]<<8;
    return v>=32768?(int)v-65536:(int)v;
}
int compare_bytes(const unsigned char *got,const unsigned char *ref,size_t n,int iq,FILE *f){
    size_t first=n,mismatches=0;
    unsigned maxi=0,maxq=0;
    for(size_t i=0;i<n;i++)if(got[i]!=ref[i]){
        if(first==n)first=i;
        mismatches++;
    }
    if(iq)for(size_t i=0;i+3<n;i+=4){
        int di=s16(got+i)-s16(ref+i),dq=s16(got+i+2)-s16(ref+i+2);
        unsigned ai=(unsigned)abs(di),aq=(unsigned)abs(dq);
        if(ai>maxi)maxi=ai;
        if(aq>maxq)maxq=aq;
    }
    if(f){
        fprintf(f,"{\"event\":\"comparison\",\"bit_exact\":%s,\"bytes\":%zu,\"mismatching_bytes\":%zu,\"first_byte\":",first==n?"true":"false",n,mismatches);
        if(first==n)fputs("null",f);
        else fprintf(f,"%zu,\"got_byte\":%u,\"reference_byte\":%u",first,got[first],ref[first]);
        if(iq){
            fprintf(f,",\"max_i_error\":%u,\"max_q_error\":%u",maxi,maxq);
            if(first<n){
                size_t k=first/4;
                fprintf(f,",\"first_iq_sample\":%zu,\"got_iq\":[%d,%d],\"reference_iq\":[%d,%d]",k,s16(got+4*k),s16(got+4*k+2),s16(ref+4*k),s16(ref+4*k+2));
            }
        }
        fputs("}\n",f);
        fflush(f);
    }
    return first==n?0:-1;
}
