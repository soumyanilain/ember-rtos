/* Ember RTOS: a small preemptive kernel for ARM Cortex-M3.
 *
 * Everything is statically allocated: the application owns every task, stack,
 * mutex and queue, and the kernel never calls malloc.
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define EM_PRIORITIES   32           /* 0 is the idle task, 31 is the most urgent */
#define EM_FOREVER      UINT32_MAX
#define EM_INITIAL_TICKS ((uint32_t)-1000) /* the tick counter wraps one second after boot, so
                                             wrap-around bugs show up at once and not after 49 days */
/* No-access MPU region at the bottom of each stack.
 *
 * 32 bytes looks like enough to notice an overflow, but the CPU then pushes a 32-byte
 * exception frame below the stack pointer, and that frame can land underneath a thin
 * guard, in someone else's memory. 128 bytes leaves room for the frame plus about 90
 * bytes of locals that a function reserved but had not written yet. */
#define EM_GUARD_BYTES  128u

typedef enum { EM_OK = 0, EM_TIMEOUT, EM_NOT_OWNER, EM_WOULD_BLOCK } em_status;

typedef enum { EM_UNUSED, EM_READY, EM_DELAYED, EM_BLOCKED, EM_DEAD } em_state;

struct em_mutex;

typedef struct em_task {
    uint32_t *sp;                    /* must stay first: the PendSV handler uses offset 0 */
    uint32_t guard;                  /* must stay second: address of this stack's guard region */
    struct em_task *next, *prev;     /* links in a ready list or a wait list */
    struct em_task *timer_next;      /* link in the sorted timeout list */
    struct em_task **waiting_on;     /* head of the wait list we are blocked in, if any */
    struct em_mutex *blocked_mutex;  /* the mutex we are waiting for, if any */
    struct em_mutex *held;           /* mutexes we own */
    uint32_t wake_tick;
    uint32_t switches;               /* how many times we have been switched in */
    uint32_t run_ticks;              /* ticks that found us running */
    void *message;                   /* buffer for a direct queue hand-off */
    uint32_t *stack;
    uint32_t stack_words;
    const char *name;
    uint8_t priority;                /* effective, possibly inherited */
    uint8_t base_priority;           /* as created */
    uint8_t state;
    uint8_t in_timer_list;
    uint8_t id;
    volatile uint8_t wake_status;
} em_task;

typedef struct em_mutex {
    em_task *owner;
    em_task *waiters;                /* sorted, most urgent first */
    struct em_mutex *next_held;
} em_mutex;

typedef struct { uint32_t count, limit; em_task *waiters; } em_sem;

typedef struct {
    uint8_t *buffer;
    uint32_t item_size, capacity, count, head;
    em_task *receivers, *senders;
} em_queue;

/* A stack must be a power-of-two-aligned array so its guard fits an MPU region. */
#define EM_STACK(name, words) \
    static uint32_t name[(words)] __attribute__((aligned(EM_GUARD_BYTES), section(".stacks")))

/* ---- tasks ---- */
void em_init(void);
void em_task_create(em_task *t, const char *name, void (*entry)(void *), void *arg,
                    uint32_t *stack, size_t stack_bytes, uint8_t priority);
void em_start(uint32_t cpu_hz, uint32_t tick_hz) __attribute__((noreturn));
void em_sleep(uint32_t ticks);
void em_sleep_until(uint32_t *last_wake, uint32_t period);  /* drift-free periodic tasks */
void em_yield(void);
uint32_t em_ticks(void);
em_task *em_self(void);
uint32_t em_stack_unused(const em_task *t);                 /* bytes never touched */

/* ---- mutexes: priority inheritance, not recursive, task context only ---- */
void em_mutex_init(em_mutex *m);
em_status em_mutex_lock(em_mutex *m, uint32_t timeout);
em_status em_mutex_unlock(em_mutex *m);
void em_set_priority_inheritance(bool on);                  /* only so demos can show it off */

/* ---- counting semaphores: give works from interrupts ---- */
void em_sem_init(em_sem *s, uint32_t initial, uint32_t limit);
em_status em_sem_take(em_sem *s, uint32_t timeout);
void em_sem_give(em_sem *s);

/* ---- queues of fixed-size messages, copied by value: send with timeout 0 works from interrupts ---- */
void em_queue_init(em_queue *q, void *buffer, uint32_t item_size, uint32_t capacity);
em_status em_queue_send(em_queue *q, const void *item, uint32_t timeout);
em_status em_queue_receive(em_queue *q, void *item, uint32_t timeout);

/* ---- introspection ---- */
extern em_task *em_all_tasks[];
extern uint32_t em_task_count;
void em_on_task_fault(em_task *t, uint32_t cfsr, uint32_t address);  /* weak hook */
void em_panic(const char *why) __attribute__((noreturn));            /* weak hook */

/* ---- trace: a ring buffer in RAM that a debugger (or the web demo) reads live ---- */
typedef enum {
    EM_TR_SWITCH = 1, EM_TR_BLOCK_MUTEX, EM_TR_LOCK, EM_TR_UNLOCK, EM_TR_PRIORITY, EM_TR_FAULT, EM_TR_USER
} em_trace_kind;
typedef struct { uint32_t cycle; uint8_t kind, task; uint16_t arg; } em_trace_event;
#define EM_TRACE_LEN 1024u
extern em_trace_event em_trace_buf[EM_TRACE_LEN];
extern volatile uint32_t em_trace_head;
void em_trace(em_trace_kind kind, uint8_t task, uint16_t arg);
