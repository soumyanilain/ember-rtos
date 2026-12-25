/* ARMv7-M port: context switch, SysTick, MPU stack guards and fault handling. */
#include "ember.h"
#include "port.h"

#define NVIC_SHPR3 REG32(0xE000ED20)
#define SCB_SHCSR  REG32(0xE000ED24)
#define SCB_CFSR   REG32(0xE000ED28)
#define SCB_MMFAR  REG32(0xE000ED34)
#define SYST_CSR   REG32(0xE000E010)
#define SYST_RVR   REG32(0xE000E014)
#define SYST_CVR   REG32(0xE000E018)
#define MPU_CTRL   REG32(0xE000ED94)
#define MPU_RBAR   REG32(0xE000ED9C)
#define MPU_RASR   REG32(0xE000EDA0)
#define DEMCR      REG32(0xE000EDFC)
#define DWT_CTRL   REG32(0xE0001000)

extern em_task *em_current;
void em_schedule(void);
void em_tick(void);
void em_kill_current(uint32_t cfsr, uint32_t address);

/* Build the stack of a new task so it looks as if the task had been
 * interrupted just before its first instruction. */
uint32_t *port_init_stack(uint32_t *top, void (*entry)(void *), void *arg, void (*on_return)(void)) {
    uint32_t *sp = (uint32_t *)((uint32_t)top & ~7u);
    *--sp = 0x01000000;                   /* xPSR: Thumb state */
    *--sp = (uint32_t)entry & ~1u;        /* PC */
    *--sp = (uint32_t)on_return;          /* LR: where the task lands if it ever returns */
    *--sp = 0;                            /* r12 */
    *--sp = 0; *--sp = 0; *--sp = 0;      /* r3, r2, r1 */
    *--sp = (uint32_t)arg;                /* r0 */
    for (int i = 0; i < 8; i++) *--sp = 0; /* r4-r11, popped by PendSV */
    return sp;
}

/* The context switch.
 *
 * On entry the hardware has already pushed r0-r3, r12, lr, pc and xPSR onto
 * the task's stack (PSP). We save r4-r11 next to them, store the stack pointer
 * in the task, let C pick the next task, and do the same in reverse.
 *
 * PendSV has the lowest priority, so this only runs once every other
 * interrupt has finished: a switch never delays an interrupt handler.
 */
__attribute__((naked)) void pendsv_handler(void) {
    __asm__ volatile(
        "ldr   r3, =em_current        \n"
        "ldr   r2, [r3]               \n"
        "cbz   r2, 1f                 \n"  /* first switch, or the task just died: nothing to save */
        "mrs   r0, psp                \n"
        "stmdb r0!, {r4-r11}          \n"
        "str   r0, [r2]               \n"  /* em_current->sp = r0 */
        "1:                           \n"
        "push  {r3, lr}               \n"
        "mov   r0, %[mask]            \n"  /* the ready lists must not change under us */
        "msr   basepri, r0            \n"
        "isb                          \n"
        "bl    em_schedule            \n"  /* em_current = most urgent ready task */
        "pop   {r3, lr}               \n"
        "ldr   r2, [r3]               \n"
        "ldmia r2, {r0, r1}           \n"  /* r0 = sp, r1 = guard address */
        "orr   r1, r1, #0x17          \n"  /* MPU region 7, VALID: move the guard to the new stack */
        "ldr   r3, =0xE000ED9C        \n"
        "str   r1, [r3]               \n"
        "ldmia r0!, {r4-r11}          \n"
        "msr   psp, r0                \n"
        "mov   r0, #0                 \n"
        "msr   basepri, r0            \n"
        "isb                          \n"
        "bx    lr                     \n"  /* EXC_RETURN: hardware pops the rest */
        ".ltorg                       \n" :: [mask] "i"(KERNEL_IRQ_PRIORITY));
}

/* SVC 0 starts the first task: drop the boot stack and "return" to thread mode on PSP. */
__attribute__((naked)) void svc_handler(void) {
    __asm__ volatile(
        "ldr   r3, =0xE000ED08        \n"  /* VTOR -> vector table -> initial MSP */
        "ldr   r3, [r3]               \n"
        "ldr   r3, [r3]               \n"
        "msr   msp, r3                \n"
        "mvn   lr, #2                 \n"  /* 0xFFFFFFFD: thread mode, PSP */
        "b     pendsv_handler         \n"
        ".ltorg                       \n");
}

void systick_handler(void) {
    const uint32_t s = port_lock();
    em_tick();
    port_unlock(s);
}

void port_start(uint32_t cpu_hz, uint32_t tick_hz) {
    DEMCR |= 1u << 24;                      /* enable DWT, then its cycle counter */
    DWT_CTRL |= 1;

    NVIC_SHPR3 = LOWEST_PRIORITY << 16 | (LOWEST_PRIORITY - 0x20u) << 24;  /* PendSV, SysTick */
    SCB_SHCSR |= 7u << 16;                  /* separate MemManage, BusFault and UsageFault handlers */

    /* Point the guard at a real stack before enabling it. Left at its reset value
     * of 0 it would cover the vector table, and the very next SVC would fault. */
    MPU_RBAR = em_all_tasks[0]->guard | 0x17;
    MPU_RASR = 1u << 28 | 0u << 24 | 6u << 1 | 1;  /* 128 bytes, no access for anyone, no execute */
    MPU_CTRL = 1u << 2 | 1;                        /* everything else keeps the default map */

    SYST_RVR = cpu_hz / tick_hz - 1;
    SYST_CVR = 0;
    SYST_CSR = 7;
    __asm__ volatile("cpsie i\n dsb\n isb\n svc 0");
    for (;;) {}
}

/* A fault in a task kills that task and nothing else. A fault in an interrupt
 * handler, or inside a kernel critical section, means shared state may be
 * half-updated, so the only safe answer is to stop. */
void port_fault(uint32_t exc_return, uint32_t basepri, uint32_t *msp_frame) {
    const uint32_t cfsr = SCB_CFSR, address = SCB_MMFAR;
    SCB_CFSR = cfsr;                        /* write 1 to clear */
    if (basepri) em_panic("fault inside a kernel critical section");
    if ((exc_return & 0xF) != 0xD) {
        /* One handler may fault through no fault of its own: PendSV, when the
         * r4-r11 it saves land on the guard of a nearly full stack. Kill the
         * task, then run PendSV again from the top with nothing to save. */
        if ((msp_frame[7] & 0x1FF) != 14 || !em_current) em_panic("fault inside an interrupt handler");
        msp_frame[6] = (uint32_t)pendsv_handler & ~1u;
    }
    em_kill_current(cfsr, address);
}
__attribute__((naked)) void fault_entry(void) {
    __asm__ volatile("mov r0, lr\n mrs r1, basepri\n mrs r2, msp\n b port_fault");
}
__attribute__((alias("fault_entry"))) void memmanage_handler(void);
__attribute__((alias("fault_entry"))) void busfault_handler(void);
__attribute__((alias("fault_entry"))) void usagefault_handler(void);
void hardfault_handler(void) { em_panic("hard fault"); }
