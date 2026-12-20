/*
 * probe8.c - can we READ the gs base?  (Wine does it, and it changes the design)
 *
 * wine/dlls/ntdll/unix/signal_x86_64.c, mac_thread_gsbase():
 *     thread_info(self, THREAD_IDENTIFIER_INFO, &tiinfo, &count) -> tiinfo.thread_handle
 *
 * If thread_handle really is the TSD/gs base, then a swap is reversible:
 * guest code runs with %gs = Linux TLS, and the trap handler can switch back to
 * Darwin's TCB, call libc freely, and switch back before resuming the guest.
 * That is exactly Wine's "swap GSBASE between the TEB and macOS TSD" model.
 */
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <mach/mach.h>
#include <mach/thread_act.h>
#include <mach/thread_info.h>
#include <sys/mman.h>
#include <sys/wait.h>

#define SYS_thread_fast_set_cthread_self64 0x3000003L

static inline long raw(long nr, long a1, long a2, long a3)
{
    long ret;
    __asm__ volatile("syscall" : "=a"(ret) : "a"(nr), "D"(a1), "S"(a2), "d"(a3) : "rcx", "r11", "memory");
    return ret;
}
static inline uint64_t gs0(void) { uint64_t v; __asm__ volatile("movq %%gs:0, %0" : "=r"(v)); return v; }

static uint64_t tsd_base_of(thread_t th)
{
    struct thread_identifier_info ti;
    mach_msg_type_number_t cnt = THREAD_IDENTIFIER_INFO_COUNT;
    kern_return_t kr = thread_info(th, THREAD_IDENTIFIER_INFO, (thread_info_t)&ti, &cnt);
    if (kr != KERN_SUCCESS) return 0;
    return (uint64_t)ti.thread_handle;
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("=== ilinux probe8: reading the gs base via thread_info ===\n");

    thread_t me = pthread_mach_thread_np(pthread_self());
    uint64_t tcb = tsd_base_of(me);
    printf("thread_info(THREAD_IDENTIFIER_INFO).thread_handle = 0x%llx\n", (unsigned long long)tcb);
    printf("pthread_self() = %p   [gs:0] = 0x%llx\n",
           (void *)pthread_self(), (unsigned long long)gs0());

    void *raw2 = mmap(NULL, 0x2000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    uint64_t page = (uint64_t)raw2 + 0x1000;

    raw(SYS_thread_fast_set_cthread_self64, (long)page, 0, 0);
    uint64_t tcb2 = tsd_base_of(me);
    printf("after gs := 0x%llx : thread_handle = 0x%llx  -> %s\n",
           (unsigned long long)page, (unsigned long long)tcb2,
           tcb2 == page ? "*** thread_handle IS the gs base ***" : "no, it is something else");

    raw(SYS_thread_fast_set_cthread_self64, (long)tcb, 0, 0);
    printf("restored to 0x%llx : [gs:0] = 0x%llx, pthread_self() = %p -> %s\n",
           (unsigned long long)tcb, (unsigned long long)gs0(), (void *)pthread_self(),
           gs0() == (uint64_t)pthread_self() ? "HOST TCB RESTORED CLEANLY" : "mismatch");
    printf("libc after the round trip: %s\n", malloc(16) ? "works" : "BROKEN");

    printf("=== done ===\n");
    return 0;
}
