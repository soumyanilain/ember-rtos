/* Scheduler, timeouts, mutexes, semaphores and queues. No hardware access here. */
#include "ember.h"
#include "port.h"

#define MAX_TASKS 16
#define STACK_FILL 0xE3BE12E3u         /* painted on unused stack to measure high-water marks */

void em_kill_current(uint32_t cfsr, uint32_t address);

em_task *em_current;                   /* read by the PendSV handler */
em_task *em_all_tasks[MAX_TASKS];
uint32_t em_task_count;

static em_task *ready[EM_PRIORITIES];  /* one circular list per priority */
static uint32_t ready_mask;            /* bit p set = ready[p] is not empty */
static em_task *timers;                /* sorted by wake_tick */
static volatile uint32_t tick;         /* wraps; compare with signed differences only */
static bool inheritance = true;
static bool started;

static em_task idle_task;
EM_STACK(idle_stack, 96);

/* ------------------------------------------------------------------ trace */

em_trace_event em_trace_buf[EM_TRACE_LEN];
volatile uint32_t em_trace_head;

void em_trace(em_trace_kind kind, uint8_t task, uint16_t arg) {
    const uint32_t s = port_lock();
    em_trace_buf[em_trace_head % EM_TRACE_LEN] = (em_trace_event){port_cycles(), (uint8_t)kind, task, arg};
    em_trace_head = em_trace_head + 1;
    port_unlock(s);
}

/* ------------------------------------------------------------- ready lists */

static void ready_insert(em_task *t) {
    em_task **head = &ready[t->priority];
    t->state = EM_READY;
    if (*head) {                       /* add at the tail, just behind the head */
        t->next = *head;
        t->prev = (*head)->prev;
        t->prev->next = t;
        t->next->prev = t;
    } else {
        *head = t->next = t->prev = t;
        ready_mask |= 1u << t->priority;
    }
}

static void ready_remove(em_task *t) {
    em_task **head = &ready[t->priority];
    if (t->next == t) {
        *head = NULL;
        ready_mask &= ~(1u << t->priority);
    } else {
        t->prev->next = t->next;
        t->next->prev = t->prev;
        if (*head == t) *head = t->next;
    }
}

/* O(1): count-leading-zeros on the bitmap finds the most urgent non-empty list. */
static em_task *most_urgent(void) { return ready[31 - __builtin_clz(ready_mask)]; }

static void reschedule(void) {
    if (started && most_urgent() != em_current) port_request_switch();
}

/* Called from PendSV with kernel interrupts masked. */
void em_schedule(void) {
    em_task *t = most_urgent();
    if (t != em_current) {
        t->switches++;
        em_trace(EM_TR_SWITCH, t->id, t->priority);
    }
    em_current = t;
}

/* -------------------------------------------------------------- wait lists */

static void wait_insert(em_task **head, em_task *t) {
    em_task **p = head;
    while (*p && (*p)->priority >= t->priority) p = &(*p)->next;  /* FIFO among equals */
    t->next = *p;
    *p = t;
    t->waiting_on = head;
}

static void wait_remove(em_task *t) {
    for (em_task **p = t->waiting_on; *p; p = &(*p)->next)
        if (*p == t) {
            *p = t->next;
            break;
        }
    t->waiting_on = NULL;
}

/* ---------------------------------------------------------------- timeouts */

static void timer_insert(em_task *t, uint32_t ticks) {
    t->wake_tick = tick + ticks;
    em_task **p = &timers;
    /* Signed difference, so the order survives the counter wrapping after 49 days. */
    while (*p && (int32_t)((*p)->wake_tick - t->wake_tick) <= 0) p = &(*p)->timer_next;
    t->timer_next = *p;
    *p = t;
    t->in_timer_list = 1;
}

static void timer_remove(em_task *t) {
    if (!t->in_timer_list) return;
    for (em_task **p = &timers; *p; p = &(*p)->timer_next)
        if (*p == t) {
            *p = t->timer_next;
            break;
        }
    t->in_timer_list = 0;
}

/* Take the running task off the CPU until something wakes it. Call locked. */
static void block(em_task **wait_list, uint32_t timeout) {
    em_task *t = em_current;
    ready_remove(t);
    t->state = wait_list ? EM_BLOCKED : EM_DELAYED;
    t->wake_status = EM_OK;
    if (wait_list) wait_insert(wait_list, t);
    if (timeout != EM_FOREVER) timer_insert(t, timeout);
    port_request_switch();             /* takes effect as soon as the caller unlocks */
}

static void wake(em_task *t, em_status status) {
    if (t->waiting_on) wait_remove(t);
    timer_remove(t);
    t->blocked_mutex = NULL;
    t->wake_status = (uint8_t)status;
    ready_insert(t);
}

/* ---------------------------------------------------- priority inheritance */

static void set_priority(em_task *t, uint8_t p) {
    if (t->priority == p) return;
    if (t->state == EM_READY) {
        ready_remove(t);
        t->priority = p;
        ready_insert(t);
    } else if (t->waiting_on) {        /* keep the wait list sorted */
        em_task **list = t->waiting_on;
        wait_remove(t);
        t->priority = p;
        wait_insert(list, t);
    } else {
        t->priority = p;
    }
    em_trace(EM_TR_PRIORITY, t->id, p);
}

/* What t's priority should be: its own, or that of the most urgent task it is holding up. */
static uint8_t wanted_priority(const em_task *t) {
    uint8_t p = t->base_priority;
    if (inheritance)
        for (const em_mutex *m = t->held; m; m = m->next_held)
            if (m->waiters && m->waiters->priority > p) p = m->waiters->priority;
    return p;
}

/* Follow the chain: A waits for B, B waits for C, ... Everyone gets updated. */
static void propagate(em_task *t) {
    while (t) {
        const uint8_t p = wanted_priority(t);
        if (p == t->priority) return;
        set_priority(t, p);
        t = t->blocked_mutex ? t->blocked_mutex->owner : NULL;
    }
}

void em_set_priority_inheritance(bool on) {
    const uint32_t s = port_lock();
    inheritance = on;
    for (uint32_t i = 0; i < em_task_count; i++) propagate(em_all_tasks[i]);
    reschedule();
    port_unlock(s);
}

/* ----------------------------------------------------------------- mutexes */

void em_mutex_init(em_mutex *m) { *m = (em_mutex){0}; }

static void own(em_mutex *m, em_task *t) {
    m->owner = t;
    m->next_held = t->held;
    t->held = m;
    em_trace(EM_TR_LOCK, t->id, 0);
}

static void disown(em_mutex *m) {
    for (em_mutex **p = &m->owner->held; *p; p = &(*p)->next_held)
        if (*p == m) {
            *p = m->next_held;
            break;
        }
    m->owner = NULL;
}

em_status em_mutex_lock(em_mutex *m, uint32_t timeout) {
    if (port_in_isr()) em_panic("mutex used in an interrupt handler");
    uint32_t s = port_lock();
    em_task *self = em_current;
    if (!m->owner) {
        own(m, self);
        port_unlock(s);
        return EM_OK;
    }
    if (timeout == 0) {
        port_unlock(s);
        return EM_WOULD_BLOCK;
    }
    em_trace(EM_TR_BLOCK_MUTEX, self->id, m->owner->id);
    self->blocked_mutex = m;
    block(&m->waiters, timeout);
    propagate(m->owner);               /* the owner inherits our priority */
    port_unlock(s);                    /* the switch happens here */
    return (em_status)self->wake_status;
}

/* Give the mutex straight to the most urgent waiter, so nobody can steal it in between. */
static void hand_over(em_mutex *m) {
    em_task *next = m->waiters;
    disown(m);
    if (next) {
        wake(next, EM_OK);
        own(m, next);
        propagate(next);
    }
}

em_status em_mutex_unlock(em_mutex *m) {
    const uint32_t s = port_lock();
    em_task *self = em_current;
    if (m->owner != self) {
        port_unlock(s);
        return EM_NOT_OWNER;
    }
    em_trace(EM_TR_UNLOCK, self->id, 0);
    hand_over(m);
    propagate(self);                   /* drop back to our own priority */
    reschedule();
    port_unlock(s);
    return EM_OK;
}

/* -------------------------------------------------------------- semaphores */

void em_sem_init(em_sem *s, uint32_t initial, uint32_t limit) { *s = (em_sem){initial, limit, NULL}; }

em_status em_sem_take(em_sem *sem, uint32_t timeout) {
    const uint32_t s = port_lock();
    if (sem->count) {
        sem->count--;
        port_unlock(s);
        return EM_OK;
    }
    if (timeout == 0 || port_in_isr()) {
        port_unlock(s);
        return EM_WOULD_BLOCK;
    }
    em_task *self = em_current;
    block(&sem->waiters, timeout);
    port_unlock(s);
    return (em_status)self->wake_status;
}

void em_sem_give(em_sem *sem) {
    const uint32_t s = port_lock();
    if (sem->waiters) {
        wake(sem->waiters, EM_OK);
        reschedule();
    } else if (sem->count < sem->limit) {
        sem->count++;
    }
    port_unlock(s);
}

/* ------------------------------------------------------------------ queues */

static void copy(void *dst, const void *src, uint32_t n) {
    uint8_t *d = dst;
    const uint8_t *p = src;
    while (n--) *d++ = *p++;
}

void em_queue_init(em_queue *q, void *buffer, uint32_t item_size, uint32_t capacity) {
    *q = (em_queue){.buffer = buffer, .item_size = item_size, .capacity = capacity};
}

static void enqueue(em_queue *q, const void *item) {
    copy(q->buffer + (q->head + q->count) % q->capacity * q->item_size, item, q->item_size);
    q->count++;
}

em_status em_queue_send(em_queue *q, const void *item, uint32_t timeout) {
    const uint32_t s = port_lock();
    if (q->receivers) {                /* someone is waiting: copy straight into their buffer */
        em_task *r = q->receivers;
        copy(r->message, item, q->item_size);
        wake(r, EM_OK);
        reschedule();
    } else if (q->count < q->capacity) {
        enqueue(q, item);
    } else if (timeout == 0 || port_in_isr()) {
        port_unlock(s);
        return EM_WOULD_BLOCK;
    } else {
        em_task *self = em_current;
        self->message = (void *)item;  /* the receiver that makes room copies it for us */
        block(&q->senders, timeout);
        port_unlock(s);
        return (em_status)self->wake_status;
    }
    port_unlock(s);
    return EM_OK;
}

em_status em_queue_receive(em_queue *q, void *item, uint32_t timeout) {
    const uint32_t s = port_lock();
    if (q->count) {
        copy(item, q->buffer + q->head * q->item_size, q->item_size);
        q->head = (q->head + 1) % q->capacity;
        q->count--;
        if (q->senders) {
            enqueue(q, q->senders->message);
            wake(q->senders, EM_OK);
            reschedule();
        }
        port_unlock(s);
        return EM_OK;
    }
    if (timeout == 0 || port_in_isr()) {
        port_unlock(s);
        return EM_WOULD_BLOCK;
    }
    em_task *self = em_current;
    self->message = item;
    block(&q->receivers, timeout);
    port_unlock(s);
    return (em_status)self->wake_status;
}

/* ------------------------------------------------------------------- tasks */

static void idle(void *arg) {
    (void)arg;
    for (;;) __asm__ volatile("wfi");  /* sleep until the next interrupt */
}

static void task_returned(void) {
    port_lock();
    em_kill_current(0, 0);
    port_unlock(0);
    for (;;) {}
}

void em_task_create(em_task *t, const char *name, void (*entry)(void *), void *arg,
                    uint32_t *stack, size_t stack_bytes, uint8_t priority) {
    const uint32_t words = stack_bytes / 4;
    uint32_t id = 0;
    while (id < em_task_count && em_all_tasks[id] != t) id++;  /* a dead task may be created again */
    if (id == MAX_TASKS || priority >= EM_PRIORITIES || (id < em_task_count && t->state != EM_DEAD))
        em_panic("bad em_task_create call");
    for (uint32_t i = 0; i < words; i++) stack[i] = STACK_FILL;
    *t = (em_task){
        .name = name, .stack = stack, .stack_words = words, .guard = (uint32_t)stack,
        .priority = priority, .base_priority = priority,
    };
    t->sp = port_init_stack(stack + words, entry, arg, task_returned);
    const uint32_t s = port_lock();
    t->id = (uint8_t)id;
    em_all_tasks[id] = t;
    if (id == em_task_count) em_task_count++;
    ready_insert(t);
    reschedule();
    port_unlock(s);
}

void em_init(void) {
    em_task_count = 0;
    ready_mask = 0;
    timers = em_current = NULL;
    tick = EM_INITIAL_TICKS;
    em_task_create(&idle_task, "idle", idle, NULL, idle_stack, sizeof idle_stack, 0);
}

void em_start(uint32_t cpu_hz, uint32_t tick_hz) {
    started = true;
    port_start(cpu_hz, tick_hz);
}

/* SysTick, once per tick: wake whoever is due, then round-robin among equals. */
void em_tick(void) {
    tick = tick + 1;
    if (em_current) em_current->run_ticks++;
    while (timers && (int32_t)(tick - timers->wake_tick) >= 0) {
        em_task *t = timers;
        em_mutex *m = t->blocked_mutex;
        wake(t, t->state == EM_BLOCKED ? EM_TIMEOUT : EM_OK);
        if (m) propagate(m->owner);    /* we gave up waiting, so the owner loses our priority */
    }
    if (em_current && em_current->state == EM_READY && ready[em_current->priority] == em_current)
        ready[em_current->priority] = em_current->next;
    reschedule();
}

/* Remove the running task for good. Used when it faults or returns. */
void em_kill_current(uint32_t cfsr, uint32_t address) {
    em_task *t = em_current;
    ready_remove(t);
    t->state = EM_DEAD;
    while (t->held) hand_over(t->held);  /* never leave others waiting on a dead task */
    em_trace(EM_TR_FAULT, t->id, (uint16_t)cfsr);
    em_current = NULL;                   /* tells PendSV there is nothing to save */
    port_request_switch();
    if (cfsr) em_on_task_fault(t, cfsr, address);
}

void em_sleep(uint32_t ticks) {
    if (ticks == 0) return em_yield();
    const uint32_t s = port_lock();
    block(NULL, ticks);
    port_unlock(s);
}

void em_sleep_until(uint32_t *last_wake, uint32_t period) {
    const uint32_t s = port_lock();
    *last_wake += period;
    const int32_t left = (int32_t)(*last_wake - tick);
    if (left > 0) block(NULL, (uint32_t)left);
    port_unlock(s);
}

void em_yield(void) {
    const uint32_t s = port_lock();
    if (ready[em_current->priority] == em_current) ready[em_current->priority] = em_current->next;
    reschedule();
    port_unlock(s);
}

uint32_t em_ticks(void) { return tick; }
em_task *em_self(void) { return em_current; }

uint32_t em_stack_unused(const em_task *t) {
    uint32_t n = EM_GUARD_BYTES / 4;     /* the guard itself cannot be read */
    while (n < t->stack_words && t->stack[n] == STACK_FILL) n++;
    return n * 4 - EM_GUARD_BYTES;
}

__attribute__((weak)) void em_on_task_fault(em_task *t, uint32_t cfsr, uint32_t address) {
    (void)t; (void)cfsr; (void)address;
}
__attribute__((weak)) void em_panic(const char *why) {
    (void)why;
    __asm__ volatile("cpsid i");
    for (;;) {}
}
