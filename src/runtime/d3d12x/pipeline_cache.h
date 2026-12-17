#pragma once

// Host pipelines kept between runs (pipeline_cache.cpp): loaded from a D3D12 pipeline library
// when an earlier run compiled them, else compiled by the driver (two at a time) and stored.

#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <filesystem>
#include <set>
#include <span>
#include <string>
#include <vector>

namespace am::rt::d3d12x {

// A compute pipeline for `desc` (a reference of its own: the caller releases it), or nullptr.
// `root`: the root signature's blob when it is not the translated one (lifted programs: part of the key).
ID3D12PipelineState* cached_compute_pipeline(const D3D12_COMPUTE_PIPELINE_STATE_DESC& desc, std::span<const uint8_t> root = {});
// The same for a graphics pipeline; `result` gets the driver's answer when it compiles; `root`
// as for compute pipelines.
ID3D12PipelineState* cached_graphics_pipeline(const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc, HRESULT* result = nullptr,
                                              std::span<const uint8_t> root = {});
// A pipeline-state stream's pipeline (a mesh pipeline), named by `kind` and `identity` (what
// makes it what it is, pointers left out); `code_bytes` its programs' size.
ID3D12PipelineState* cached_stream_pipeline(const char* kind, const D3D12_PIPELINE_STATE_STREAM_DESC& desc,
                                            const std::vector<std::span<const uint8_t>>& identity, uint64_t code_bytes,
                                            HRESULT* result = nullptr);
// A description's states, field by field (padding left out: equal states give equal bytes), for
// naming a pipeline.
std::string canonical_states(const D3D12_GRAPHICS_PIPELINE_STATE_DESC& d);
// Writes the library to disk if pipelines were stored since the last save.
void save_pipeline_cache();
// On the calling thread while on: cached_*_pipeline gives what the library holds and nothing
// else (nullptr on a miss; nothing compiled). Draws take a pipeline the library holds at once.
void set_library_only(bool on);
bool library_only();
// The cache folder (the one holding d3d12\host-pipelines.bin) when no title process gives it:
// for building pipelines ahead of a run (the prebuild test).
void set_pipeline_cache_dir(const std::filesystem::path& dir);
// How many driver compiles may run at once (two by default, for game runs); a program over
// 1 MiB of DXIL compiles alone. Raised only, before compiles start (the prebuild).
void set_compile_slots(int slots);
// "pipelines loaded from the library N, compiled M", for the frame summary.
std::string pipeline_cache_counts();
// Pipelines compiled by the driver in this run so far (the benchmark: compiles in its window).
uint64_t pipelines_compiled();

// cache\d3d12\prebuild-skip.txt: what a compile crashed on or ran out of memory on, one a line,
// "<name><TAB><unix seconds>" (names: "graphics <VS16> / <PS16>", "mesh <MS16> / <PS16>", a
// compute program's marker, or "lifted <marker>"). An entry stands only while the DXIL of every
// program it names is older than it (a lifted one's: shaders\lifted\<marker>.dxil): a program
// translated or lifted anew is tried again, and if it still crashes it is listed again. Entries
// without a time (older lists) are tried again once.
std::set<std::string> skip_list(const std::filesystem::path& cache);
void add_to_skip_list(const std::filesystem::path& cache, const std::string& name);

// Called after a crash of the driver's compiler was caught (and the pipeline listed in
// compiler-crashes.txt): the driver may hold locks from the crashed thread, so a compile's worker
// ends there and the supervisor starts a new one.
void set_after_compiler_crash(void (*after)());

// What the last cached_*_pipeline call on this thread did: for the compile's progress view.
// kDeviceLost: not made because the device was lost (every creation fails then): not the driver
// refusing the pipeline, and made again on the new device after a reattach.
enum class PipelineOutcome { kNone, kBuiltBefore, kCompiled, kOnCrashList, kCrashed, kFailed, kDeviceLost };
struct PipelineResult {
  PipelineOutcome outcome = PipelineOutcome::kNone;
  HRESULT hr = S_OK;
};
PipelineResult last_pipeline_result();
// Its reason in words (for a failed one): "AMD's compiler crashed on it before (...)", "D3D12 refused it (0x...)".
std::string pipeline_result_text(const PipelineResult& r);

}  // namespace am::rt::d3d12x
