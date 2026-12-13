#pragma once

// The shared pool of compile slots, for DXC and the driver's compiler: as many as the CPU has
// hardware threads (set_compile_slot_count), so compiles running together in one process never
// run more than that. acquire(n) takes n (a large compile takes all of them: it runs alone).

namespace am::core {

void set_compile_slot_count(int n);
int compile_slot_count();
void acquire_compile_slots(int n = 1);
void release_compile_slots(int n = 1);

}  // namespace am::core
