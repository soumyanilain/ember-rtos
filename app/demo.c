/* Demo application: the Mars Pathfinder bug, on a loop.
 *
 * In 1997 the Pathfinder lander kept rebooting on Mars. A low-priority weather
 * task held a mutex that the high-priority bus manager needed, and a
 * medium-priority communications task kept the weather task from ever
 * finishing. The fix, sent to Mars by radio, was to turn on priority inheritance.
 *
 *   bus_mgr  priority 20   every 100 ms, needs the bus mutex, 25 ms deadline
 *   comms    priority 15   every 100 ms, 40 ms of pure computation
 *   weather  priority 10   every 100 ms, holds the bus mutex for 10 ms
 *
 * Two more tasks show the rest of the kernel: `sampler` receives readings that
 * a timer interrupt puts in a queue, and `shell` serves commands on the UART.
 */
#include "../drivers/nvic.h"
#include "../drivers/uart.h"
#include "../kernel/ember.h"
#include "../kernel/port.h"

#define CPU_HZ      25000000u
#define TICK_HZ     1000u
#define PERIOD_MS   100u
#define DEADLINE_MS 25u
#define LEDS        REG32(0x40028000)

/* Read by the web page through the symbol table. */
volatile uint32_t demo_response_us, demo_worst_us, demo_misses, demo_cycles_run, demo_inheritance = 1;
volatile uint32_t demo_samples, demo_average;

static em_mutex bus;
static uint32_t epoch;                  /* all three periodic tasks count from here */

/* Burn CPU time. Counts loop passes, not wall time, so being preempted does not shorten the work.
 * One pass is 4 cycles in the simulator's timing model. */
static void work_ms(uint32_t ms) {
    uint32_t n = ms * (CPU_HZ / 1000 / 4);
    __asm__ volatile("1: subs %0, #1\n bne 1b" : "+r"(n) :: "cc");
}

static void bus_mgr(void *arg) {
    (void)arg;
    uint32_t wake = epoch + 3;          /* just after weather has taken the mutex */
    for (;;) {
        em_sleep_until(&wake, PERIOD_MS);
        const uint32_t start = port_cycles();
        em_mutex_lock(&bus, EM_FOREVER);
        work_ms(2);
        em_mutex_unlock(&bus);
        const uint32_t us = (port_cycles() - start) / (CPU_HZ / 1000000);
        demo_response_us = us;
        if (us > demo_worst_us) demo_worst_us = us;
        demo_cycles_run = demo_cycles_run + 1;
        if (us > DEADLINE_MS * 1000) {
            demo_misses = demo_misses + 1;
            em_trace(EM_TR_USER, em_self()->id, 1);
        }
    }
}

static void comms(void *arg) {
    (void)arg;
    uint32_t wake = epoch + 5;
    for (;;) {
        em_sleep_until(&wake, PERIOD_MS);
        work_ms(40);
    }
}

static void weather(void *arg) {
    (void)arg;
    uint32_t wake = epoch;
    for (;;) {
        em_sleep_until(&wake, PERIOD_MS);
        em_mutex_lock(&bus, EM_FOREVER);
        work_ms(10);
        em_mutex_unlock(&bus);
    }
}

/* ---- interrupt to task: timer -> queue -> sampler ---- */
static uint32_t sample_storage[8];
static em_queue samples;

void timer0_handler(void) {
    static uint32_t noise = 0x1234567;
    REG32(0x4000000C) = 1;
    noise = noise * 1664525u + 1013904223u;
    const uint32_t reading = 500 + (noise >> 26);
    em_queue_send(&samples, &reading, 0);
}

static void sampler(void *arg) {
    (void)arg;
    uint32_t average = 0, reading;
    for (;;) {
        em_queue_receive(&samples, &reading, EM_FOREVER);
        average = average ? (average * 7 + reading * 16) / 8 : reading * 16;  /* filter, 4 fraction bits */
        demo_average = average / 16;
        demo_samples = demo_samples + 1;
        LEDS = LEDS ^ 1;
    }
}

/* ---- a task that misbehaves on request ---- */
static em_task victim;
EM_STACK(victim_stack, 128);

static volatile uint32_t recursion_limit = UINT32_MAX;   /* hides the bug from the compiler */
__attribute__((noinline)) static uint32_t recurse(uint32_t n) {
    volatile uint32_t local[4] = {n, n, n, n};
    if (n == recursion_limit) return 0;
    return recurse(n + 1) + local[n & 3];
}
static void overflow_task(void *arg) { (void)arg; recurse(0); }
static void wild_pointer_task(void *arg) { (void)arg; REG32(0x60000000) = 1; }

static em_task *volatile faulted;
static volatile uint32_t fault_cfsr;
static em_sem fault_seen;
void em_on_task_fault(em_task *t, uint32_t cfsr, uint32_t address) {
    (void)address;
    faulted = t;
    fault_cfsr = cfsr;
    em_sem_give(&fault_seen);           /* the shell reports it: this runs in the fault handler */
}

/* ---- shell ---- */
static bool equal(const char *a, const char *b) {
    while (*a && *a == *b) a++, b++;
    return *a == *b;
}

static void show_tasks(void) {
    static const char *const states[] = {"-", "ready", "sleep", "wait", "DEAD"};
    uart_printf("%-9s%-7s%5s%10s%8s%12s\r\n", "TASK", "STATE", "PRIO", "SWITCHES", "CPU ms", "STACK FREE");
    for (uint32_t i = 0; i < em_task_count; i++) {
        const em_task *t = em_all_tasks[i];
        uart_printf("%-9s%-7s%5u%10u%8u%10u B\r\n", t->name, t == em_self() ? "run" : states[t->state],
                    (unsigned)t->priority, (unsigned)t->switches, (unsigned)t->run_ticks, (unsigned)em_stack_unused(t));
    }
}

static void crash(void (*entry)(void *), const char *what) {
    uart_printf("starting a task that will %s...\r\n", what);
    em_task_create(&victim, "victim", entry, NULL, victim_stack, sizeof victim_stack, 12);
    if (em_sem_take(&fault_seen, 500) == EM_OK)
        uart_printf("kernel killed '%s' (CFSR %x). Everything else is still running.\r\n", faulted->name,
                    (unsigned)fault_cfsr);
}

static void set_inheritance(bool on) {
    em_set_priority_inheritance(on);
    demo_inheritance = on;
    demo_misses = demo_worst_us = 0;
    uart_printf("priority inheritance is %s\r\n", on ? "ON" : "OFF");
}

static void run_command(const char *c) {
    if (equal(c, "ps")) show_tasks();
    else if (equal(c, "pi on")) set_inheritance(true);
    else if (equal(c, "pi off")) set_inheritance(false);
    else if (equal(c, "overflow")) crash(overflow_task, "overflow its stack");
    else if (equal(c, "wild")) crash(wild_pointer_task, "write through a bad pointer");
    else if (equal(c, "stats"))
        uart_printf("bus_mgr: last %u us, worst %u us, %u missed of %u\r\n", (unsigned)demo_response_us,
                    (unsigned)demo_worst_us, (unsigned)demo_misses, (unsigned)demo_cycles_run);
    else if (equal(c, "help"))
        uart_printf("ps  stats  pi on  pi off  overflow  wild\r\n");
    else if (*c) uart_printf("unknown command '%s', try help\r\n", c);
}

static void shell(void *arg) {
    (void)arg;
    char line[32];
    uint32_t n = 0;
    uart_printf("\r\nEmber RTOS on Cortex-M3. Type help.\r\n> ");
    for (;;) {
        const char c = uart_read();
        if (c == '\r' || c == '\n') {
            line[n] = 0;
            uart_write("\r\n", 2);
            run_command(line);
            uart_write("> ", 2);
            n = 0;
        } else if ((c == 8 || c == 127) && n) {
            n--;
            uart_write("\b \b", 3);
        } else if (c >= ' ' && n < sizeof line - 1) {
            line[n++] = c;
            uart_write(&c, 1);
        }
    }
}

static em_task bus_task, comms_task, weather_task, sampler_task, shell_task;
EM_STACK(bus_stack, 128);
EM_STACK(comms_stack, 128);
EM_STACK(weather_stack, 128);
EM_STACK(sampler_stack, 128);
EM_STACK(shell_stack, 256);

int main(void) {
    em_init();
    uart_init(CPU_HZ, 115200);
    em_mutex_init(&bus);
    em_sem_init(&fault_seen, 0, 1);
    em_queue_init(&samples, sample_storage, sizeof sample_storage[0], 8);
    epoch = em_ticks();

    em_task_create(&bus_task, "bus_mgr", bus_mgr, NULL, bus_stack, sizeof bus_stack, 20);
    em_task_create(&comms_task, "comms", comms, NULL, comms_stack, sizeof comms_stack, 15);
    em_task_create(&weather_task, "weather", weather, NULL, weather_stack, sizeof weather_stack, 10);
    em_task_create(&sampler_task, "sampler", sampler, NULL, sampler_stack, sizeof sampler_stack, 25);
    em_task_create(&shell_task, "shell", shell, NULL, shell_stack, sizeof shell_stack, 5);

    REG32(0x40000008) = CPU_HZ / 50 - 1;   /* TIMER0: 50 readings a second */
    REG32(0x40000000) = 1 | 8;
    nvic_enable(8, 0x60);

    em_start(CPU_HZ, TICK_HZ);
}
