// RL-NX (Stage196): one log line on the state of the heap, at the steps of an update and of the restart after it. 1.0.3 crashed there
// on a freed block that something had written into; who wrote is not known, so a damaged block is printed with its contents and
// the block in front of it.
#include <stdint.h>
#include <switch.h>

void pc_log_line(const char* fmt, ...);
long rl_heap_check(uint64_t bad[17]);  // malloc_switch.c

void rlHeapCheck(const char* where) {
    static uint64_t reported;  // a damaged block is printed in full once
    uint64_t b[17];
    const uint64_t t0 = armGetSystemTick();
    const long blocks = rl_heap_check(b);
    const double ms = (double)(armGetSystemTick() - t0) / 19200.0;
    if (blocks >= 0) {
        pc_log_line("[heap-check] %s: fine, %ld blocks, %.1f ms", where, blocks, ms);
        return;
    }
    pc_log_line("[heap-check] %s: DAMAGED block %lx size %lx fault %lu, %.1f ms", where, b[0], b[1], b[2], ms);
    if (__atomic_exchange_n(&reported, b[0], __ATOMIC_RELAXED) == b[0]) return;
    pc_log_line("[heap-check]  holds %016lx %016lx %016lx %016lx %016lx %016lx %016lx %016lx", b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10]);
    pc_log_line("[heap-check]  after %lx size %lx: %016lx %016lx %016lx %016lx", b[11], b[12], b[13], b[14], b[15], b[16]);
}
