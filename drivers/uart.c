#include "uart.h"

#include <stdarg.h>

#include "../kernel/ember.h"
#include "../kernel/port.h"
#include "nvic.h"

#define UART_DATA REG32(0x40004000)
#define UART_CTRL REG32(0x40004008)
#define UART_INT  REG32(0x4000400C)
#define UART_BAUD REG32(0x40004010)
enum { TX_ON = 1, RX_ON = 2, TX_IRQ = 4, RX_IRQ = 8 };
enum { INT_TX = 1, INT_RX = 2 };

/* Transmit: a ring buffer that writers fill and the TX interrupt drains.
 * `space` counts free slots, so a writer sleeps instead of spinning when it is full. */
#define TX_SIZE 256u
static char tx_ring[TX_SIZE];
static uint32_t tx_head, tx_tail;
static int tx_busy;
static em_sem tx_space;
static em_mutex tx_lock;                /* keeps lines from different tasks apart */

static char rx_storage[64];
static em_queue rx_queue;

void uart_init(uint32_t cpu_hz, uint32_t baud) {
    em_sem_init(&tx_space, TX_SIZE, TX_SIZE);
    em_mutex_init(&tx_lock);
    em_queue_init(&rx_queue, rx_storage, 1, sizeof rx_storage);
    UART_BAUD = cpu_hz / baud;
    UART_CTRL = TX_ON | RX_ON | TX_IRQ | RX_IRQ;
    nvic_enable(0, 0x80);
    nvic_enable(1, 0xA0);
}

void uart0_rx_handler(void) {
    UART_INT = INT_RX;
    const char c = (char)UART_DATA;
    em_queue_send(&rx_queue, &c, 0);    /* if nobody keeps up, the byte is dropped */
}

void uart0_tx_handler(void) {
    UART_INT = INT_TX;
    const uint32_t s = port_lock();
    if (tx_tail != tx_head) {
        UART_DATA = (uint8_t)tx_ring[tx_tail++ % TX_SIZE];
        em_sem_give(&tx_space);
    } else {
        tx_busy = 0;
    }
    port_unlock(s);
}

static void put_byte(char c) {
    em_sem_take(&tx_space, EM_FOREVER);
    const uint32_t s = port_lock();
    if (!tx_busy) {                     /* the line is idle: start it by hand */
        tx_busy = 1;
        UART_DATA = (uint8_t)c;
        em_sem_give(&tx_space);
    } else {
        tx_ring[tx_head++ % TX_SIZE] = c;
    }
    port_unlock(s);
}

void uart_write(const char *data, size_t length) {
    em_mutex_lock(&tx_lock, EM_FOREVER);
    while (length--) put_byte(*data++);
    em_mutex_unlock(&tx_lock);
}

char uart_read(void) {
    char c;
    em_queue_receive(&rx_queue, &c, EM_FOREVER);
    return c;
}

/* Formats into a stack buffer first, so a line goes out in one piece. */
void uart_printf(const char *f, ...) {
    char line[96];
    size_t n = 0;
    va_list ap;
    va_start(ap, f);
    for (; *f && n < sizeof line; f++) {
        if (*f != '%') { line[n++] = *f; continue; }
        int left = 0, width = 0;
        if (*++f == '-') left = 1, f++;
        while (*f >= '0' && *f <= '9') width = width * 10 + (*f++ - '0');
        char digits[12];
        const char *s = digits;
        int len = 0;
        if (*f == 's') {
            s = va_arg(ap, const char *);
            while (s[len]) len++;
        } else if (*f == 'c') {
            digits[len++] = (char)va_arg(ap, int);
        } else if (*f == '%') {
            digits[len++] = '%';
        } else {
            uint32_t v = va_arg(ap, uint32_t);
            const uint32_t base = *f == 'x' ? 16 : 10;
            const int negative = *f == 'd' && (int32_t)v < 0;
            if (negative) v = -v;
            char *p = digits + sizeof digits;
            do *--p = "0123456789abcdef"[v % base], len++; while (v /= base);
            if (negative) *--p = '-', len++;
            s = p;
        }
        for (int i = len; !left && i < width && n < sizeof line; i++) line[n++] = ' ';
        for (int i = 0; i < len && n < sizeof line; i++) line[n++] = s[i];
        for (int i = len; left && i < width && n < sizeof line; i++) line[n++] = ' ';
    }
    va_end(ap);
    uart_write(line, n);
}
