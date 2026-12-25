# Ember RTOS

A small preemptive real-time kernel for ARM Cortex-M3, written from scratch in C and ARM assembly.

**[Live demo](https://soumyanilain.github.io/ember-rtos/)**: the compiled firmware runs in your browser on a [simulated Cortex-M3](https://github.com/soumyanilain/cortex-m3-sim). Switch priority inheritance off and watch the bug that kept rebooting Mars Pathfinder in 1997.

## Features

- 32 priorities with O(1) task selection, and round robin among equals
- Context switch in PendSV, so switching never delays an interrupt handler
- Mutexes with priority inheritance that follows chains of owners and is withdrawn on timeout
- Counting semaphores and message queues, usable from interrupts, with timeouts
- A no-access MPU region at the end of every stack: an overflow kills that task and nothing else
- Interrupt-driven UART driver with a small shell
- Trace buffer in RAM that a debugger can read while the system runs
- No dynamic allocation. The demo, with seven tasks, driver and shell, is 7 KB of code

## The result

`bus_mgr` must answer within 25 ms, and shares a mutex with a low-priority task while a medium-priority task hogs the CPU.

| | Worst response | Missed deadlines |
|---|---|---|
| Priority inheritance on | 9.2 ms | 0 of 100 |
| Priority inheritance off | 49.5 ms | 100 of 100 |

Measured in simulated time over 100 periods each. A context switch takes 64 instructions from PendSV entry to the next task.

## Build and run

```sh
sudo apt install make gcc-arm-none-eabi qemu-system-arm
make
make run      # the shell, in your terminal, on QEMU
make test     # 19 tests, 63 checks, on the target
```

## Reading the code

| File | What is in it |
|---|---|
| `kernel/port.c` | everything ARM-specific: context switch, SysTick, MPU guard, faults |
| `kernel/kernel.c` | scheduler, timeouts, mutexes, semaphores, queues; plain C |
| `drivers/uart.c` | interrupt-driven serial driver |
| `app/demo.c` | the Pathfinder scenario and the shell |
| `tests/kernel_tests.c` | the test suite |

## Two bugs worth knowing about

**The guard that broke the first task switch.** The MPU guard was enabled before it had an address. At its reset value of 0 it covered the vector table, so the first SVC became a HardFault. Fix: point it at a real stack first.

**The guard that was too thin.** With 32 bytes, an overflow was detected, but the CPU then pushed its 32-byte exception frame below the stack pointer, underneath the guard, and corrupted a flag in another module. The demo exposed it: priority inheritance quietly came back on. `test_guard_is_thick_enough` now overflows from every alignment. It showed that 64 bytes was still not enough, so the guard is 128.

## Limits

- Tested on QEMU and a simulator, not yet on a physical board
- Tasks run privileged, so the MPU protects against overflows, not against malicious code
- A function that reserves more than about 90 bytes without touching them could still step over the guard
- The tick runs all the time; there is no tickless idle
