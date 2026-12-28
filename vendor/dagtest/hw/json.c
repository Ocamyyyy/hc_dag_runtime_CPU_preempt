#include "v2.h"
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <ctype.h>
/* Small strict recursive parser; offsets refer to the immutable input text. */
typedef struct {
    Json *j;
    int at,depth;
}
Parser;
static void ws(Parser *p){
    while(isspace((unsigned char)p->j->s[p->at]))p->at++;
}
static int value(Parser *p);
static int token(Parser *p,char type){
    Json *j=p->j;
    if(j->n==j->cap){
        int cap=j->cap?j->cap*2:256;
        if(cap>131072)return -1;
        Jtok *t=realloc(j->t,(size_t)cap*sizeof *t);
        if(!t)return -1;
        j->t=t;
        j->cap=cap;
    }
    int k=j->n++;
    j->t[k]=(Jtok){
        p->at,0,0,0,type
    };
    return k;
}
static int string(Parser *p){
    int k=token(p,'s');
    if(k<0)return -1;
    p->at++;
    while(p->j->s[p->at]&&p->j->s[p->at]!='"'){
        unsigned char c=(unsigned char)p->j->s[p->at++];
        if(c<32)return -1;
        if(c=='\\'){
            char e=p->j->s[p->at++];
            if(!e)return -1;
            if(e=='u'){
                for(int i=0;i<4;i++)if(!isxdigit((unsigned char)p->j->s[p->at++]))return -1;
            }
            else if(!strchr("\"\\/bfnrt",e))return -1;
        }
    }
    if(p->j->s[p->at++]!='"')return -1;
    p->j->t[k].end=p->at;
    p->j->t[k].next=p->j->n;
    return k;
}
static int value(Parser *p){
    ws(p);
    if(++p->depth>64)return -1;
    char c=p->j->s[p->at];
    int k=-1;
    if(c=='"')k=string(p);
    else if(c=='{'||c=='['){
        k=token(p,c);
        if(k<0)return -1;
        p->at++;
        ws(p);
        char end=c=='{'?'}':']';
        if(p->j->s[p->at]!=end)for(;;){
            if(c=='{'){
                ws(p);
                if(p->j->s[p->at]!='"'||string(p)<0)return -1;
                ws(p);
                if(p->j->s[p->at++]!=':')return -1;
            }
            if(value(p)<0)return -1;
            p->j->t[k].count++;
            ws(p);
            char sep=p->j->s[p->at++];
            if(sep==end)break;
            if(sep!=',')return -1;
        }
        else p->at++;
        p->j->t[k].end=p->at;
        p->j->t[k].next=p->j->n;
        /* Reject duplicate object keys (even in metadata). */
        if(c=='{')for(int a=k+1;a<p->j->t[k].next;){
            for(int b=p->j->t[a+1].next;b<p->j->t[k].next;b=p->j->t[b+1].next){
                int al=p->j->t[a].end-p->j->t[a].start,bl=p->j->t[b].end-p->j->t[b].start;
                if(al==bl&&!memcmp(p->j->s+p->j->t[a].start,p->j->s+p->j->t[b].start,(size_t)al))return -1;
            }
            a=p->j->t[a+1].next;
        }
    }
    else{
        int start=p->at;
        k=token(p,'v');
        if(k<0)return -1;
        while(p->j->s[p->at]&&!isspace((unsigned char)p->j->s[p->at])&&!strchr(",]}",p->j->s[p->at]))p->at++;
        int n=p->at-start;
        if(n<=0)return -1;
        const char *s=p->j->s+start;
        int valid=(n==4&&(!strncmp(s,"true",4)||!strncmp(s,"null",4)))||(n==5&&!strncmp(s,"false",5));
        if(!valid){
            int at=0;
            if(s[at]=='-')at++;
            if(at>=n)return -1;
            if(s[at]=='0')at++;
            else{
                if(s[at]<'1'||s[at]>'9')return -1;
                while(at<n&&isdigit((unsigned char)s[at]))at++;
            }
            if(at<n&&s[at]=='.'){
                at++;
                int st=at;
                while(at<n&&isdigit((unsigned char)s[at]))at++;
                if(at==st)return -1;
            }
            if(at<n&&(s[at]=='e'||s[at]=='E')){
                at++;
                if(at<n&&(s[at]=='+'||s[at]=='-'))at++;
                int st=at;
                while(at<n&&isdigit((unsigned char)s[at]))at++;
                if(at==st)return -1;
            }
            if(at!=n)return -1;
        }
        p->j->t[k].end=p->at;
        p->j->t[k].next=p->j->n;
    }
    p->depth--;
    return k;
}
int json_parse(Json *j,const char *s){
    memset(j,0,sizeof *j);
    j->s=strdup(s);
    if(!j->s)return errorf("JSON allocation");
    Parser p={
        j,0,0
    };
    int k=value(&p);
    if(k<0){
        json_free(j);
        return errorf("malformed JSON at byte %d",p.at);
    }
    ws(&p);
    if(k!=0||j->s[p.at]){
        json_free(j);
        return errorf("malformed JSON at byte %d",p.at);
    }
    return 0;
}
int json_load(Json *j,const char *p){
    unsigned char *s;
    size_t n;
    if(file_read(p,&s,&n))return -1;
    if(n>4*1024*1024||memchr(s,0,n)){
        free(s);
        return errorf("JSON size/NUL invalid");
    }
    int r=json_parse(j,(char *)s);
    free(s);
    return r;
}
void json_free(Json *j){
    free(j->s);
    free(j->t);
    memset(j,0,sizeof *j);
}
int jget(const Json *j,int k,const char *name){
    if(k<0||k>=j->n||j->t[k].type!='{')return -1;
    size_t len=strlen(name);
    for(int i=k+1;i<j->t[k].next;i=j->t[i+1].next){
        Jtok t=j->t[i];
        if((size_t)(t.end-t.start-2)==len&&!memcmp(j->s+t.start+1,name,len))return i+1;
    }
    return -1;
}
int jat(const Json *j,int k,int index){
    if(k<0||k>=j->n||j->t[k].type!='['||index<0)return -1;
    int i=k+1;
    while(index--&&i<j->t[k].next)i=j->t[i].next;
    return i<j->t[k].next?i:-1;
}
int jstr(const Json *j,int k,char *b,size_t cap){
    if(k<0||k>=j->n||j->t[k].type!='s')return -1;
    size_t n=(size_t)(j->t[k].end-j->t[k].start-2);
    if(n>=cap||memchr(j->s+j->t[k].start+1,'\\',n))return -1;
    memcpy(b,j->s+j->t[k].start+1,n);
    b[n]=0;
    return 0;
}
int jint(const Json *j,int k,int64_t *v){
    if(k<0||k>=j->n||j->t[k].type!='v')return -1;
    char *e;
    errno=0;
    long long n=strtoll(j->s+j->t[k].start,&e,10);
    if(errno||e!=j->s+j->t[k].end)return -1;
    *v=n;
    return 0;
}
int jnum(const Json *j,int k,const char *name,int64_t *v){
    return jint(j,jget(j,k,name),v);
}
int jbool(const Json *j,int k){
    return k>=0&&j->t[k].type=='v'&&j->t[k].end-j->t[k].start==4&&!strncmp(j->s+j->t[k].start,"true",4);
}
