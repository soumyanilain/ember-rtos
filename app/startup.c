/* Vector table and C runtime startup for the MPS2 AN385 (Cortex-M3). */
#include <stdint.h>

extern uint32_t data_start, data_end, data_load, bss_start, bss_end, stack_top;
int main(void);

void reset_handler(void) {
    for (uint32_t *s = &data_load, *d = &data_start; d < &data_end;) *d++ = *s++;
    for (uint32_t *d = &bss_start; d < &bss_end;) *d++ = 0;
    main();
    for (;;) {}
}
/* GCC may turn struct copies and clears into calls to these, even with -ffreestanding. */
__attribute__((used, optimize("no-tree-loop-distribute-patterns")))
void *memset(void *d, int c, unsigned n) { for (char *p = d; n--;) *p++ = (char)c; return d; }
__attribute__((used, optimize("no-tree-loop-distribute-patterns")))
void *memcpy(void *d, const void *s, unsigned n) { char *p = d; for (const char *q = s; n--;) *p++ = *q++; return d; }

static void unhandled(void) { __asm__ volatile("bkpt 1"); for (;;) {} }

#define WEAK __attribute__((weak, alias("unhandled")))
void hardfault_handler(void); void memmanage_handler(void); void busfault_handler(void);
void usagefault_handler(void); void svc_handler(void); void pendsv_handler(void); void systick_handler(void);
void uart0_rx_handler(void) WEAK;
void uart0_tx_handler(void) WEAK;
void timer0_handler(void) WEAK;
void irq31_handler(void) WEAK;

__attribute__((section(".vectors"), used)) static const void *const vectors[16 + 32] = {
    [0] = &stack_top,           [1] = reset_handler,       [2] = unhandled,
    [3] = hardfault_handler,    [4] = memmanage_handler,   [5] = busfault_handler,
    [6] = usagefault_handler,   [11] = svc_handler,        [14] = pendsv_handler,
    [15] = systick_handler,     [16 + 0] = uart0_rx_handler, [16 + 1] = uart0_tx_handler,
    [16 + 8] = timer0_handler,  [16 + 31] = irq31_handler,
};
