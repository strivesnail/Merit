#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <libaio.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

/* Only direct graph fds are tagged. NC's separately striped D fds are passed through. */
static _Atomic unsigned char graph[65536];
static int stripe[2] = {-1,-1};
static struct stat logical;
static int enabled;
static int (*submit_original)(io_context_t,long,struct iocb **);
static pthread_once_t open_once=PTHREAD_ONCE_INIT;
static pthread_mutex_t count_lock=PTHREAD_MUTEX_INITIALIZER;
struct counter {unsigned long long pages[2];struct counter *next;};
static struct counter *counts;
static _Thread_local struct counter *local;
static void fatal(const char *why){fprintf(stderr,"dual graph: %s\n",why);abort();}
__attribute__((constructor)) static void init(void){
    const char *p=getenv("MERIT_GRAPH_LOGICAL");
    if(p && !stat(p,&logical)) enabled=1;
    submit_original=dlsym(RTLD_NEXT,"io_submit");
}
static void open_stripes(void){
    const char *names[]={"MERIT_GRAPH_EVEN","MERIT_GRAPH_ODD"};
    for(int i=0;i<2;i++){
        stripe[i]=syscall(SYS_openat,AT_FDCWD,getenv(names[i]),O_DIRECT|O_RDONLY|O_CLOEXEC,0);
        if(stripe[i]<0)fatal("opening graph stripes failed");
    }
    fprintf(stderr,"Serving direct graph reads from even/odd stripes\n");
}
static int open_file(const char *path,int flags,mode_t mode){
    int fd=syscall(SYS_openat,AT_FDCWD,path,flags,mode);
    if(fd>=0 && enabled && (flags&O_DIRECT)){
        struct stat st;
        if(fstat(fd,&st))fatal("stat direct fd failed");
        if(st.st_dev==logical.st_dev && st.st_ino==logical.st_ino){
            if(fd>=65536)fatal("graph fd outside registry");
            pthread_once(&open_once,open_stripes);
            atomic_store(&graph[fd],1);
        }
    }
    return fd;
}
#define OPEN_FUNC(name) int name(const char *path,int flags,...){ \
    mode_t mode=0; if((flags&O_CREAT)||((flags&O_TMPFILE)==O_TMPFILE)){ \
    va_list ap;va_start(ap,flags);mode=va_arg(ap,int);va_end(ap);} \
    return open_file(path,flags,mode);}
OPEN_FUNC(open)
OPEN_FUNC(open64)
int close(int fd){
    if((unsigned)fd<65536 && atomic_load_explicit(&graph[fd],memory_order_relaxed))
        atomic_store(&graph[fd],0);
    return syscall(SYS_close,fd);
}
int io_submit(io_context_t ctx,long n,struct iocb **cbs){
    if(n<=0)return submit_original(ctx,n,cbs);
    if(n>4096 || !submit_original)fatal("unsupported AIO batch");
    struct saved {int index,fd; long long off;};
    struct saved records[n];
    int used=0;
    for(int i=0;i<n;i++){
        struct iocb *cb=cbs[i];
        if(cb->aio_fildes>=65536 || !atomic_load_explicit(&graph[cb->aio_fildes],memory_order_relaxed)) continue;
        long long off=cb->u.c.offset;
        if(cb->aio_lio_opcode!=IO_CMD_PREAD || cb->u.c.nbytes!=4096 || off<0 || (off&4095))fatal("unexpected graph I/O");
        records[used++]=(struct saved){i,cb->aio_fildes,off};
        cb->aio_fildes=stripe[(off>>12)&1];
        cb->u.c.offset=(off>>13)<<12;
    }
    int rc=submit_original(ctx,n,cbs);
    if(used && !local){
        local=calloc(1,sizeof(*local));if(!local)fatal("allocation failed");
        pthread_mutex_lock(&count_lock);local->next=counts;counts=local;pthread_mutex_unlock(&count_lock);
    }
    for(int j=0;j<used;j++){
        struct saved s=records[j];struct iocb *cb=cbs[s.index];
        cb->aio_fildes=s.fd;cb->u.c.offset=s.off;
        if(s.index<rc) local->pages[(s.off>>12)&1]++;
    }
    return rc;
}
__attribute__((destructor)) static void finish(void){
    if(!counts)return;
    unsigned long long a=0,b=0;
    for(struct counter *c=counts;c;c=c->next){a+=c->pages[0];b+=c->pages[1];}
    fprintf(stderr,"routed_graph_pages=%llu,%llu\n",a,b);
}
