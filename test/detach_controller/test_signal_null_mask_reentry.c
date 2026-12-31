#define _GNU_SOURCE
#include "internal/signal_policy_internal.h"
#include <dlfcn.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>
int peak_process_profile_enabled(void) { return 1; }
int peak_process_requests_work(void) { return 1; }
int peak_exec_raw_syscall_handle(long n,long a,long b,long c,long d,long e,long f,long *r)
{ (void)n;(void)a;(void)b;(void)c;(void)d;(void)e;(void)f;(void)r;return 0; }
static long (*native_syscall)(long,...);
static int (*native_mask)(int,const sigset_t *,sigset_t *);
static int (*native_pthread_mask)(int,const sigset_t *,sigset_t *);
static volatile sig_atomic_t armed,returned,deliveries;
static int mode,operation,event_fd;
struct kernel_action { uintptr_t handler,flags,restorer; uint64_t mask; };
/* Include NULL-query, nonempty ordinary block/set, and empty-set operations.
 * The same real signal handler performs native and wrapped calls with identical
 * input state; no assumption about which RT signal PEAK reserved. */
static int mask_call(int native, int how, const sigset_t *set, sigset_t *old)
{
    if (mode == 1) return native ? native_syscall(SYS_rt_sigprocmask,how,set,old,8)
                                : syscall(SYS_rt_sigprocmask,how,set,old,8);
    if (mode == 2) return native ? native_pthread_mask(how,set,old)
                                : pthread_sigmask(how,set,old);
    return native ? native_mask(how,set,old) : sigprocmask(how,set,old);
}
static void handler(int sig)
{
    (void)sig; deliveries++; write(event_fd,"E",1);
    sigset_t native_old,wrapped_old,set;
    memset(&native_old,0xa5,sizeof(native_old));
    memset(&wrapped_old,0xa5,sizeof(wrapped_old));
    sigemptyset(&set);
    if (operation == 1 || operation == 2) {
        sigaddset(&set,SIGUSR2);
        sigaddset(&set,SIGALRM);
    }
    int how=operation>=2 ? SIG_SETMASK : SIG_BLOCK;
    const sigset_t *input=operation ? &set : NULL;
    uint64_t before=0,native_after=0,wrapped_after=0;
    int before_rc=native_syscall(SYS_rt_sigprocmask,SIG_SETMASK,NULL,&before,8);
    errno=EDOM;
    int nr=mask_call(1,how,input,&native_old),ne=errno;
    int native_rc=native_syscall(SYS_rt_sigprocmask,SIG_SETMASK,NULL,&native_after,8);
    int reset_rc=native_syscall(SYS_rt_sigprocmask,SIG_SETMASK,&before,NULL,8);
    write(event_fd,nr==0 && ne==EDOM && native_rc==0 && reset_rc==0 ? "N":"F",1);
    errno=EDOM;
    int wr=mask_call(0,how,input,&wrapped_old),we=errno;
    int wrapped_rc=native_syscall(SYS_rt_sigprocmask,SIG_SETMASK,NULL,&wrapped_after,8);
    int restore_rc=native_syscall(SYS_rt_sigprocmask,SIG_SETMASK,&before,NULL,8);
    uint64_t ordinary=(UINT64_C(1)<<(SIGUSR2-1)) | (UINT64_C(1)<<(SIGALRM-1));
    uint64_t expected=operation==0 ? before : operation==1 ? before|ordinary : operation==2 ? ordinary : 0;
    returned=before_rc==0 && nr==0 && wr==nr && ne==EDOM && we==ne &&
        native_rc==0 && reset_rc==0 && wrapped_rc==0 && restore_rc==0 &&
        (before & (UINT64_C(1)<<(SIGUSR1-1))) &&
        native_after==expected && wrapped_after==native_after &&
        memcmp(&native_old,&wrapped_old,sizeof(native_old))==0;
    write(event_fd,returned?"R":"F",1);
}
int __real_pthread_mutex_lock(pthread_mutex_t *);
int __wrap_pthread_mutex_lock(pthread_mutex_t *m)
{
    int rc=__real_pthread_mutex_lock(m);
    if (!rc && armed) { armed=0;write(event_fd,"L",1);
        native_syscall(SYS_tgkill,getpid(),native_syscall(SYS_gettid),SIGUSR1);
        write(event_fd,returned?"S":"F",1); }
    return rc;
}
static int run(int kind,int op)
{
    int p[2]; if(pipe(p))return 1;
    pid_t child=fork(); if(child<0)return 1;
    if(!child){ close(p[0]);event_fd=p[1];mode=kind;operation=op;
        struct sigaction sa={.sa_handler=handler};sigemptyset(&sa.sa_mask);
        if(sigaction(SIGUSR1,&sa,NULL))_exit(2);
        struct kernel_action before={0},after={0};
        native_syscall(SYS_rt_sigaction,SIGUSR1,NULL,&before,8);
        int reserved=peak_signal_policy_choose_reserved_signal();
        int migrations=peak_signal_policy_migration_count();
        sa.sa_handler=SIG_IGN;armed=1;
        int rc=sigaction(reserved,&sa,NULL);
        native_syscall(SYS_rt_sigaction,SIGUSR1,NULL,&after,8);
        int delta=peak_signal_policy_migration_count()-migrations;
        printf("outer mode=%d op=%d rc=%d migrations=%d handler_equal=%d deliveries=%d\n",
            kind,op,rc,delta,memcmp(&before,&after,sizeof(before))==0,deliveries);fflush(stdout);
        _exit(rc==0 && returned && deliveries==1 && delta==1 &&
            peak_signal_policy_reserved_signal()!=reserved &&
            memcmp(&before,&after,sizeof(before))==0?0:3);
    }
    close(p[1]);char events[32]={0};int used=0,status=0,finished=0;
    for(int i=0;i<100;i++){
        struct pollfd fd={.fd=p[0],.events=POLLIN};
        if(poll(&fd,1,10)>0 && (fd.revents&POLLIN) && used<31){
            int n=read(p[0],events+used,31-used);if(n>0)used+=n;}
        if(waitpid(child,&status,WNOHANG)==child){finished=1;break;}
        usleep(1000);
    }
    if(!finished){kill(child,SIGKILL);waitpid(child,&status,0);}
    while(used<31){int n=read(p[0],events+used,31-used);if(n<=0)break;used+=n;}
    close(p[0]);
    int pass=finished && WIFEXITED(status) && WEXITSTATUS(status)==0 && !strcmp(events,"LENRS");
    printf("mode=%d op=%d events=%s completed=%d status=%d reaped=1 pass=%d\n",kind,op,events,finished,status,pass);
    fflush(stdout);return !pass;
}
static int errors(void)
{
    uint64_t old=0;int failures=0;
    for(int kind=0;kind<2;kind++){
        void *out=kind ? &old : (void *)1;size_t size=kind?7:8;
        errno=EDOM;long nr=native_syscall(SYS_rt_sigprocmask,123,NULL,out,size);int ne=errno;
        errno=EDOM;long wr=syscall(SYS_rt_sigprocmask,123,NULL,out,size);int we=errno;
        int expected=kind?EINVAL:EFAULT;
        int pass=nr==-1 && wr==nr && ne==expected && we==ne;
        printf("error kind=%d native=%ld/%d wrapped=%ld/%d pass=%d\n",kind,nr,ne,wr,we,pass);
        failures+=!pass;
    }
    return failures;
}
/* An actual RT set still enters migration, including when both the old
 * reservation and another candidate appear in the same raw kernel set. An
 * invalid kernel size must not migrate a reservation as a side effect. */
static int raw_rt_controls(void)
{
    int failures=0;
    for(int op=0;op<2;op++) {
        int reserved=peak_signal_policy_choose_reserved_signal();
        if (reserved<SIGRTMIN || reserved>SIGRTMAX) return 1;
        int other=reserved==SIGRTMAX ? SIGRTMAX-1 : SIGRTMAX;
        uint64_t set=(UINT64_C(1)<<(reserved-1)) | (UINT64_C(1)<<(other-1));
        uint64_t before=0,after=0,actual_old=0;
        if(native_syscall(SYS_rt_sigprocmask,SIG_SETMASK,NULL,&before,8)) return 1;
        int migrations=peak_signal_policy_migration_count();
        errno=0;
        int invalid=syscall(SYS_rt_sigprocmask,SIG_BLOCK,&set,NULL,7);
        int invalid_errno=errno;
        int invalid_ok=invalid==-1 && invalid_errno==EINVAL &&
            peak_signal_policy_reserved_signal()==reserved &&
            peak_signal_policy_migration_count()==migrations;
        int how=op ? SIG_SETMASK : SIG_BLOCK;
        int rc=syscall(SYS_rt_sigprocmask,how,&set,&actual_old,8);
        int query_rc=native_syscall(SYS_rt_sigprocmask,SIG_SETMASK,NULL,&after,8);
        int next=peak_signal_policy_reserved_signal();
        int restore_rc=native_syscall(SYS_rt_sigprocmask,SIG_SETMASK,&before,NULL,8);
        int ok=invalid_ok && rc==0 && query_rc==0 && restore_rc==0 &&
            actual_old==before && after==(op ? set : before|set) &&
            next>=SIGRTMIN && next<=SIGRTMAX &&
            !(set & (UINT64_C(1)<<(next-1))) &&
            peak_signal_policy_migration_count()==migrations+1;
        printf("raw RT op=%d invalid_size_native=%d rc=%d migration=%d->%d mask=%d pass=%d\n",
            op,invalid_ok,rc,reserved,next,after==(op ? set : before|set),ok);
        failures+=!ok;
    }
    return failures;
}

static int unreadable_mask(void)
{
    int reserved = peak_signal_policy_reserved_signal();
    if (reserved < SIGRTMIN || reserved > SIGRTMAX)
        return 1;
    uint64_t *set = mmap(NULL, sizeof(*set), PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (set == MAP_FAILED)
        return 1;
    *set = UINT64_C(1) << (reserved - 1);
    if (mprotect(set, sizeof(*set), PROT_NONE) != 0) {
        munmap(set, sizeof(*set));
        return 1;
    }

    int migrations = peak_signal_policy_migration_count();
    int native_rc = native_syscall(SYS_rt_sigprocmask, SIG_BLOCK, set, NULL, sizeof(*set));
    int native_errno = errno;
    int raw_rc = syscall(SYS_rt_sigprocmask, SIG_BLOCK, set, NULL, sizeof(*set));
    int raw_errno = errno;
    int raw_ok = native_rc == -1 && native_errno == EFAULT &&
        raw_rc == native_rc && raw_errno == native_errno &&
        peak_signal_policy_reserved_signal() == reserved &&
        peak_signal_policy_migration_count() == migrations;

    peak_signal_policy_clear_reserved_signal();
    struct timespec no_wait = {0};
    int libc_rc = ppoll(NULL, 0, &no_wait, (const sigset_t *)set);
    int libc_errno = errno;
    int libc_ok = libc_rc == -1 && libc_errno == EFAULT &&
        peak_signal_policy_reserved_signal() == 0;
    munmap(set, sizeof(*set));
    printf("unreadable mask raw=%d libc=%d\n", raw_ok, libc_ok);
    return !raw_ok || !libc_ok;
}

int main(void)
{
    native_syscall=dlsym(RTLD_NEXT,"syscall");native_mask=dlsym(RTLD_NEXT,"sigprocmask");
    native_pthread_mask=dlsym(RTLD_NEXT,"pthread_sigmask");
    if(!native_syscall || !native_mask || !native_pthread_mask)return 2;
    unsetenv("PEAK_DETACH_SIGNAL");int failures=errors();
    for(int i=0;i<3;i++) for(int op=0;op<4;op++)failures+=run(i,op);
    failures+=raw_rt_controls();
    failures+=unreadable_mask();
    return failures?1:0;
}
