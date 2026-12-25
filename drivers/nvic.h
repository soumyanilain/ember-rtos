#pragma once
#include <stdint.h>
static inline void nvic_enable(unsigned irq, uint8_t priority) {
    ((volatile uint8_t *)0xE000E400)[irq] = priority;
    ((volatile uint32_t *)0xE000E100)[irq / 32] = 1u << (irq % 32);
}
static inline void nvic_pend(unsigned irq) { ((volatile uint32_t *)0xE000E200)[irq / 32] = 1u << (irq % 32); }
