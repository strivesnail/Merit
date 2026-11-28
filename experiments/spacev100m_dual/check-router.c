#define _GNU_SOURCE
#include <fcntl.h>
#include <libaio.h>
#include <assert.h>
#include <stdlib.h>
#include <unistd.h>
int main(int n,char **v){
 assert(n==3);int a=open(v[1],O_RDONLY|O_DIRECT),b=open(v[2],O_RDONLY|O_DIRECT);assert(a>=0&&b>=0);
 io_context_t ctx=0; assert(!io_setup(16,&ctx));
 char *buf;assert(!posix_memalign((void**)&buf,4096,5*4096));struct iocb c[5],*p[5];struct io_event ev[5];
 for(int i=0;i<5;i++){int fd=i==4? b:a;io_prep_pread(&c[i],fd,buf+i*4096,4096,i==4?0:i*4096);p[i]=&c[i];}
 assert(io_submit(ctx,5,p)==5);assert(io_getevents(ctx,5,5,ev,NULL)==5);
 for(int i=0;i<5;i++){assert(ev[i].res==4096);for(int j=0;j<4096;j++)assert(buf[i*4096+j]==(i+1));}
 assert(!io_destroy(ctx));close(a);close(b);free(buf);
}
