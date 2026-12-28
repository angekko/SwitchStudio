// Tiny host implementation of the libnx primitives used by sys-studio.
// Time runs SIM_SPEED times faster than real time, so a 20 s timeout is tested in 2 s.
#pragma once
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>
#include <switch.h>

#undef L_SET // glibc macro that clashes with live_control.h

static uint64_t g_sim_speed = 10; // 60 fps scenarios run slower, so PC scheduling noise is not mistaken for lost pictures
#define SIM_SPEED g_sim_speed

static uint64_t sim_real_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}
static uint64_t g_sim_t0;
static uint64_t sim_ns(void) { return (sim_real_ns() - g_sim_t0) * SIM_SPEED + 1000000000ULL; }
static uint64_t sim_ms(void) { return sim_ns() / 1000000ULL; }

void *sim_tls(void) { static __thread _Alignas(16) unsigned char tls[0x200]; return tls; }
uint64_t sim_tick(void) { return armNsToTicks(sim_ns()); }

void svcSleepThread(s64 ns) {
    if (ns <= 0) { sched_yield(); return; }
    uint64_t r = (uint64_t)ns / SIM_SPEED;
    struct timespec ts = { (time_t)(r / 1000000000ULL), (long)(r % 1000000000ULL) };
    nanosleep(&ts, NULL);
}
static void sim_sleep_ms(uint64_t ms) { svcSleepThread((s64)(ms * 1000000ULL)); }

void mutexLock(Mutex *m)   { while (__atomic_exchange_n(m, 1u, __ATOMIC_ACQUIRE)) usleep(20); }
void mutexUnlock(Mutex *m) { __atomic_store_n(m, 0u, __ATOMIC_RELEASE); }

static struct { pthread_mutex_t mu; pthread_cond_t cv; bool set; } g_sim_ev[32];
static unsigned g_sim_nev = 1;
Result eventCreate(Event *t, bool autoclear) {
    unsigned i = __atomic_fetch_add(&g_sim_nev, 1, __ATOMIC_SEQ_CST);
    pthread_condattr_t a;
    pthread_condattr_init(&a);
    pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
    pthread_mutex_init(&g_sim_ev[i].mu, NULL);
    pthread_cond_init(&g_sim_ev[i].cv, &a);
    t->revent = i; t->wevent = i; t->autoclear = autoclear;
    return 0;
}
void eventClose(Event *t) { (void)t; }
Result eventFire(Event *t) {
    pthread_mutex_lock(&g_sim_ev[t->revent].mu);
    g_sim_ev[t->revent].set = true;
    pthread_cond_broadcast(&g_sim_ev[t->revent].cv);
    pthread_mutex_unlock(&g_sim_ev[t->revent].mu);
    return 0;
}
Result eventClear(Event *t) {
    pthread_mutex_lock(&g_sim_ev[t->revent].mu);
    g_sim_ev[t->revent].set = false;
    pthread_mutex_unlock(&g_sim_ev[t->revent].mu);
    return 0;
}
Result eventWait(Event *t, u64 timeout) {
    uint64_t end = sim_real_ns() + (timeout == UINT64_MAX ? 3600000000000ULL : timeout / SIM_SPEED);
    struct timespec ts = { (time_t)(end / 1000000000ULL), (long)(end % 1000000000ULL) };
    Result rc = 0;
    pthread_mutex_lock(&g_sim_ev[t->revent].mu);
    while (!g_sim_ev[t->revent].set) {
        if (pthread_cond_timedwait(&g_sim_ev[t->revent].cv, &g_sim_ev[t->revent].mu, &ts) == ETIMEDOUT) {
            rc = KERNELRESULT(TimedOut);
            break;
        }
    }
    if (!rc && t->autoclear) g_sim_ev[t->revent].set = false;
    pthread_mutex_unlock(&g_sim_ev[t->revent].mu);
    return rc;
}

typedef struct { ThreadFunc fn; void *arg; } SimThread;
static void *sim_thread_tramp(void *p) { SimThread s = *(SimThread *)p; free(p); s.fn(s.arg); return NULL; }
Result threadCreate(Thread *t, ThreadFunc entry, void *arg, void *stack, size_t sz, int prio, int cpu) {
    (void)stack; (void)sz; (void)prio; (void)cpu;
    SimThread *s = malloc(sizeof *s);
    s->fn = entry; s->arg = arg;
    t->stack_mem = s;
    return 0;
}
Result threadStart(Thread *t) {
    pthread_t p;
    pthread_create(&p, NULL, sim_thread_tramp, t->stack_mem);
    pthread_detach(p);
    return 0;
}
Result threadClose(Thread *t) { (void)t; return 0; }

static u32 g_sim_hosver = MAKEHOSVERSION(23, 6, 0);
u32  hosversionGet(void) { return g_sim_hosver; }
void hosversionSet(u32 v) { g_sim_hosver = v; }

static int g_checks_failed;
#define CHECK(cond, ...) do { \
    bool ok_ = (cond); \
    printf("    %s ", ok_ ? "ok  " : "FAIL"); printf(__VA_ARGS__); printf("\n"); \
    if (!ok_) g_checks_failed++; \
} while (0)
