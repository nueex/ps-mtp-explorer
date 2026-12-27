/*
 * PS MTP Explorer - FileMerger integration
 * Original Author: nueex
 * Copyright (C) 2026 nueex
 * SPDX-License-Identifier: GPL-3.0-or-later
 * GNU GPL version 3 or later; see LICENSE and LICENSING.md.
 * WITHOUT ANY WARRANTY; see LICENSE.
 *
 * See merge.h. File sizes and directory records are read through the native
 * PS4 fstat/dirent wire ABI (stat_abi.h, dirent_check.h) exactly like
 * file_store.c; the SDK musl struct stat does not match the kernel layout.
 * Compile with -DPSMTP_MERGE_PC to map the native stat fields from a host
 * struct stat for the PC unit tests.
 */
#define _GNU_SOURCE
#include "merge.h"
#include "stat_abi.h"
#include "psmtp/sha256.h"
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <dirent.h>
#ifdef PSMTP_MERGE_PC
#define PSMTP_MERGE_LOG_PATH "/tmp/merge_manager.log"
static int merge_stat(int fd,psmtp_native_stat *out) {
    struct stat host;memset(out,0,sizeof(*out));
    if(fstat(fd,&host)) return MTP_FILESYSTEM;
    out->st_mode=(uint16_t)host.st_mode;out->st_size=(int64_t)host.st_size;
    out->st_dev=(uint32_t)host.st_dev;out->st_ino=(uint32_t)host.st_ino;
    return 0;
}
static int merge_dirent_valid(const struct dirent *entry) {
    return strlen(entry->d_name)<sizeof(entry->d_name);
}
#else
#define PSMTP_MERGE_LOG_PATH "/data/merge_manager.log"
#include "dirent_check.h"
static int merge_stat(int fd,psmtp_native_stat *out) {
    union { psmtp_native_stat st; uint8_t padding[512]; } data;
    memset(&data,0,sizeof(data)); if(fstat(fd,(void *)&data.st)) return MTP_FILESYSTEM;
    *out=data.st; return 0;
}
#define merge_dirent_valid psmtp_dirent_valid
#endif
/* ---------------------------------------------------------------- helpers */
static void merge_event(FILE *log,const char *format,...);
void psmtp_merge_note(FILE *log,const char *format,...) {
    char line[512];va_list ap;
    va_start(ap,format);
    vsnprintf(line,sizeof(line),format,ap);
    va_end(ap);
    merge_event(log,"%s",line);
}
static const char *merge_algo_name(int algo) {return algo==PSMTP_MERGE_HASH_MD5?"MD5":"SHA-256";}
static void merge_hex(const uint8_t *digest,size_t n,char *out) {
    static const char *H="0123456789abcdef";size_t i;
    for(i=0;i<n;++i) {out[i*2]=H[digest[i]>>4];out[i*2+1]=H[digest[i]&15];}
    out[n*2]=0;
}
static int merge_is_space(int c) {return c==' '||c=='\t'||c=='\r'||c=='\n';}
static int merge_hex_val(char c) {
    if(c>='0' && c<='9') return c-'0';
    if(c>='a' && c<='f') return c-'a'+10;
    if(c>='A' && c<='F') return c-'A'+10;
    return -1;
}
static int merge_hex_parse(const char *hex,uint8_t *out,size_t max) {
    size_t n=0;int seen=0;uint8_t cur=0;const char *p;
    for(p=hex;*p;++p) {
        int v=merge_hex_val(*p);
        if(v<0) {
            /* separators are tolerated; any other character invalidates */
            if(merge_is_space((unsigned char)*p) || *p==':' || *p=='-' || *p==',') continue;
            return -1;
        }
        if(n>=max) return -1;
        cur=(uint8_t)((cur<<4)|(uint8_t)v);
        if(++seen==2) {out[n++]=cur;cur=0;seen=0;}
    }
    return seen?-1:(int)n;
}
static int merge_hex_equal(const char *a,const char *b) {
    uint8_t A[32],B[32];
    int na=merge_hex_parse(a,A,sizeof(A)),nb=merge_hex_parse(b,B,sizeof(B));
    return na==nb && na>0 && !memcmp(A,B,(size_t)na);
}
static void merge_trim(char *s) {
    size_t n;
    while(*s && merge_is_space((unsigned char)*s)) memmove(s,s+1,strlen(s));
    n=strlen(s);
    while(n && merge_is_space((unsigned char)s[n-1])) s[--n]=0;
}
static int merge_join(char *out,const char *parent,const char *name) {
    size_t a=strlen(parent),b=strlen(name);
    if(!b || strchr(name,'/') || !strcmp(name,".") || !strcmp(name,"..") || a+b+1>=PSMTP_MERGE_PATH) return MTP_LIMIT;
    memcpy(out,parent,a);
    if(a && out[a-1]=='/') --a;
    out[a]='/';memcpy(out+a+1,name,b+1);
    return 0;
}
static void merge_event(FILE *log,const char *format,...) {
    char line[512],stamp[32];time_t now;struct tm date;va_list ap;
    va_start(ap,format);
    vsnprintf(line,sizeof(line),format,ap);
    va_end(ap);
    now=time(NULL);
    if(localtime_r(&now,&date))
        strftime(stamp,sizeof(stamp),"%Y-%m-%d %H:%M:%S",&date);
    else strcpy(stamp,"0000-00-00 00:00:00");
    if(log) fprintf(log,"stage=merge %s\n",line);
    {FILE *f=fopen(PSMTP_MERGE_LOG_PATH,"a");
     if(f) {fprintf(f,"[%s] [MERGE] %s\n",stamp,line);fclose(f);}}
}
/* ------------------------------------------------------- natural ordering */
static int merge_digit(int c) {return c>='0' && c<='9';}
static int merge_nat_cmp(const char *a,const char *b) {
    for(;;) {
        if(!*a && !*b) return 0;
        if(merge_digit((unsigned char)*a) && merge_digit((unsigned char)*b)) {
            const char *pa=a,*pb=b,*ea,*eb;size_t la,lb;int c;
            while(*pa=='0') ++pa;
            while(*pb=='0') ++pb;
            ea=pa;while(merge_digit((unsigned char)*ea)) ++ea;
            eb=pb;while(merge_digit((unsigned char)*eb)) ++eb;
            la=(size_t)(ea-pa);lb=(size_t)(eb-pb);
            if(la!=lb) c=la<lb?-1:1;
            else c=strncmp(pa,pb,la);
            if(c) return c;
            a=ea;b=eb;continue;
        }
        if(*a!=*b) return (int)(unsigned char)*a-(int)(unsigned char)*b;
        if(!*a) return 0;
        ++a;++b;
    }
}
static int merge_part_compare(const void *x,const void *y) {
    const psmtp_merge_part *a=x,*b=y;
    return merge_nat_cmp(a->name,b->name);
}
static int merge_part_compare_bytes(const void *x,const void *y) {
    const psmtp_merge_part *a=x,*b=y;
    if(a->bytes!=b->bytes) return a->bytes<b->bytes?-1:1;
    return merge_nat_cmp(a->name,b->name);
}
static void merge_group_sort(psmtp_merge_group *g);
static int merge_suffix(const char *name,char *base,size_t basesz,uint64_t *index);
void psmtp_merge_group_sort(psmtp_merge_group *g) {merge_group_sort(g);}
int psmtp_merge_part_base(const char *name,char *base,size_t basesz,uint64_t *index) {
    return merge_suffix(name,base,basesz,index);
}
void psmtp_merge_order_bytes(psmtp_merge_group *g) {
    qsort(g->parts,g->count,sizeof(g->parts[0]),merge_part_compare_bytes);
}
/* ------------------------------------------------------- suffix detection */
static int merge_suffix(const char *name,char *base,size_t basesz,uint64_t *index) {
    size_t len=strlen(name),i=len,w,word,k;char low[8];
    if(len<4 || len>=192) return 0;
    while(i>0 && merge_digit((unsigned char)name[i-1])) --i;
    if(i==len || len-i>9) return 0;
    w=i;
    while(w>0 && ((name[w-1]>='a' && name[w-1]<='z') || (name[w-1]>='A' && name[w-1]<='Z'))) --w;
    word=i-w;
    if(word>=sizeof(low)) return 0;
    if(word) {
        for(k=0;k<word;++k) low[k]=(char)(name[w+k]>='A'&&name[w+k]<='Z'?name[w+k]-'A'+'a':name[w+k]);
        low[word]=0;
        if(strcmp(low,"part") && strcmp(low,"split")) return 0;
    } else if(!w) return 0;
    if(!w || (name[w-1]!='.' && name[w-1]!='_' && name[w-1]!='-')) return 0;
    if(w-1>=basesz) return 0;
    memcpy(base,name,w-1);base[w-1]=0;
    *index=(uint64_t)strtoull(name+i,NULL,10);
    return 1;
}
/* ---------------------------------------------------------------- scanning */
static void merge_group_sort(psmtp_merge_group *g) {
    size_t i,ordered=1;
    for(i=0;i<g->count;++i) if(!g->parts[i].ordered) ordered=0;
    if(ordered && g->count>1) {
        size_t j;
        for(i=1;i<g->count;++i) { /* insertion sort by part index */
            psmtp_merge_part key=g->parts[i];
            for(j=i;j>0 && g->parts[j-1].index>key.index;--j) g->parts[j]=g->parts[j-1];
            g->parts[j]=key;
        }
    } else qsort(g->parts,g->count,sizeof(g->parts[0]),merge_part_compare);
}
static int merge_group_slot(psmtp_merge_scan *out,const char *base) {
    size_t i;
    for(i=0;i<out->count;++i)
        if(!strcmp(out->groups[i].base,base)) return (int)i;
    if(out->count>=PSMTP_MERGE_MAX_GROUPS) {out->truncated=1;return -1;}
    strcpy(out->groups[out->count].base,base);
    return (int)out->count++;
}
int psmtp_merge_find(const char *dir,psmtp_merge_scan *out,FILE *log) {
    DIR *d;struct dirent *entry;
    memset(out,0,sizeof(*out));
    d=opendir(dir);
    if(!d) return MTP_FILESYSTEM;
    for(;;) {
        char child[PSMTP_MERGE_PATH],base[PSMTP_MERGE_PATH];
        psmtp_native_stat st;int fd,slot;uint64_t index=0;int found;
        psmtp_merge_group *group;
        errno=0;entry=readdir(d);
        if(!entry) break;
        if(!merge_dirent_valid(entry)) {closedir(d);return MTP_FILESYSTEM;}
        if(!strcmp(entry->d_name,".") || !strcmp(entry->d_name,"..")) continue;
        if(entry->d_type && entry->d_type!=4 && entry->d_type!=8) continue;
        /* hidden files and hash sidecars are metadata, not parts */
        if(entry->d_name[0]=='.') continue;
        {size_t n=strlen(entry->d_name);
         if((n>7 && !strcasecmp(entry->d_name+n-7,".sha256")) ||
            (n>4 && !strcasecmp(entry->d_name+n-4,".md5")) ||
            !strcasecmp(entry->d_name,"sha256sums") || !strcasecmp(entry->d_name,"md5sums")) continue;}
        found=merge_suffix(entry->d_name,base,sizeof(base),&index);
        if(found && !base[0]) found=0;
        if(merge_join(child,dir,entry->d_name)) continue;
        fd=open(child,O_RDONLY|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC);
        if(fd<0) continue;
        if(merge_stat(fd,&st) || close(fd)) continue;
        if(!S_ISREG(st.st_mode) || st.st_size<0) continue;
        slot=merge_group_slot(out,found?base:entry->d_name);
        if(slot<0) break;
        group=&out->groups[slot];
        if(!group->dir[0]) strcpy(group->dir,dir);
        if(group->count>=PSMTP_MERGE_MAX_PARTS) {out->truncated=1;continue;}
        {psmtp_merge_part *part=&group->parts[group->count++];
         strcpy(part->name,entry->d_name);strcpy(part->path,child);
         part->bytes=(uint64_t)st.st_size;
         part->index=found?index:0;part->ordered=found;
         group->total+=part->bytes;}
    }
    closedir(d);
    {size_t i,j; /* groups with more parts first, ties by base name */
     for(i=1;i<out->count;++i) {
         psmtp_merge_group key=out->groups[i];
         for(j=i;j>0 && (out->groups[j-1].count<key.count ||
             (out->groups[j-1].count==key.count && strcmp(out->groups[j-1].base,key.base)>0));--j)
             out->groups[j]=out->groups[j-1];
         out->groups[j]=key;
     }}
    {size_t i;for(i=0;i<out->count;++i) merge_group_sort(&out->groups[i]);}
    if(log) fprintf(log,"stage=merge-scan dir=%s groups=%zu truncated=%d\n",dir,out->count,out->truncated);
    merge_event(log,"scan: dir=%s groups=%zu",dir,out->count);
    return 0;
}
/* ---------------------------------------------------------------- sidecar */
int psmtp_merge_output(const psmtp_merge_group *g,char *out,size_t outsz) {
    char base[PSMTP_MERGE_PATH];size_t n;
    snprintf(base,sizeof(base),"%s",g->base[0]?g->base:"merged");
    n=strlen(base);
    if(n<4 || strcasecmp(base+n-4,".pkg")) snprintf(base+n,sizeof(base)-n,".pkg");
    if(snprintf(out,outsz,"%s/%s",g->dir,base) >= (int)outsz) return MTP_LIMIT;
    return 0;
}
static int merge_read_sidecar(const char *path,const char *target,char *hex,size_t hexsz) {
    char buf[4096];int fd;ssize_t n;
    fd=open(path,O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
    if(fd<0) return 0;
    n=read(fd,buf,sizeof(buf)-1);
    close(fd);
    if(n<=0) return 0;
    buf[n]=0;
    {char *p=buf,*sp=strchr(buf,' ');
     while(*p && merge_is_space((unsigned char)*p)) ++p;
     if(sp) {
         /* sha256sums/md5sums format: "<hex> *<name>" - pick the line that
          * names the expected output; fall back to the first line. */
         char *line=buf,*end;
         while(line) {
             end=strchr(line,'\n');
             if(end) *end=0;
             sp=strchr(line,' ');
             if(sp) {
                 char *name=sp+1;
                 *sp=0; /* the hash field ends at the first space */
                 while(*name && (merge_is_space((unsigned char)*name) || *name=='*')) ++name;
                 if(*name) {
                     size_t ln=strlen(name);
                     while(ln && merge_is_space((unsigned char)name[ln-1])) name[--ln]=0;
                     if(!strcasecmp(name,target)) {merge_trim(line);
                         if(strlen(line)<=hexsz-1 && line[0]) {snprintf(hex,hexsz,"%s",line);return 1;}}
                 }
             }
             if(end) line=end+1;else break;
         }
     }
     merge_trim(p);
     if(p[0] && strlen(p)<=hexsz-1) {snprintf(hex,hexsz,"%s",p);return 1;}
    }
    return 0;
}
int psmtp_merge_sidecar(const psmtp_merge_group *g,int *algo,char *hex,size_t hexsz,FILE *log) {
    char path[PSMTP_MERGE_PATH*2+16];char target[PSMTP_MERGE_PATH+8];size_t n=strlen(g->base);
    snprintf(target,sizeof(target),"%s",g->base);
    if(n<sizeof(target)-4 && (n<4 || strcasecmp(target+n-4,".pkg"))) snprintf(target+n,sizeof(target)-n,".pkg");
    snprintf(path,sizeof(path),"%s/%s.sha256",g->dir,g->base);
    if(merge_read_sidecar(path,target,hex,hexsz)) {*algo=PSMTP_MERGE_HASH_SHA256;
        merge_event(log,"sidecar: %s (%s)",path,merge_algo_name(*algo));return 1;}
    snprintf(path,sizeof(path),"%s/%s.md5",g->dir,g->base);
    if(merge_read_sidecar(path,target,hex,hexsz)) {*algo=PSMTP_MERGE_HASH_MD5;
        merge_event(log,"sidecar: %s (%s)",path,merge_algo_name(*algo));return 1;}
    snprintf(path,sizeof(path),"%s/sha256sums",g->dir);
    if(merge_read_sidecar(path,target,hex,hexsz)) {*algo=PSMTP_MERGE_HASH_SHA256;
        merge_event(log,"sidecar: %s (batch)",path);return 1;}
    snprintf(path,sizeof(path),"%s/md5sums",g->dir);
    if(merge_read_sidecar(path,target,hex,hexsz)) {*algo=PSMTP_MERGE_HASH_MD5;
        merge_event(log,"sidecar: %s (batch)",path);return 1;}
    merge_event(log,"sidecar: none for %s",g->base);
    return 0;
}
/* -------------------------------------------------------------------- MD5 */
typedef struct { uint32_t a,b,c,d;uint64_t bits;uint8_t block[64];size_t used; } merge_md5;
static const uint32_t merge_md5_k[64]={
    0xd76aa478,0xe8c7b756,0x242070db,0xc1bdceee,0xf57c0faf,0x4787c62a,0xa8304613,0xfd469501,
    0x698098d8,0x8b44f7af,0xffff5bb1,0x895cd7be,0x6b901122,0xfd987193,0xa679438e,0x49b40821,
    0xf61e2562,0xc040b340,0x265e5a51,0xe9b6c7aa,0xd62f105d,0x02441453,0xd8a1e681,0xe7d3fbc8,
    0x21e1cde6,0xc33707d6,0xf4d50d87,0x455a14ed,0xa9e3e905,0xfcefa3f8,0x676f02d9,0x8d2a4c8a,
    0xfffa3942,0x8771f681,0x6d9d6122,0xfde5380c,0xa4beea44,0x4bdecfa9,0xf6bb4b60,0xbebfbc70,
    0x289b7ec6,0xeaa127fa,0xd4ef3085,0x04881d05,0xd9d4d039,0xe6db99e5,0x1fa27cf8,0xc4ac5665,
    0xf4292244,0x432aff97,0xab9423a7,0xfc93a039,0x655b59c3,0x8f0ccc92,0xffeff47d,0x85845dd1,
    0x6fa87e4f,0xfe2ce6e0,0xa3014314,0x4e0811a1,0xf7537e82,0xbd3af235,0x2ad7d2bb,0xeb86d391};
static const int merge_md5_r[64]={7,12,17,22,7,12,17,22,7,12,17,22,7,12,17,22,
    5,9,14,20,5,9,14,20,5,9,14,20,5,9,14,20,4,11,16,23,4,11,16,23,4,11,16,23,4,11,16,23,
    6,10,15,21,6,10,15,21,6,10,15,21,6,10,15,21};
static uint32_t merge_rotl(uint32_t x,int n) {return (x<<n)|(x>>(32-n));}
static void merge_md5_block(merge_md5 *m,const uint8_t *p) {
    uint32_t w[16],a=m->a,b=m->b,c=m->c,d=m->d;int i;
    for(i=0;i<16;++i) w[i]=(uint32_t)p[i*4]|((uint32_t)p[i*4+1]<<8)|((uint32_t)p[i*4+2]<<16)|((uint32_t)p[i*4+3]<<24);
    for(i=0;i<64;++i) {
        uint32_t f;int g;
        if(i<16) {f=(b&c)|((~b)&d);g=i;}
        else if(i<32) {f=(d&b)|((~d)&c);g=(5*i+1)&15;}
        else if(i<48) {f=b^c^d;g=(3*i+5)&15;}
        else {f=c^(b|(~d));g=(7*i)&15;}
        {uint32_t tmp=d;d=c;c=b;
         b=b+merge_rotl(a+f+merge_md5_k[i]+w[g],merge_md5_r[i]);
         a=tmp;}
    }
    m->a+=a;m->b+=b;m->c+=c;m->d+=d;
}
static void merge_md5_update(merge_md5 *m,const void *data,size_t len) {
    const uint8_t *p=data;
    m->bits+=(uint64_t)len*8;
    if(m->used) {
        size_t take=64-m->used;
        if(take>len) take=len;
        memcpy(m->block+m->used,p,take);m->used+=take;p+=take;len-=take;
        if(m->used==64) {merge_md5_block(m,m->block);m->used=0;}
    }
    while(len>=64) {merge_md5_block(m,p);p+=64;len-=64;}
    if(len) {memcpy(m->block,p,len);m->used=len;}
}
static void merge_md5_final(merge_md5 *m,uint8_t out[16]) {
    uint64_t bits=m->bits;uint8_t pad=0x80;int i;
    merge_md5_update(m,&pad,1);
    while(m->used!=56) {uint8_t z=0;merge_md5_update(m,&z,1);}
    for(i=0;i<8;++i) m->block[m->used+i]=(uint8_t)(bits>>(8*i));
    m->used+=8;merge_md5_block(m,m->block);m->used=0;
    {uint32_t w[4];
     w[0]=m->a;w[1]=m->b;w[2]=m->c;w[3]=m->d;
     for(i=0;i<4;++i) {
         out[i*4]=(uint8_t)w[i];out[i*4+1]=(uint8_t)(w[i]>>8);
         out[i*4+2]=(uint8_t)(w[i]>>16);out[i*4+3]=(uint8_t)(w[i]>>24);
     }
     }
}
/* ------------------------------------------------------------------- join */
static int merge_write_all(int fd,const uint8_t *buf,size_t len,psmtp_merge_job *job,uint64_t *done,uint64_t total) {
    while(len) {
        ssize_t w=write(fd,buf,len);
        if(w<=0) {job->stage="output-write";job->rc_errno=errno;return MTP_NO_SPACE;}
        buf+=w;len-=(size_t)w;*done+=(uint64_t)w;
        if(job->progress && job->progress(job->progress_user,MTP_COPY_RECEIVE,*done,total)) return MTP_CANCELLED;
    }
    return 0;
}
static int merge_stream_part(int in,int out,const psmtp_merge_part *part,uint64_t *done,
                             psmtp_merge_job *job,psmtp_sha256 *sha,merge_md5 *md5,uint64_t total) {
    static uint8_t merge_buffer[PSMTP_MERGE_BUFFER]; /* 4 MiB, one worker only */
    uint64_t left=part->bytes;
    while(left) {
        size_t want=left>PSMTP_MERGE_BUFFER?PSMTP_MERGE_BUFFER:(size_t)left;
        ssize_t n=read(in,merge_buffer,want);
        if(n<0) {job->stage="part-read";job->rc_errno=errno;return MTP_FILESYSTEM;}
        if(!n) {job->stage="part-eof";return MTP_VERIFY;}
        psmtp_sha256_update(sha,merge_buffer,(size_t)n);
        merge_md5_update(md5,merge_buffer,(size_t)n);
        {int rc=merge_write_all(out,merge_buffer,(size_t)n,job,done,total);
         if(rc) return rc;}
        left-=(uint64_t)n;
    }
    return 0;
}
int psmtp_merge_run(psmtp_merge_job *job,FILE *log) {
    const psmtp_merge_group *g=job->group;
    uint64_t done=0;int out=-1,rc=0,i;
    psmtp_sha256 sha;merge_md5 md5;uint8_t digest[32];
    job->stage="";job->rc_errno=0;job->verified=0;job->digest_hex[0]=0;
    if(!g || !g->count) {job->stage="group-empty";return MTP_STATE;}
    psmtp_sha256_init(&sha);
    memset(&md5,0,sizeof(md5));
    md5.a=0x67452301;md5.b=0xefcdab89;md5.c=0x98badcfe;md5.d=0x10325476;
    merge_event(log,"run: output=%s parts=%zu total=%llu algo=%s sidecar=%d",
        job->output,g->count,(unsigned long long)g->total,merge_algo_name(job->algo),job->has_sidecar);
    /* paint the progress bar immediately, before the first part is opened */
    if(job->progress)job->progress(job->progress_user,MTP_COPY_PREPARE,0,g->total);
    out=open(job->output,O_WRONLY|O_CREAT|O_TRUNC|O_CLOEXEC,0666);
    if(out<0) {job->stage="output-open";job->rc_errno=errno;
        merge_event(log,"open-output: FAILED errno=%d (%s)",errno,strerror(errno));
        rc=MTP_FILESYSTEM;goto fail;}
    merge_event(log,"open-output: fd=%d",out);
    for(i=0;i<(int)g->count;++i) {
        const psmtp_merge_part *part=&g->parts[i];
        psmtp_native_stat st;int in;
        if(job->cancelled && job->cancelled(job->cancelled_user)) {rc=MTP_CANCELLED;job->stage="cancel";goto close_out;}
        in=open(part->path,O_RDONLY|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC);
        if(in<0) {job->stage="part-open";job->rc_errno=errno;
            merge_event(log,"part-open: %s FAILED errno=%d (%s)",part->name,errno,strerror(errno));
            rc=MTP_FILESYSTEM;goto close_out;}
        if(merge_stat(in,&st) || !S_ISREG(st.st_mode) || st.st_size<0 || (uint64_t)st.st_size!=part->bytes) {
            close(in);job->stage="part-verify";rc=MTP_VERIFY;
            merge_event(log,"part-verify: %s mismatch mode=%u size=%lld expect=%llu",
                part->name,(unsigned)st.st_mode,(long long)st.st_size,(unsigned long long)part->bytes);
            goto close_out;
        }
        merge_event(log,"part %zu/%zu: %s (%llu bytes)",
            (size_t)i+1,g->count,part->name,(unsigned long long)part->bytes);
        rc=merge_stream_part(in,out,part,&done,job,&sha,&md5,g->total);
        close(in);
        if(rc) goto close_out;
    }
    if(close(out)) {out=-1;job->stage="output-close";job->rc_errno=errno;rc=MTP_FILESYSTEM;goto fail;}
    out=-1;
    /* verify the final size with the native stat ABI */
    {int fd=open(job->output,O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
     psmtp_native_stat st;
     if(fd<0) {job->stage="output-reopen";job->rc_errno=errno;rc=MTP_FILESYSTEM;goto fail;}
     if(merge_stat(fd,&st) || !S_ISREG(st.st_mode) || st.st_size<0 || (uint64_t)st.st_size!=g->total) {
         close(fd);job->stage="output-size";rc=MTP_VERIFY;
         merge_event(log,"output-size: expected=%llu got=%lld",(unsigned long long)g->total,(long long)st.st_size);
         goto fail;
     }
     close(fd);}
    /* digest computed while streaming; compare with the sidecar when present */
    if(job->algo==PSMTP_MERGE_HASH_MD5) {
        uint8_t d16[16];
        merge_md5_final(&md5,d16);
        merge_hex(d16,16,job->digest_hex);
    } else {
        psmtp_sha256_final(&sha,digest);
        merge_hex(digest,32,job->digest_hex);
    }
    if(job->has_sidecar && job->expected[0]) {
        if(merge_hex_equal(job->digest_hex,job->expected)) {job->verified=1;
            merge_event(log,"integrity: %s expected=%s -> PASS",job->digest_hex,job->expected);}
        else {job->verified=0;
            merge_event(log,"integrity: %s expected=%s -> FAIL",job->digest_hex,job->expected);}
    }
    merge_event(log,"done: %s (%llu bytes, %s=%s, %s)",
        job->output,(unsigned long long)g->total,merge_algo_name(job->algo),job->digest_hex,
        job->has_sidecar?(job->verified?"integrity PASS":"integrity FAIL"):"no sidecar");
    return 0;
close_out:
    if(out>=0) close(out);
fail:
    if(rc) unlink(job->output);
    if(rc) merge_event(log,"%s: incomplete output removed (%s) rc=%d stage=%s errno=%d",
        rc==MTP_CANCELLED?"cancel":"failed",job->output,rc,job->stage?job->stage:"-",job->rc_errno);
    return rc;
}
int psmtp_merge_cleanup(psmtp_merge_job *job,FILE *log,char *status,size_t statussz) {
    const psmtp_merge_group *g=job->group;
    size_t i,removed=0,failed=0;
    for(i=0;i<g->count;++i) {
        if(!unlink(g->parts[i].path)) ++removed;
        else ++failed;
    }
    merge_event(log,"cleanup: removed=%zu failed=%zu of %zu",removed,failed,g->count);
    if(status && statussz)
        snprintf(status,statussz,failed?"Parts cleanup: %zu removed, %zu could not be removed.":"Deleted all %zu original parts.",removed,failed);
    return failed?MTP_FILESYSTEM:0;
}
