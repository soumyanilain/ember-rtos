CROSS  ?= arm-none-eabi-
CFLAGS := -mcpu=cortex-m3 -mthumb -O2 -g -std=gnu11 -ffreestanding -Wall -Wextra -Wshadow -ffunction-sections
LDFLAGS := -nostdlib -T app/board.ld -Wl,--gc-sections
KERNEL := kernel/kernel.c kernel/port.c
HDRS   := $(wildcard kernel/*.h drivers/*.h) app/board.ld

all: build/demo.elf build/tests.elf

build/demo.elf: app/demo.c drivers/uart.c app/startup.c $(KERNEL) $(HDRS)
	@mkdir -p build
	$(CROSS)gcc $(CFLAGS) $(LDFLAGS) $(filter %.c,$^) -lgcc -o $@

build/tests.elf: tests/kernel_tests.c app/startup.c $(KERNEL) $(HDRS)
	@mkdir -p build
	$(CROSS)gcc $(CFLAGS) $(LDFLAGS) $(filter %.c,$^) -lgcc -o $@

QEMU := qemu-system-arm -M mps2-an385 -display none -monitor none -semihosting-config enable=on,target=native

run: build/demo.elf             # interactive shell in your terminal, Ctrl-C to quit
	$(QEMU) -serial mon:stdio -kernel $<

test: build/tests.elf
	timeout 120 $(QEMU) -serial null -kernel $<

size: build/demo.elf
	$(CROSS)size $<

clean:
	rm -rf build
.PHONY: all run test size clean

# ---- live demo page: web/ is a complete static site after this ----
web: web/programs.js
web/programs.js: build/demo.elf tools/pack_elf.py
	python3 tools/pack_elf.py $@ demo=$<
.PHONY: web
