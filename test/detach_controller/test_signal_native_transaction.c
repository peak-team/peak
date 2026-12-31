/* Exercise the actual native signal policy with deterministic seams just
 * before libc's immediate disposition/mask operations and after lock entry.
 * No controller or simulated signal delivery: the kernel queues SIGUSR1
 * and all application mask/disposition assertions inspect native state. */
#ifndef PEAK_POLICY_TEST_SOURCE
#define PEAK_POLICY_TEST_SOURCE "../../src/signal_policy.c"
#endif
#include PEAK_POLICY_TEST_SOURCE
#include <assert.h>
#include <setjmp.h>
#include <sys/wait.h>

int peak_process_profile_enabled(void) { return 1; }
int peak_process_requests_work(void) { return 1; }
int peak_exec_raw_syscall_handle(long n,long a,long b,long c,long d,long e,long f,long*r)
{ (void)n;(void)a;(void)b;(void)c;(void)d;(void)e;(void)f;(void)r;return 0; }

static int (*native_action)(int, const struct sigaction*, struct sigaction*);
static int (*native_mask)(int, const sigset_t*, sigset_t*);
static long (*native_syscall)(long,...);
static _Atomic int entered, released, done_a, done_b, queried;
static __thread int role_a;
static int mode, reserved, candidate, result_a, result_b;
static uint64_t mask_a;
static void app_handler(int sig) { (void)sig; }

static void pause_native(void)
{
    atomic_store_explicit(&entered,1,memory_order_release);
    while(!atomic_load_explicit(&released,memory_order_acquire)) sched_yield();
}
static int pause_action(int sig,const struct sigaction*act,struct sigaction*old)
{
    if (role_a && mode==0 && sig==candidate && act!=NULL) pause_native();
    return native_action(sig,act,old);
}
static int pause_mask(int how,const sigset_t*set,sigset_t*old)
{
    if (role_a && mode==1 && how==SIG_BLOCK && set &&
        sigismember(set,candidate)==1) pause_native();
    return native_mask(how,set,old);
}
static void* thread_a(void*unused)
{
    (void)unused;role_a=1;
    if (mode==0) {
        struct sigaction sa={.sa_handler=app_handler};sigemptyset(&sa.sa_mask);
        result_a=sigaction(candidate,&sa,NULL);
    } else {
        sigset_t mask;sigemptyset(&mask);sigaddset(&mask,candidate);
        result_a=pthread_sigmask(SIG_BLOCK,&mask,NULL);
        native_syscall(SYS_rt_sigprocmask,SIG_SETMASK,0,&mask_a,8);
    }
    atomic_store_explicit(&done_a,1,memory_order_release);
    while(!atomic_load_explicit(&queried,memory_order_acquire))sched_yield();
    return NULL;
}
static void* thread_b(void*unused)
{
    (void)unused;
    struct sigaction sa={.sa_handler=SIG_IGN};sigemptyset(&sa.sa_mask);
    result_b=sigaction(reserved,&sa,NULL);
    atomic_store_explicit(&done_b,1,memory_order_release);
    return NULL;
}
static int collision(int kind)
{
    mode=kind;reserved=peak_signal_policy_choose_reserved_signal();candidate=reserved-1;
    if (reserved!=SIGRTMAX || candidate<SIGRTMIN+2) return 2;
    real_sigaction_fn=pause_action;real_pthread_sigmask_fn=pause_mask;
    pthread_t a,b;
    if(pthread_create(&a,NULL,thread_a,NULL))return 3;
    while(!atomic_load_explicit(&entered,memory_order_acquire))sched_yield();
    if(pthread_create(&b,NULL,thread_b,NULL))return 4;
    /* Old code permits B to finish while A's native operation is paused.
     * Once B has been scheduled, keep the seam open for 30ms. */
    struct timespec delay={.tv_nsec=30000000};
    nanosleep(&delay,NULL);
    int early=atomic_load_explicit(&done_b,memory_order_acquire);
    atomic_store_explicit(&released,1,memory_order_release);
    while(!atomic_load_explicit(&done_a,memory_order_acquire))sched_yield();
    pthread_join(b,NULL);
    int now=peak_signal_policy_reserved_signal();
    struct sigaction current, app;
    if(native_action(now,NULL,&current)||native_action(candidate,NULL,&app))return 5;
    int protective=peak_signal_policy_is_protective_handler(&current);
    int app_ok=kind ? ((mask_a & (UINT64_C(1)<<(candidate-1)))!=0) :
        app.sa_handler==app_handler;
    int reserved_unblocked=!kind || !(mask_a & (UINT64_C(1)<<(now-1)));
    atomic_store_explicit(&queried,1,memory_order_release);
    pthread_join(a,NULL);
    fprintf(stdout,"collision mode=%d early=%d results=%d/%d reserved=%d candidate=%d protective=%d app=%d unblocked=%d\n",
        kind,early,result_a,result_b,now,candidate,protective,app_ok,reserved_unblocked);
    return !(result_a==0 && result_b==0 && now!=candidate && protective && app_ok && reserved_unblocked && !early);
}

static volatile sig_atomic_t armed, delivered, handler_ok, async_case;
static volatile sig_atomic_t during_lock;
int __real_pthread_mutex_lock(pthread_mutex_t*);
int __real_pthread_mutex_trylock(pthread_mutex_t*);
static void inject(int rc)
{
    if (!rc && armed) {
        armed=0;during_lock=1;
        if(native_syscall(SYS_tgkill,getpid(),native_syscall(SYS_gettid),SIGUSR1))_exit(10);
        during_lock=0;
    }
}
int __wrap_pthread_mutex_lock(pthread_mutex_t*m){int rc=__real_pthread_mutex_lock(m);inject(rc);return rc;}
int __wrap_pthread_mutex_trylock(pthread_mutex_t*m){int rc=__real_pthread_mutex_trylock(m);inject(rc);return rc;}
static void fork_prepare(void){peak_signal_policy_push_migration_disabled();peak_signal_policy_controller_prepare_fork();}
static void fork_parent(void){peak_signal_policy_controller_after_fork_parent();peak_signal_policy_pop_migration_disabled();}
static void fork_child(void){peak_signal_policy_controller_after_fork_child();}
static void interrupted(int sig)
{
    (void)sig;delivered++;
    if(async_case==3){
        struct sigaction sa={.sa_handler=app_handler};sigemptyset(&sa.sa_mask);
        handler_ok=sigaction(SIGRTMAX-4,&sa,NULL)==0;
    } else if(async_case==4) {
        pid_t pid=fork();
        if(pid==0){
            struct sigaction sa={.sa_handler=app_handler};sigemptyset(&sa.sa_mask);
            _exit(sigaction(SIGRTMAX-4,&sa,NULL)!=0);
        }
        int st=0;handler_ok=pid>0&&waitpid(pid,&st,0)==pid&&WIFEXITED(st)&&WEXITSTATUS(st)==0;
    } else if(async_case==2) {
        struct sigaction sa={.sa_handler=app_handler};sigemptyset(&sa.sa_mask);
        handler_ok=sigaction(SIGUSR2,&sa,NULL)==0;
    } else {
        sigset_t set;sigemptyset(&set);sigaddset(&set,SIGUSR2);
        int rc=async_case==0?pthread_sigmask(SIG_BLOCK,&set,NULL):sigprocmask(SIG_BLOCK,&set,NULL);
        uint64_t mask=0;native_syscall(SYS_rt_sigprocmask,SIG_SETMASK,0,&mask,8);
        handler_ok=rc==0 && (mask & (UINT64_C(1)<<(SIGUSR2-1)));
    }
}
static int handler_case(int which)
{
    async_case=which;struct sigaction sa={.sa_handler=interrupted};sigemptyset(&sa.sa_mask);
    if(native_action(SIGUSR1,&sa,NULL))return 2;
    if(which==4 && pthread_atfork(fork_prepare,fork_parent,fork_child))return 3;
    reserved=peak_signal_policy_choose_reserved_signal();
    uint64_t before=0,after=0;
    native_syscall(SYS_rt_sigprocmask,SIG_SETMASK,0,&before,8);
    sa.sa_handler=SIG_IGN;armed=1;
    int rc=sigaction(reserved,&sa,NULL);
    native_syscall(SYS_rt_sigprocmask,SIG_SETMASK,0,&after,8);
    fprintf(stdout,"handler mode=%d rc=%d delivered=%d success=%d mask_equal=%d armed=%d\n",
        which,rc,delivered,handler_ok,before==after,armed);
    return !(rc==0&&delivered==1&&handler_ok&&before==after&&!armed);
}

static int mask_parity(void)
{
    sigset_t input,old,reference;
    uint64_t empty=0,after=0,expected=0;
    int failures=0;
    const int sig=SIGRTMAX-4;
    reserved=peak_signal_policy_choose_reserved_signal();
    for(int api=0;api<3;api++)for(int kind=0;kind<2;kind++){
        int how=kind?SIG_SETMASK:SIG_BLOCK;
        sigemptyset(&input);sigaddset(&input,sig);sigaddset(&input,SIGUSR2);
        uint64_t bits;memcpy(&bits,&input,8);
        uint64_t start=UINT64_C(1)<<(SIGUSR1-1);
        native_syscall(SYS_rt_sigprocmask,SIG_SETMASK,&start,NULL,8);
        memset(&reference,0xa5,sizeof(reference));
        errno=EDOM;
        int nrc=api==2?(int)native_syscall(SYS_rt_sigprocmask,how,&bits,&reference,8):native_mask(how,&input,&reference);
        int nerr=errno;
        native_syscall(SYS_rt_sigprocmask,SIG_SETMASK,0,&expected,8);
        native_syscall(SYS_rt_sigprocmask,SIG_SETMASK,&start,0,8);
        memset(&old,0xa5,sizeof(old));
        errno=EDOM;
        int rc=api==0?pthread_sigmask(how,&input,&old):api==1?sigprocmask(how,&input,&old):
            (int)syscall(SYS_rt_sigprocmask,how,&bits,&old,8);
        int err=errno;
        native_syscall(SYS_rt_sigprocmask,SIG_SETMASK,0,&after,8);
        int ok=rc==nrc&&err==nerr&&expected==after&&!memcmp(&old,&reference,sizeof(old));
        printf("mask parity api=%d how=%d native=%d/%d wrapped=%d/%d mask=%d oldset=%d\n",
            api,how,nrc,nerr,rc,err,expected==after,!memcmp(&old,&reference,sizeof(old)));
        failures+=!ok;
    }
    native_syscall(SYS_rt_sigprocmask,SIG_SETMASK,&empty,NULL,8);
    return failures!=0;
}


static _Atomic int cancel_cleanup_ok;
static uint64_t cancel_expected, cancel_observed;
static int cancel_native, cancel_unmask;
static _Atomic int unmask_attempted, unmask_returned;
static int cancel_async;
static void cancel_cleanup(void*unused)
{
    (void)unused;uint64_t observed=0;
    int rc=(int)native_syscall(SYS_rt_sigprocmask,SIG_SETMASK,0,&observed,8);
    cancel_observed=observed;
    /* Native asynchronous cancellation may also block its internal
     * SIGCANCEL while running user cleanup; compare application bits there. */
    sigset_t allowed_set; sigfillset(&allowed_set); uint64_t allowed;
    memcpy(&allowed,&allowed_set,sizeof(allowed));
    atomic_store_explicit(&cancel_cleanup_ok,rc==0&&
        (cancel_native ? ((observed&allowed)==(cancel_expected&allowed)) :
                         (observed==cancel_expected)),memory_order_release);
}
extern void peak_test_run_cancel_scope(void (*cleanup)(void*), void (*body)(void*));
static void cancel_body(void*unused)
{
    (void)unused;
    struct sigaction sa={.sa_handler=app_handler};sigemptyset(&sa.sa_mask);
    if(cancel_native) { pause_native(); } else sigaction(candidate,&sa,NULL);
    pthread_testcancel();
}
static void* cancel_worker(void*unused)
{
    (void)unused;role_a=1;
    sigset_t initial;sigemptyset(&initial);sigaddset(&initial,SIGUSR2);
    native_mask(SIG_SETMASK,&initial,NULL);
    native_syscall(SYS_rt_sigprocmask,SIG_SETMASK,0,&cancel_expected,8);
    pthread_setcanceltype(cancel_async?PTHREAD_CANCEL_ASYNCHRONOUS:PTHREAD_CANCEL_DEFERRED,NULL);
    peak_test_run_cancel_scope(cancel_cleanup,cancel_body);
    return NULL;
}
static void cancel_at_unmask(void* mask)
{
    if (role_a) {
        pause_native();
        atomic_store_explicit(&unmask_attempted,1,memory_order_release);
        peak_signal_policy_restore_mask(mask);
        atomic_store_explicit(&unmask_returned,1,memory_order_release);
    } else {
        peak_signal_policy_restore_mask(mask);
    }
}
static int cancellation_case(int async)
{
    cancel_async=async;mode=cancel_unmask?2:0;reserved=peak_signal_policy_choose_reserved_signal();
    candidate=reserved-1;real_sigaction_fn=pause_action;
    if(cancel_unmask)peak_signal_policy_restore_mask_call=cancel_at_unmask;
    pthread_t thread;
    if(pthread_create(&thread,NULL,cancel_worker,NULL))return 2;
    while(!atomic_load_explicit(&entered,memory_order_acquire))sched_yield();
    if(pthread_cancel(thread))return 3;
    atomic_store_explicit(&released,1,memory_order_release);
    void* result=NULL;
    if(pthread_join(thread,&result))return 4;
    struct sigaction next={.sa_handler=SIG_IGN};sigemptyset(&next.sa_mask);
    int after_rc=sigaction(SIGRTMAX-4,&next,NULL);
    int restored=atomic_load_explicit(&cancel_cleanup_ok,memory_order_acquire);
    printf("cancel async=%d canceled=%d restored_mask=%d later_action=%d expected=%llx observed=%llx\n",
         async,result==PTHREAD_CANCELED,restored,after_rc,(unsigned long long)cancel_expected,(unsigned long long)cancel_observed);
    if(cancel_unmask)printf("unmask attempted=%d returned=%d\n",
        atomic_load_explicit(&unmask_attempted,memory_order_acquire),
        atomic_load_explicit(&unmask_returned,memory_order_acquire));
    return !(result==PTHREAD_CANCELED&&restored&&after_rc==0&&
        (!cancel_unmask || (atomic_load_explicit(&unmask_attempted,memory_order_acquire) &&
                            !atomic_load_explicit(&unmask_returned,memory_order_acquire))));
}

/* A pending real application handler may leave the raw unmask call with
 * siglongjmp. No stack-registered cancellation cleanup may survive it. */
static __thread sigjmp_buf escaped;
static _Atomic int jump_returned;
static int jump_native;
static void jump_handler(int sig) { (void)sig; siglongjmp(escaped,1); }
__attribute__((noinline)) static void clobber_old_stack(void)
{
    volatile unsigned char bytes[4096];
    for(size_t i=0;i<sizeof(bytes);i++) bytes[i]=0;
}
static void* jump_worker(void*unused)
{
    (void)unused;
    if(sigsetjmp(escaped,1)==0){
        if (jump_native) {
            uint64_t bit = UINT64_C(1) << (SIGUSR1 - 1);
            native_syscall(SYS_rt_sigprocmask,SIG_BLOCK,&bit,NULL,8);
            native_syscall(SYS_tgkill,getpid(),native_syscall(SYS_gettid),SIGUSR1);
            native_syscall(SYS_rt_sigprocmask,SIG_UNBLOCK,&bit,NULL,8);
        } else {
            struct sigaction sa={.sa_handler=app_handler};sigemptyset(&sa.sa_mask);
            armed=1;
            sigaction(SIGRTMAX-4,&sa,NULL);
        }
        return (void*)1; /* A genuine pending handler must escape. */
    }
    clobber_old_stack();
    atomic_store_explicit(&jump_returned,1,memory_order_release);
    for(;;){pthread_testcancel();sched_yield();}
}
static int jump_cancel_case(void)
{
    struct sigaction sa={.sa_handler=jump_handler};sigemptyset(&sa.sa_mask);
    if(native_action(SIGUSR1,&sa,NULL))return 2;
    pthread_t thread;
    if(pthread_create(&thread,NULL,jump_worker,NULL))return 3;
    while(!atomic_load_explicit(&jump_returned,memory_order_acquire))sched_yield();
    if(pthread_cancel(thread))return 4;
    void* result;
    if(pthread_join(thread,&result))return 5;
    sa.sa_handler=SIG_IGN;
    int rc=sigaction(SIGRTMAX-5,&sa,NULL);
    printf("jump_cancel escaped=1 canceled=%d later_action=%d\n",result==PTHREAD_CANCELED,rc);
    return !(result==PTHREAD_CANCELED&&rc==0);
}
int main(int argc,char**argv)
{
    native_action=dlsym(RTLD_NEXT,"sigaction");
    native_mask=dlsym(RTLD_NEXT,"pthread_sigmask");
    native_syscall=dlsym(RTLD_NEXT,"syscall");
    if(!native_action||!native_mask||!native_syscall||argc!=2)return 2;
    if(!strcmp(argv[1],"disposition"))return collision(0);
    if(!strcmp(argv[1],"mask"))return collision(1);
    if(!strcmp(argv[1],"parity"))return mask_parity();
    if(!strcmp(argv[1],"cancel-async"))return cancellation_case(1);
    if(!strcmp(argv[1],"cancel-native")){cancel_native=1;return cancellation_case(1);}
    if(!strcmp(argv[1],"cancel-unmask")){cancel_unmask=1;return cancellation_case(1);}
    if(!strcmp(argv[1],"cancel-deferred"))return cancellation_case(0);
    if(!strcmp(argv[1],"jump-cancel"))return jump_cancel_case();
    if(!strcmp(argv[1],"jump-native")){jump_native=1;return jump_cancel_case();}
    if(argv[1][0]>='0'&&argv[1][0]<='4')return handler_case(argv[1][0]-'0');
    return 2;
}
