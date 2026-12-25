/* Everything specific to ARMv7-M. The rest of the kernel is plain C. */
#pragma once
#include <stdint.h>

#define REG32(a) (*(volatile uint32_t *)(a))

/* Interrupts at or below this urgency may call the kernel and are masked by
 * critical sections. Anything more urgent is never delayed by the kernel. */
#define KERNEL_IRQ_PRIORITY 0x60u
#define LOWEST_PRIORITY     0xE0u

static inline uint32_t port_lock(void) {
    uint32_t old;
    __asm__ volatile("mrs %0, basepri\n msr basepri_max, %1\n isb" : "=&r"(old) : "r"(KERNEL_IRQ_PRIORITY) : "memory");
    return old;
}
static inline void port_unlock(uint32_t old) {
    __asm__ volatile("msr basepri, %0\n isb" :: "r"(old) : "memory");
}
static inline uint32_t port_in_isr(void) {
    uint32_t ipsr;
    __asm__ volatile("mrs %0, ipsr" : "=r"(ipsr));
    return ipsr;
}
static inline void port_request_switch(void) {
    REG32(0xE000ED04) = 1u << 28;                    /* pend PendSV */
    __asm__ volatile("dsb\n isb" ::: "memory");
}
static inline uint32_t port_cycles(void) { return REG32(0xE0001004); }   /* DWT->CYCCNT */

uint32_t *port_init_stack(uint32_t *top, void (*entry)(void *), void *arg, void (*on_return)(void));
void port_start(uint32_t cpu_hz, uint32_t tick_hz) __attribute__((noreturn));
void port_guard(uint32_t address);
