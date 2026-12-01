#pragma once

// What a compile shares between its steps when they run together (americas --compile): the
// shaders step compiles programs while the pipeline steps build pipelines, each pipeline as soon
// as its programs are compiled.
//
// - Programs: which programs the shaders step is (re)compiling. Until the step has looked at every
//   program (programs_known), the pipeline steps wait; then a pipeline whose programs are not
//   pending is built at once, one with a pending program waits for it, and one whose program
//   failed fails with that program's reason.
// - Compile slots: one pool for DXC and the driver's compiler, as many as the CPU has hardware
//   threads (set_compile_slot_count), so the steps together never run more compiles than that.
//
// Outside a compile (a game run, the tools) nothing is pending: every program counts as ready.

#include <cstdint>
#include <string>
#include <vector>

namespace am::core {

enum class ProgramState { kReady, kPending, kFailed };

// The shaders step: the programs it will compile (names as their DXIL files are named: a marker,
// or "<ps>~<ms>" for a linked pixel program), then that it has looked at every program.
void programs_pending(const std::vector<std::string>& names);
void programs_known();
// One of them is written (ok) or failed (with why).
void program_done(const std::string& name, bool ok, const std::string& why = std::string());
// The shaders step ended (whatever is still pending will not come: failed).
void programs_finished();

// The pipeline steps: wait until the shaders step has looked at every program (at once outside a
// compile, when programs_expected() was never called).
void programs_expected();  // called first by a compile that runs the steps together
void wait_programs_known();
ProgramState program_state(const std::string& name, std::string* why = nullptr);
// Waits until some program's state changed since `seen` (a counter it updates); returns at once
// when nothing is pending any more.
void wait_program_change(uint64_t& seen);
bool programs_pending_any();

// The order the game asked for things (cache\d3d12\requests.txt, written by runs: "compute
// <marker>", "pipeline <recipe name>", one a line as first asked for), across kinds: a compile
// takes them in that order. Keys: "compute <marker>", "pipeline <name>", "program <name>" (a
// program: the earliest request that uses it). Unknown keys come after every known one.
void set_request_order(const std::string& key, int64_t position);
int64_t request_order(const std::string& key);
constexpr int64_t kUnrequested = int64_t{1} << 40;  // (plus an item's own index, after the known ones)
// The order of the item this thread works on: a free slot goes to the waiting item asked for first.
void set_current_order(int64_t position);

// The shared pool of compile slots (DXC and the driver). acquire(n) takes n (a large compile
// takes all of them: it runs alone). Waiting threads get slots in their items' request order.
void set_compile_slot_count(int n);
int compile_slot_count();
void acquire_compile_slots(int n = 1);
void release_compile_slots(int n = 1);

}  // namespace am::core
