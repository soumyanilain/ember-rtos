/* Kernel test suite. Runs on the target (QEMU or the simulator) and reports
 * through semihosting. The exit code is the number of failed checks. */
#include "../drivers/nvic.h"
#include "../kernel/ember.h"
#include "../kernel/port.h"

/* ---- tiny test framework ---- */
static int semihost(int op, const void *arg) {
    register int r0 __asm__("r0") = op;
    register const void *r1 __asm__("r1") = arg;
    __asm__ volatile("bkpt 0xAB" : "+r"(r0) : "r"(r1) : "memory");
    return r0;
}
static void put(const char *s) { semihost(4, s); }
static void put_dec(uint32_t v) {
    char b[11], *p = b + 10;
    *p = 0;
    do *--p = (char)('0' + v % 10); while (v /= 10);
    put(p);
}
static uint32_t checks, failures;
static void check(bool ok, const char *what, int line) {
    checks++;
    if (ok) return;
    failures++;
    put("    FAILED line "); put_dec((uint32_t)line); put(": "); put(what); put("\n");
}
#define CHECK(x) check((x), #x, __LINE__)
void em_panic(const char *why) {
    put("PANIC: "); put(why); put("\n");
    uint32_t block[2] = {0x20026, 99};
    semihost(0x20, block);
    for (;;) {}
}

/* Helper tasks; every test creates the ones it needs and lets them finish. */
#define HELPERS 6
static em_task helper[HELPERS];
static uint32_t helper_stack[HELPERS][128] __attribute__((aligned(EM_GUARD_BYTES), section(".stacks")));
static void spawn(int i, const char *name, void (*fn)(void *), void *arg, uint8_t prio) {
    em_task_create(&helper[i], name, fn, arg, helper_stack[i], sizeof helper_stack[i], prio);
}
#define TESTER_PRIORITY 10

static char trace_log[64];
static volatile uint32_t log_n;
static void note(char c) { const uint32_t s = port_lock(); trace_log[log_n] = c; log_n = log_n + 1; trace_log[log_n] = 0; port_unlock(s); }
static void clear_log(void) { log_n = 0; trace_log[0] = 0; }
static bool logged(const char *want) {
    const char *a = trace_log;
    while (*a && *a == *want) a++, want++;
    if (*a == *want) return true;
    put("    log was "); put(trace_log); put("\n");
    return false;
}
static void spin_until(volatile uint32_t *flag) { while (!*flag) {} }

/* ---- scheduling ---- */
static void note_arg(void *c) { note((char)(uint32_t)c); }

static void test_priority_order(void) {
    clear_log();
    spawn(0, "lo", note_arg, (void *)'c', 5);
    spawn(1, "hi", note_arg, (void *)'a', 20);   /* preempts us inside em_task_create */
    note('b');
    em_sleep(2);
    CHECK(logged("abc"));
    CHECK(helper[0].state == EM_DEAD && helper[1].state == EM_DEAD);   /* returning is fine */
}

static volatile uint32_t progress[2], stop;
static void spinner(void *i) { while (!stop) progress[(uint32_t)i]++; }
static void test_round_robin(void) {
    stop = progress[0] = progress[1] = 0;
    spawn(0, "s0", spinner, (void *)0, 5);
    spawn(1, "s1", spinner, (void *)1, 5);
    em_sleep(20);
    CHECK(progress[0] > 0 && progress[1] > 0);
    CHECK(helper[0].switches >= 5 && helper[1].switches >= 5);
    stop = 1;
    em_sleep(3);
}

static void sleeper(void *ms) { em_sleep((uint32_t)ms); note((char)('0' + (uint32_t)ms / 10)); }
static void test_sleep(void) {
    clear_log();
    spawn(0, "z3", sleeper, (void *)30, 12);
    spawn(1, "z1", sleeper, (void *)10, 12);
    spawn(2, "z2", sleeper, (void *)20, 12);
    const uint32_t t0 = em_ticks();
    em_sleep(40);
    CHECK(em_ticks() - t0 == 40);
    CHECK(logged("123"));
}

static void test_no_drift(void) {
    uint32_t wake = em_ticks();
    const uint32_t t0 = wake;
    for (int i = 0; i < 10; i++) {
        em_sleep_until(&wake, 5);
        const uint32_t now = em_ticks();
        while (em_ticks() - now < 2) {}          /* the work takes 2 ticks out of each 5 */
    }
    CHECK(wake - t0 == 50);
    CHECK(em_ticks() - t0 <= 53);
}

/* Fill every callee-saved register with a pattern, get preempted a lot, and look again. */
static volatile uint32_t corrupt, reg_loops;
static void register_keeper(void *seed) {
    uint32_t bad = 0;
    while (!stop) {
        uint32_t s = (uint32_t)seed;
        __asm__ volatile(
            "add r4, %1, #4\n add r5, %1, #5\n add r6, %1, #6\n add r8, %1, #8\n"
            "add r9, %1, #9\n add r10, %1, #10\n add r11, %1, #11\n mov r12, #400\n"
            "1: subs r12, #1\n bne 1b\n"
            "sub r4, %1\n sub r5, %1\n sub r6, %1\n sub r8, %1\n sub r9, %1\n sub r10, %1\n sub r11, %1\n"
            "cmp r4, #4\n itttt eq\n cmpeq r5, #5\n cmpeq r6, #6\n cmpeq r8, #8\n cmpeq r9, #9\n"
            "itt eq\n cmpeq r10, #10\n cmpeq r11, #11\n"
            "it ne\n addne %0, #1\n"
            : "+r"(bad) : "r"(s) : "r4", "r5", "r6", "r8", "r9", "r10", "r11", "r12", "cc");
        reg_loops++;
        if (bad) corrupt = corrupt + 1;
    }
}
static void test_registers_survive(void) {
    stop = corrupt = 0;
    for (uint32_t i = 0; i < 4; i++) spawn((int)i, "regs", register_keeper, (void *)(0x1111 * (i + 1)), 5);
    em_sleep(100);
    stop = 1;
    em_sleep(6);
    CHECK(reg_loops > 100);
    CHECK(corrupt == 0);
}

/* ---- semaphores ---- */
static em_sem sem;
static void taker(void *c) { em_sem_take(&sem, EM_FOREVER); note((char)(uint32_t)c); }
static void test_semaphore(void) {
    em_sem_init(&sem, 2, 3);
    CHECK(em_sem_take(&sem, 0) == EM_OK && em_sem_take(&sem, 0) == EM_OK);
    CHECK(em_sem_take(&sem, 0) == EM_WOULD_BLOCK);
    const uint32_t t0 = em_ticks();
    CHECK(em_sem_take(&sem, 7) == EM_TIMEOUT);
    CHECK(em_ticks() - t0 == 7);
    for (int i = 0; i < 9; i++) em_sem_give(&sem);
    CHECK(sem.count == 3);                       /* the limit holds */
    em_sem_init(&sem, 0, 3);
    clear_log();
    spawn(0, "t1", taker, (void *)'x', 11);
    spawn(1, "t2", taker, (void *)'y', 13);      /* most urgent waiter goes first */
    spawn(2, "t3", taker, (void *)'z', 11);      /* first come, first served among equals */
    em_sem_give(&sem); em_sem_give(&sem); em_sem_give(&sem);
    CHECK(logged("yxz"));
}

void irq31_handler(void) { note('i'); em_sem_give(&sem); note('j'); }
static void test_give_from_interrupt(void) {
    em_sem_init(&sem, 0, 1);
    clear_log();
    nvic_enable(31, 0x80);
    spawn(0, "isr", taker, (void *)'t', 20);
    nvic_pend(31);
    __asm__ volatile("dsb\n isb");
    note('m');
    CHECK(logged("ijtm"));                       /* the handler finishes, then the woken task, then us */
}

/* ---- mutexes ---- */
static em_mutex mutex, mutex2;
static volatile uint32_t shared, finished;
static void incrementer(void *arg) {
    (void)arg;
    for (int i = 0; i < 50; i++) {
        em_mutex_lock(&mutex, EM_FOREVER);
        const uint32_t v = shared;
        if (i % 7 == 0) em_sleep(1); else em_yield();   /* invite a race */
        shared = v + 1;
        em_mutex_unlock(&mutex);
    }
    finished = finished + 1;
}
static void test_mutual_exclusion(void) {
    em_mutex_init(&mutex);
    shared = finished = 0;
    for (int i = 0; i < 4; i++) spawn(i, "inc", incrementer, NULL, (uint8_t)(4 + i));
    while (finished < 4) em_sleep(5);
    CHECK(shared == 200);
}

static void holder(void *ms) {
    em_mutex_lock(&mutex, EM_FOREVER);
    em_sleep((uint32_t)ms);
    em_mutex_unlock(&mutex);
}
static void test_mutex_errors(void) {
    em_mutex_init(&mutex);
    spawn(0, "hold", holder, (void *)20, 12);
    CHECK(em_mutex_lock(&mutex, 0) == EM_WOULD_BLOCK);
    CHECK(em_mutex_unlock(&mutex) == EM_NOT_OWNER);
    CHECK(em_mutex_lock(&mutex, 5) == EM_TIMEOUT);
    CHECK(em_mutex_lock(&mutex, 50) == EM_OK);
    CHECK(em_mutex_unlock(&mutex) == EM_OK);
}

/* Low holds the mutex, high wants it, medium only wants the CPU. */
static volatile uint32_t release_low;
static void pi_low(void *arg) {
    (void)arg;
    em_mutex_lock(&mutex, EM_FOREVER);
    note('L');
    spin_until(&release_low);
    note('l');
    em_mutex_unlock(&mutex);
    note('.');
}
static void pi_high(void *arg) { (void)arg; em_mutex_lock(&mutex, EM_FOREVER); note('H'); em_mutex_unlock(&mutex); }
static void pi_medium(void *arg) { (void)arg; note('M'); }
static void inversion(bool inherit) {
    em_mutex_init(&mutex);
    em_set_priority_inheritance(inherit);
    clear_log();
    release_low = 0;
    spawn(0, "low", pi_low, NULL, 3);
    em_sleep(2);                                 /* low now holds the mutex */
    spawn(1, "high", pi_high, NULL, 9);
    em_sleep(2);                                 /* high is now blocked on it */
    CHECK(helper[0].priority == (inherit ? 9 : 3));
    spawn(2, "med", pi_medium, NULL, 6);
    release_low = 1;
    em_sleep(5);
    CHECK(helper[0].priority == 3);              /* back to its own priority */
    CHECK(logged(inherit ? "LlHM." : "LMlH."));
    em_set_priority_inheritance(true);
}
static void test_inheritance_on(void) { inversion(true); }
static void test_inheritance_off(void) { inversion(false); }

/* A holds m1. B holds m2 and waits for m1. C waits for m2. C's urgency must reach A. */
static void chain_a(void *arg) { (void)arg; em_mutex_lock(&mutex, EM_FOREVER); spin_until(&release_low); em_mutex_unlock(&mutex); }
static void chain_b(void *arg) {
    (void)arg;
    em_mutex_lock(&mutex2, EM_FOREVER);
    em_mutex_lock(&mutex, EM_FOREVER);
    em_mutex_unlock(&mutex);
    em_mutex_unlock(&mutex2);
}
static volatile uint32_t chain_status;
static void chain_c(void *timeout) {
    chain_status = em_mutex_lock(&mutex2, (uint32_t)timeout);
    if (chain_status == EM_OK) em_mutex_unlock(&mutex2);
}
static void test_inheritance_chain(void) {
    em_mutex_init(&mutex); em_mutex_init(&mutex2);
    release_low = 0;
    spawn(0, "A", chain_a, NULL, 3); em_sleep(2);
    spawn(1, "B", chain_b, NULL, 5); em_sleep(2);
    CHECK(helper[0].priority == 5);
    spawn(2, "C", chain_c, (void *)10, 9); em_sleep(2);
    CHECK(helper[1].priority == 9);
    CHECK(helper[0].priority == 9);              /* passed on through B */
    em_sleep(15);                                /* C gives up */
    CHECK(chain_status == EM_TIMEOUT);
    CHECK(helper[1].priority == 5);
    CHECK(helper[0].priority == 5);              /* and the loan is withdrawn from both */
    release_low = 1;
    em_sleep(5);
    CHECK(helper[0].state == EM_DEAD && helper[1].state == EM_DEAD);
}

/* ---- queues ---- */
static em_queue queue;
static uint32_t queue_storage[4];
static void slow_receiver(void *arg) {
    (void)arg;
    uint32_t v;
    for (int i = 0; i < 6; i++) { em_sleep(2); em_queue_receive(&queue, &v, EM_FOREVER); note((char)('0' + v)); }
}
static void test_queue(void) {
    uint32_t v = 0;
    em_queue_init(&queue, queue_storage, 4, 4);
    const uint32_t t0 = em_ticks();
    CHECK(em_queue_receive(&queue, &v, 6) == EM_TIMEOUT && em_ticks() - t0 == 6);
    for (uint32_t i = 0; i < 4; i++) CHECK(em_queue_send(&queue, &i, 0) == EM_OK);
    CHECK(em_queue_send(&queue, &v, 0) == EM_WOULD_BLOCK);
    CHECK(em_queue_send(&queue, &v, 3) == EM_TIMEOUT);
    clear_log();
    spawn(0, "recv", slow_receiver, NULL, 12);
    for (uint32_t i = 4; i < 6; i++) CHECK(em_queue_send(&queue, &i, EM_FOREVER) == EM_OK);
    em_sleep(20);
    CHECK(logged("012345"));                     /* order survives blocked senders */
}

static volatile uint32_t sum_in, sum_out;
static void producer(void *base) {
    for (uint32_t i = 0; i < 100; i++) {
        const uint32_t v = (uint32_t)base + i;
        em_queue_send(&queue, &v, EM_FOREVER);
        const uint32_t s = port_lock(); sum_in += v; port_unlock(s);
        if (i % 9 == 0) em_sleep(1);
    }
    finished = finished + 1;
}
static void consumer(void *arg) {
    (void)arg;
    uint32_t v;
    while (em_queue_receive(&queue, &v, 100) == EM_OK) {
        const uint32_t s = port_lock(); sum_out += v; port_unlock(s);
    }
    finished = finished + 1;
}
static void test_queue_stress(void) {
    em_queue_init(&queue, queue_storage, 4, 4);
    sum_in = sum_out = finished = 0;
    spawn(0, "p0", producer, (void *)1000, 6); spawn(1, "p1", producer, (void *)5000, 8);
    spawn(2, "c0", consumer, NULL, 7);         spawn(3, "c1", consumer, NULL, 5);
    while (finished < 4) em_sleep(10);
    CHECK(sum_in == 100u * 6000 + 2 * 4950 && sum_out == sum_in);
}

/* ---- faults ---- */
static volatile uint32_t last_cfsr, fault_count;
void em_on_task_fault(em_task *t, uint32_t cfsr, uint32_t address) {
    (void)t; (void)address;
    last_cfsr = cfsr;
    fault_count = fault_count + 1;
}
static volatile uint32_t never = 0xFFFFFFFF;
__attribute__((noinline)) static uint32_t recurse(uint32_t n) {
    volatile uint32_t pad[3] = {n, n, n};
    if (n == never) return 0;
    return recurse(n + 1) + pad[n % 3];
}
static void overflow(void *take_mutex) {
    if (take_mutex) em_mutex_lock(&mutex, EM_FOREVER);
    recurse(0);
}
static void test_stack_overflow(void) {
    em_mutex_init(&mutex);
    fault_count = 0;
    uint32_t *below = helper_stack[0] + 127;     /* last word of the stack underneath */
    spawn(1, "deep", overflow, (void *)1, 20);
    CHECK(fault_count == 1 && (last_cfsr & 0xFF));   /* a MemManage fault */
    CHECK(helper[1].state == EM_DEAD);
    const uint32_t before = *below;
    CHECK(em_mutex_lock(&mutex, 0) == EM_OK);    /* a dead task's mutex is released */
    em_mutex_unlock(&mutex);
    spawn(1, "deep", overflow, NULL, 20);        /* the task can be created again */
    CHECK(fault_count == 2 && *below == before); /* and the neighbour was never touched */
}

/* When a store hits the guard, the CPU pushes a 32-byte exception frame below the stack
 * pointer. If the guard is too thin, that frame lands underneath it, in someone else's
 * memory. So: overflow from every alignment, and check a canary just below the stack. */
__attribute__((naked)) static void creep_down(void *start) {
    (void)start;
    __asm__ volatile("mov sp, r0\n 1: sub sp, #24\n str r0, [sp, #20]\n b 1b");  /* 24-byte frames, top word written */
}
static void test_guard_is_thick_enough(void) {
    uint32_t *const canary = helper_stack[0] + 128 - 16;      /* top 64 bytes of the stack below */
    uint32_t *const stack = helper_stack[1];
    fault_count = 0;
    for (uint32_t offset = 0; offset < 24; offset += 4) {
        for (int i = 0; i < 16; i++) canary[i] = 0xC0DEC0DE;
        spawn(1, "creep", creep_down, (uint8_t *)(stack + 64) + offset, 20);
        bool intact = true;
        for (int i = 0; i < 16; i++) intact = intact && canary[i] == 0xC0DEC0DE;
        CHECK(intact);
    }
    CHECK(fault_count == 6);
}

/* Leave almost no stack, then get preempted: now PendSV itself hits the guard. */
__attribute__((naked)) static void tight_task(void *arg) {
    (void)arg;
    __asm__ volatile("ldr r1, =helper_stack + 512 + 128 + 40\n mov sp, r1\n 1: b 1b\n .ltorg");
}
static void test_overflow_in_context_switch(void) {
    fault_count = 0;
    spawn(1, "tight", tight_task, NULL, 5);
    em_sleep(3);
    CHECK(fault_count == 1 && helper[1].state == EM_DEAD);
}
static void wild(void *arg) { (void)arg; REG32(0x60000000) = 1; }
static void test_bad_pointer(void) {
    fault_count = 0;
    spawn(0, "wild", wild, NULL, 20);
    CHECK(fault_count == 1 && (last_cfsr & 0x8200) == 0x8200 && helper[0].state == EM_DEAD);
}

/* The counter starts 1000 ticks before it wraps, so this happens once per run. */
static void test_tick_wrap(void) {
    const uint32_t left = 0u - em_ticks();
    CHECK(left > 20 && left <= 1000);            /* the tests above must fit in the first second */
    em_sleep(left - 10);
    clear_log();
    spawn(0, "late", sleeper, (void *)30, 12);   /* due after the wrap */
    const uint32_t t0 = em_ticks();
    em_sleep(5);                                 /* due before it */
    CHECK(em_ticks() - t0 == 5 && logged(""));
    em_sleep(35);
    CHECK(em_ticks() - t0 == 40 && em_ticks() < t0 && logged("3"));
}

/* ---- runner ---- */
static const struct { const char *name; void (*fn)(void); } tests[] = {
    {"tasks run in priority order, and may return", test_priority_order},
    {"equal priorities share the CPU", test_round_robin},
    {"sleep is exact and wakes in order", test_sleep},
    {"periodic tasks do not drift", test_no_drift},
    {"registers survive preemption", test_registers_survive},
    {"semaphore: count, limit, timeout, wake order", test_semaphore},
    {"semaphore given from an interrupt", test_give_from_interrupt},
    {"mutex: four tasks, no lost updates", test_mutual_exclusion},
    {"mutex: errors and timeouts", test_mutex_errors},
    {"priority inheritance bounds the wait", test_inheritance_on},
    {"without it, priority inversion happens", test_inheritance_off},
    {"inheritance follows a chain and is withdrawn", test_inheritance_chain},
    {"queue: order, blocking, timeouts", test_queue},
    {"queue: two producers, two consumers", test_queue_stress},
    {"stack overflow kills only the guilty task", test_stack_overflow},
    {"overflow never leaks past the guard", test_guard_is_thick_enough},
    {"overflow during the context switch itself", test_overflow_in_context_switch},
    {"bad pointer kills only the guilty task", test_bad_pointer},
    {"timeouts survive the tick counter wrapping", test_tick_wrap},
};

static void tester(void *arg) {
    (void)arg;
    for (uint32_t i = 0; i < sizeof tests / sizeof *tests; i++) {
        const uint32_t before = failures;
        tests[i].fn();
        put(failures == before ? "ok    " : "FAIL  "); put(tests[i].name); put("\n");
    }
    put_dec(sizeof tests / sizeof *tests); put(" tests, "); put_dec(checks); put(" checks, ");
    put_dec(failures); put(" failed\n");
    uint32_t block[2] = {0x20026, failures};
    semihost(0x20, block);
}

static em_task tester_task;
EM_STACK(tester_stack, 512);
int main(void) {
    em_init();
    em_task_create(&tester_task, "tester", tester, NULL, tester_stack, sizeof tester_stack, TESTER_PRIORITY);
    em_start(25000000, 1000);
}
