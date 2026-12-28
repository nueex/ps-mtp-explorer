/* PC unit tests for the PS MTP Explorer merge module.
 * Includes src/ps4/merge.c directly so the internal helpers are testable.
 * Build (from the repository root):
 *   gcc -std=c99 -O1 -Wall -Wextra -DPSMTP_MERGE_PC -Isrc -Isrc/ps4 \
 *       -o test_merge_pc tests/pc/test_merge_pc.c src/sha256.c
 */
#include "../src/ps4/merge.c"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

static int g_fail=0;
#define CHECK(cond,msg) do{ if(cond) printf("  [OK]   %s\n",msg); \
    else {printf("  [FAIL] %s\n",msg);++g_fail;} }while(0)

static void write_pattern(const char *path,size_t size,uint8_t seed) {
    FILE *f=fopen(path,"wb");uint8_t buf[65536];size_t i;
    if(!f) {perror(path);exit(2);}
    for(i=0;i<sizeof(buf);++i) buf[i]=(uint8_t)(seed+i*31u+(i>>8));
    while(size) {size_t n=size<sizeof(buf)?size:sizeof(buf);fwrite(buf,1,n,f);size-=n;}
    fclose(f);
}
static char g_status[224];
static int no_cancel(void *u) {(void)u;return 0;}
static int cancel_now(void *u) {(void)u;return 1;}
static int progress_count(void *u,enum mtp_copy_phase phase,uint64_t done,uint64_t total) {
    (void)phase;(void)total;*(uint64_t*)u=done;return 0;
}

int main(void) {
    printf("== suffix parsing ==\n");
    {char base[64];uint64_t idx;
     CHECK(merge_suffix("game.pkg.part001",base,sizeof(base),&idx) && !strcmp(base,"game.pkg") && idx==1,"game.pkg.part001");
     CHECK(merge_suffix("film.mkv.010",base,sizeof(base),&idx) && !strcmp(base,"film.mkv") && idx==10,"film.mkv.010");
     CHECK(merge_suffix("blob_7",base,sizeof(base),&idx) && !strcmp(base,"blob") && idx==7,"blob_7");
     CHECK(merge_suffix("x.split012",base,sizeof(base),&idx) && !strcmp(base,"x") && idx==12,"x.split012");
     CHECK(!merge_suffix("readme.txt",base,sizeof(base),&idx),"readme.txt rejected");
     CHECK(!merge_suffix("2024notes",base,sizeof(base),&idx),"2024notes rejected");
     CHECK(!merge_suffix("split019",base,sizeof(base),&idx),"split019 rejected");}

    printf("== natural order ==\n");
    CHECK(merge_nat_cmp("part2","part10")<0,"part2 < part10");
    CHECK(merge_nat_cmp("game.pkg.part002","game.pkg.part010")<0,"part002 < part010");
    CHECK(merge_nat_cmp("b","a")>0,"b > a");

    printf("== md5 vector ==\n");
    system("rm -rf /tmp/mgtest && mkdir -p /tmp/mgtest/for-ex /tmp/mgtest/out");
    {FILE *f=fopen("/tmp/mgtest/abc","wb");fwrite("abc",1,3,f);fclose(f);}
    {psmtp_merge_scan scan;psmtp_merge_group *g;
     CHECK(!psmtp_merge_find("/tmp/mgtest",&scan,NULL),"scan abc fixture");
     g=&scan.groups[0];
     CHECK(g->count==1 && !strcmp(g->parts[0].name,"abc"),"abc entry present");
     {FILE *s=fopen("/tmp/mgtest/abc.md5","w");fputs("900150983cd24fb0d6963f7d28e17f72\n",s);fclose(s);}
     {psmtp_merge_job job={0};char hex[80];int algo=0;
      CHECK(psmtp_merge_sidecar(g,&algo,hex,sizeof(hex),NULL) && algo==PSMTP_MERGE_HASH_MD5,"md5 sidecar found");
      CHECK(!strcasecmp(hex,"900150983cd24fb0d6963f7d28e17f72"),"md5 hex content");
      job.group=g;snprintf(job.output,sizeof(job.output),"/tmp/mgtest/out/abc.bin");
      job.algo=algo;job.has_sidecar=1;snprintf(job.expected,sizeof(job.expected),"%s",hex);
      job.cancelled=no_cancel;
      CHECK(!psmtp_merge_run(&job,NULL),"join abc");
      CHECK(job.verified,"md5 integrity PASS");
      CHECK(!strcasecmp(job.digest_hex,"900150983cd24fb0d6963f7d28e17f72"),"md5 of merged file");}}

    printf("== scan + grouping + full merge ==\n");
    {psmtp_merge_scan scan;
     write_pattern("/tmp/mgtest/for-ex/game.pkg.part001",3u*1024u*1024u,1);
     write_pattern("/tmp/mgtest/for-ex/game.pkg.part002",3u*1024u*1024u,64);
     write_pattern("/tmp/mgtest/for-ex/game.pkg.part003",1536u*1024u,128);
     write_pattern("/tmp/mgtest/for-ex/film.mkv.001",512u*1024u,200);
     write_pattern("/tmp/mgtest/for-ex/film.mkv.002",256u*1024u,210);
     write_pattern("/tmp/mgtest/for-ex/readme.txt",42,0);
     system("cat /tmp/mgtest/for-ex/game.pkg.part001 /tmp/mgtest/for-ex/game.pkg.part002 "
            "/tmp/mgtest/for-ex/game.pkg.part003 > /tmp/mgtest/expected.bin");
     {psmtp_sha256 sha;uint8_t d[32];char hex[72];FILE *f=fopen("/tmp/mgtest/expected.bin","rb");
      uint8_t buf[65536];size_t n;
      psmtp_sha256_init(&sha);
      while((n=fread(buf,1,sizeof(buf),f))>0) psmtp_sha256_update(&sha,buf,n);
      fclose(f);psmtp_sha256_final(&sha,d);merge_hex(d,32,hex);
      {FILE *s=fopen("/tmp/mgtest/for-ex/game.pkg.sha256","w");fprintf(s,"%s  game.pkg\n",hex);fclose(s);}}

     CHECK(!psmtp_merge_find("/tmp/mgtest/for-ex",&scan,NULL),"scan for-ex");
     CHECK(scan.count==3,"3 groups (sidecars excluded)");
     CHECK(scan.groups[0].count==3 && !strcmp(scan.groups[0].base,"game.pkg"),"game.pkg group first");
     CHECK(scan.groups[0].parts[0].index==1 && scan.groups[0].parts[1].index==2,"part index order");
     CHECK(scan.groups[0].total==3ull*1024*1024+3ull*1024*1024+1536ull*1024,"total bytes sum");
     {char out[256];
      CHECK(!psmtp_merge_output(&scan.groups[0],out,sizeof(out)) && !strcmp(out,"/tmp/mgtest/for-ex/game.pkg"),"output path game.pkg");
      {psmtp_merge_job job={0};char hex[80];int algo=0;uint64_t seen=0;
       CHECK(psmtp_merge_sidecar(&scan.groups[0],&algo,hex,sizeof(hex),NULL) && algo==PSMTP_MERGE_HASH_SHA256,"sha256 sidecar found");
       job.group=&scan.groups[0];snprintf(job.output,sizeof(job.output),"%s",out);
       job.algo=algo;job.has_sidecar=1;snprintf(job.expected,sizeof(job.expected),"%s",hex);
       job.progress=progress_count;job.progress_user=&seen;job.cancelled=no_cancel;
       CHECK(!psmtp_merge_run(&job,NULL),"join game.pkg");
       CHECK(job.verified,"sha256 integrity PASS");
       CHECK(seen==scan.groups[0].total,"progress reached total");
       {struct stat st;
        CHECK(!stat("/tmp/mgtest/for-ex/game.pkg",&st) && (uint64_t)st.st_size==scan.groups[0].total,"output size matches");
        CHECK(!stat("/tmp/mgtest/for-ex/game.pkg.part001",&st),"parts present before cleanup");}
       CHECK(!psmtp_merge_cleanup(&job,NULL,g_status,sizeof(g_status)),"cleanup ok");
       {struct stat st;CHECK(stat("/tmp/mgtest/for-ex/game.pkg.part001",&st)!=0,"part001 removed");}}}}

    printf("== cancel removes partial output ==\n");
    {psmtp_merge_scan scan;psmtp_merge_job job={0};
     write_pattern("/tmp/mgtest/for-ex/only.part001",1024u*1024u,7);
     CHECK(!psmtp_merge_find("/tmp/mgtest/for-ex",&scan,NULL),"rescan");
     CHECK(scan.count>=1,"group present");
     {char out[256];
      CHECK(!psmtp_merge_output(&scan.groups[0],out,sizeof(out)),"output path");
      job.group=&scan.groups[0];snprintf(job.output,sizeof(job.output),"%s",out);
      job.cancelled=cancel_now;
      {int rc=psmtp_merge_run(&job,NULL);
       struct stat st;
       CHECK(rc==MTP_CANCELLED,"cancelled rc");
       CHECK(stat(out,&st)!=0,"partial output removed");}}}

    printf("== log file ==\n");
    {FILE *f=fopen("/tmp/merge_manager.log","r");char line[512];int found=0;
     CHECK(f!=NULL,"log exists");
     while(f && fgets(line,sizeof(line),f))
         if(strstr(line,"[MERGE]") && strstr(line,"done:")) found=1;
     CHECK(found,"done logged");
     if(f) fclose(f);}

    printf("\n%s (%d failures)\n",g_fail?"TESTS FAILED":"ALL TESTS PASSED",g_fail);
    return g_fail?1:0;
}
