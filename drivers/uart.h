/* Interrupt-driven UART driver for the CMSDK APB UART. */
#pragma once
#include <stddef.h>
#include <stdint.h>
void uart_init(uint32_t cpu_hz, uint32_t baud);
void uart_write(const char *data, size_t length);  /* sleeps while the buffer is full */
char uart_read(void);                              /* sleeps until a byte arrives */
void uart_printf(const char *format, ...) __attribute__((format(printf, 1, 2)));  /* %s %d %u %x %c, width, '-' */
