// The frame lab: one world frame replayed on request while the title stands still, so a GPU
// experiment costs seconds, not a game run (the user, 2026-12-02: the menus and loading take ~5 min
// of every run).
//
// AMERICAS_REPLAY=world+N (N frames after the frame summary's world frame) or a frame number: the
// recordings of every list submitted for that frame are kept (deep copies, as each list's first
// part goes to the host GPU: list.cpp submit_pieces) with the order its parts were submitted in
// (a replay keeps it: work another queue's list waited for comes first), and at that frame's
// present the title's
// render thread stays in the lab. The title's other threads then wait for it (it holds the title's
// own lock) or for work it would send; ours go on (uploads, pipeline makers, the window).
//
// At the capture, before any replay, the lab writes logs\lab\commands.txt (the frame's commands in
// the GPU's order, numbered as "upto" counts) and logs\lab\dump-live (the frame's targets as the
// game's own run of it left them).
//
// The lab reads commands from logs\lab\do.txt (one a line; the file is taken once its size stays
// the same for a quarter of a second, then deleted) and answers in the log ("lab:"):
//   frame [n]          the captured frame translated and submitted again n times (1), then shown
//                      in the window; CPU and GPU time logged
//   shot <name>        the last replay's picture saved as logs\lab\<name>.bmp
//   dump               a replay, then every render target the frame binds saved as
//                      logs\lab\dump-<k>\target-*.bmp with its channels' means (as
//                      AMERICAS_DUMP_TARGETS)
//   reload <prefix>    pipelines with a program whose marker starts so make it again from its DXIL in
//                      the cache (am-shaders translate a variant into the cache first)
//   count <texts>      a replay with an occlusion and a pipeline-statistics query around each draw
//                      of pipelines whose description holds one of the comma-separated texts ("lab
//                      count N:" lines: samples that passed depth and stencil, vertex and pixel
//                      shader runs)
//   depth-always <text> pipelines whose description holds the text drawn with the depth test
//                      "always" from the next replay; depth-normal undoes it
//   debug              AMERICAS_DEBUG_BUFFER's slots as the last replay left them (for a probe
//                      variant of a program installed in the cache, then "reload")
//   vram <which>       an experiment: the windows over title memory (system memory, read over
//                      the bus) copied into video memory for the next replays: all, pool, big
//                      (64 MiB and more) or a window number (with "!" after it: also past the
//                      card's budget, Windows then moves other memory out); "vram off" undoes it
//   free <GiB>         the least recently used textures (none the frame uses) dropped until that
//                      much video memory is freed: room for `vram` (replay once between)
//   reupload           every texture copied from title memory marked written whole, and every
//                      lazy-pool page's video memory copy (which uploads read) brought up to date
//                      from CPU memory: the next replays' upkeeps upload them again (a few replays:
//                      their upload budgets). A picture that changes after it had a copy that missed
//                      a write of the title's; one that stays has title memory that holds it so
//   peek <address> <bytes>  title memory's bytes there as the CPU sees them (hex address; zeros
//                      where nothing is readable) written to logs\lab\peek-<address>.bin
//   save-texture <address>  our host copies of the title texture there (hex address), each
//                      level they have read back as the GPU samples it (rows packed) to
//                      logs\lab\texture-<address>-<copy>-m<level>.bin: beside peek and peek-gpu,
//                      a copy that differs from the title's bytes
//   set NAME=VALUE     an environment switch (only those read at each use take it)
//   profile [n]        n replays (10) with the lab's thread stopped every millisecond and its
//                      frames unwound whole: the stacks, folded, in logs\lab\profile-<k>.txt
//                      ("<samples>\t<leaf>;<caller>;..."; scripts\profile.py names them through
//                      the linker map and sums them by function)
//   resume [n]         the title goes on; with n, for n frames, then the lab captures again
//   count-live <texts> [n]  "count" over the title's own frames: the queries armed, the title
//                      goes on for n frames (1), and at the capture (the GPU idle) the draws
//                      recorded since are logged, the last 400 in the order recorded (the
//                      captured frame's last): what the frame drew as it ran, beside a replay's
//                      "count"
//   stats <texts>      a replay, then the statistics of the targets whose label holds one of the
//                      comma-separated texts (NaN / infinite / negative counts; 1x1 values), no pictures
//   taps <k,...> <texts> one replay of the whole frame, the targets whose label holds one of
//                      the texts copied right after each command named (numbered as "upto"
//                      counts), their statistics and pictures in logs\lab\taps, labelled
//                      "tap <k>: ..."; several steps of a pass from one replay
//   upto <k> <texts>   a replay of only the first k draws and dispatches, then "stats <texts>"
//                      with the named targets' pictures in logs\lab\upto-<k>; names the k-th and
//                      the next (bisect which operation writes a target)
//   upto-time <k,...> [n] (AMERICAS_GPU_BUSY) n replays at each k, draws and dispatches past
//                      the k-th left out as "upto", nothing zeroed: the GPU busy ms of each, so
//                      a series of k shows where the frame's GPU time goes
//   texture <address>  the host texture of the GPU-written console texture at that title address
//                      (hex) read by every later dump, stats and upto as a
//                      target, labelled "texture 0x<address>" (a frame's target keeps its own
//                      label, which ends "at 0x<address>": pick either by the address); "texture
//                      off" ends them
//   quit               the process ends
//
// Differences from the title's frame: the memory-value waits are not checked (the parts go in the
// order the frame sent them, which met them); what the frame left in its own targets and
// buffers (history, the light-scale factor) is the start of the next replay. The reference's
// recorder writes a frame to disk instead (ref\jaxe-main\docs\replay.md); this one needs no copy
// of the GPU's memory, and the title must be running.

#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "runtime/d3d12x/bindings.h"
#include "runtime/d3d12x/commands.h"
#include "runtime/d3d12x/d3d12x.h"
#include "runtime/d3d12x/gpu_memory.h"
#include "runtime/d3d12x/host.h"
#include "runtime/d3d12x/native_views.h"
#include "runtime/log.h"
#include "runtime/present/host_gpu.h"
#include "runtime/process.h"
#include "runtime/hle/registry.h"

namespace am::rt::d3d12x {

size_t forget_pipelines_of(const std::string& prefix);     // pipeline.cpp
size_t set_lab_depth_always(const std::string& text);      // pipeline.cpp
std::string lab_windows_in_vram(const std::string& which);  // gpu_memory.cpp
std::string lab_free_textures(uint64_t bytes);                // bindings.cpp
std::string lab_save_texture(uint64_t address, const std::string& dir);  // bindings.cpp
void lab_timing_report();                                   // list.cpp

namespace {

std::mutex g_lock;
std::vector<std::shared_ptr<Recording>> g_frame;  // the captured frame's lists, in submission order
std::vector<std::pair<size_t, uint32_t>> g_steps;  // its parts as submitted: list, the part's first command
std::map<const Recording*, size_t> g_index;        // the list each recording last copied is
uint64_t g_commands = 0;
std::atomic<bool> g_ran{false};  // the lab ran (again only after "resume <n>")
std::atomic<uint64_t> g_again{UINT64_MAX};  // "resume <n>": the frame to capture next
// The switches the lab's `set` changed, with their values before (none: unset); the lab's thread only.
std::map<std::string, std::optional<std::string>> g_set_before;
std::atomic<bool> g_count_live{false};        // "count-live": the armed counts are logged at the capture
std::atomic<bool> g_in_lab{false};            // the title stands still in the lab now
std::atomic<bool> g_key_resume{false};        // the freeze key, pressed while the title stood still
std::atomic<bool> g_by_key{false};            // the frame to capture was asked for with the freeze key
// Whether the frame being captured drew the world (its tiled lighting: list.cpp notes the light
// tiles' draws). A frame without it (a menu, a fade, a loading screen) is let go and the next
// one captured, so the lab never freezes on UI (user, 2026-12-02). AMERICAS_REPLAY_ANY=1 takes
// any frame.
std::atomic<bool> g_world_seen{false};
uint64_t g_skipped = 0;

// The frame to capture: its present's number (frames_presented() after it), UINT64_MAX while not
// known (world+N before the world) or not asked.
uint64_t target_frame() {
  static uint64_t after_world = UINT64_MAX, fixed = UINT64_MAX, storage_after = UINT64_MAX, stall_ms = 30000;
  static const bool asked = [] {
    char text[32] = {};
    if (!GetEnvironmentVariableA("AMERICAS_REPLAY", text, sizeof text)) return false;
    if (std::strncmp(text, "world+", 6) == 0) after_world = std::strtoull(text + 6, nullptr, 10);
    else if (std::strncmp(text, "storage:", 8) == 0) {
      char* end = nullptr;
      storage_after = std::strtoull(text + 8, &end, 10);
      if (end && *end == '/') stall_ms = std::strtoull(end + 1, nullptr, 10) * 1000;
    }
    else fixed = std::strtoull(text, nullptr, 10);
    logf("lab: the frame lab is on (AMERICAS_REPLAY=%s)", text);
    return true;
  }();
  // "resume <n>" and the freeze key (F9) name the frame themselves, with or without
  // AMERICAS_REPLAY.
  if (const uint64_t again = g_again.load(std::memory_order_relaxed); again != UINT64_MAX) return again;
  if (!asked) return UINT64_MAX;
  // AMERICAS_REPLAY=storage:<N>: the first world frame once the game has made N storage requests
  // (the user: ~100,000-130,000 is in the world, past the opening credits; world+N frames
  // stopped in the credits, under UI). Or sooner, once the count has not moved for 30 s
  // (storage:<N>/<seconds> for another time; 0: never): the game stands in the world below N
  // (user, 2026-12-04: "if stuck there for more than 30s then just proceed").
  if (storage_after != UINT64_MAX) {
    if (const uint64_t made = storage::requests_made(); made < storage_after) {
      static std::atomic<uint64_t> last{UINT64_MAX}, since{0};
      const uint64_t now = GetTickCount64();
      if (made != last.load(std::memory_order_relaxed)) {
        last.store(made, std::memory_order_relaxed);
        since.store(now, std::memory_order_relaxed);
        return UINT64_MAX;
      }
      const uint64_t from = since.load(std::memory_order_relaxed);
      if (!stall_ms || !made || now - from < stall_ms) return UINT64_MAX;
      static std::atomic<bool> told{false};
      if (!told.exchange(true)) {
        logf("lab: the storage requests stand at %llu (of %llu) for %llu s: the lab takes the next world frame now",
             static_cast<unsigned long long>(made), static_cast<unsigned long long>(storage_after),
             static_cast<unsigned long long>((now - from) / 1000));
      }
    }
    // The next frame, whole (this one may be half recorded already).
    uint64_t none = UINT64_MAX;
    g_again.compare_exchange_strong(none, frames_presented() + 2);
    return g_again.load(std::memory_order_relaxed);
  }
  if (fixed != UINT64_MAX) return fixed;
  const uint64_t world = world_frame_number();
  return world == UINT64_MAX ? UINT64_MAX : world + after_world;
}

// The frame now being recorded is the one to capture (its present is the next).
bool capturing() {
  if (g_ran.load(std::memory_order_relaxed)) return false;
  const uint64_t t = target_frame();
  return t != UINT64_MAX && frames_presented() + 1 == t;
}

std::filesystem::path lab_dir() {
  TitleProcess* p = process();
  std::filesystem::path d = p ? p->logs_dir() / "lab" : std::filesystem::path("lab");
  std::error_code e;
  std::filesystem::create_directories(d, e);
  return d;
}

// The lab's `peek`: title memory as the CPU reads it at `address`; false where it is not readable.
bool read_title_bytes(uint64_t address, void* to, size_t size) {
  __try {
    std::memcpy(to, reinterpret_cast<const void*>(address), size);
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    std::memset(to, 0, size);
    return false;
  }
}

// The lab's `peek-gpu`: what the GPU reads at a title address, which may have no CPU view at all
// (the pool pages the title maps under textures with CopyPageMappingsBatchX). Each 64 KiB page is
// copied from where its page-table entry points (host_page_entry_at: the pool's page or a lazy-pool
// page, as the upload programs read it; the mirror maps only pages views read, so it can show zeros
// where the entry's page holds the data), or without an entry from where host_buffer_at finds the
// address, into a readback buffer written to `to`; `owners` gets a line a page naming that memory.
// Pages the host has nothing for read as zeros. A summary is returned.
std::string peek_gpu(uint64_t address, uint64_t bytes, const std::filesystem::path& to, const std::filesystem::path& owners) {
  present::HostGpu* gpu = present::host_gpu();
  if (!gpu) return "no GPU";
  using Microsoft::WRL::ComPtr;
  D3D12_HEAP_PROPERTIES heap{};
  heap.Type = D3D12_HEAP_TYPE_READBACK;
  D3D12_RESOURCE_DESC b{};
  b.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  b.Width = bytes;
  b.Height = b.DepthOrArraySize = b.MipLevels = 1;
  b.SampleDesc.Count = 1;
  b.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  ComPtr<ID3D12Resource> back;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  if (FAILED(gpu->device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &b, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&back))) ||
      FAILED(gpu->device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) ||
      FAILED(gpu->device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)))) {
    return "no readback buffer or list";
  }
  constexpr uint64_t kPage = uint64_t{64} << 10;
  std::string lines;
  uint64_t by_entry = 0, by_lookup = 0, none = 0;
  for (uint64_t a = address; a < address + bytes;) {
    const uint64_t n = std::min(kPage - a % kPage, address + bytes - a);
    ID3D12Resource* r = nullptr;
    uint64_t offset = 0;
    std::string what;
    char line[64];
    std::snprintf(line, sizeof line, "0x%llx +%llu: ", static_cast<unsigned long long>(a), static_cast<unsigned long long>(n));
    if (host_page_entry_at(a, &r, &offset, &what) && r) {
      list->CopyBufferRegion(back.Get(), a - address, r, offset, n);  // the source from COMMON, promoted
      lines += line + what + "\n";
      by_entry += n;
    } else if (host_buffer_at(a, n, &r, &offset) && r) {
      list->CopyBufferRegion(back.Get(), a - address, r, offset, n);
      lines += line + what + "; found by the host: " + host_memory_fault_owner(r->GetGPUVirtualAddress() + offset) + "\n";
      by_lookup += n;
    } else {
      lines += line + what + "; none\n";
      none += n;
    }
    a += n;
  }
  if (FAILED(list->Close())) return "the list did not close";
  ID3D12CommandList* lists[] = {list.Get()};
  wait_tile_calls();  // the page table's mappings on the queue first
  gpu->wait(gpu->submit(1, lists));
  uint8_t* p = nullptr;
  if (FAILED(back->Map(0, nullptr, reinterpret_cast<void**>(&p)))) return "the readback did not map";
  std::ofstream(to, std::ios::binary).write(reinterpret_cast<const char*>(p), static_cast<std::streamsize>(bytes));
  back->Unmap(0, nullptr);
  std::ofstream(owners, std::ios::binary).write(lines.data(), static_cast<std::streamsize>(lines.size()));
  char text[200];
  std::snprintf(text, sizeof text, "%llu bytes read through their page-table entries, %llu where the host finds them, %llu with neither (zeros)",
                static_cast<unsigned long long>(by_entry), static_cast<unsigned long long>(by_lookup), static_cast<unsigned long long>(none));
  return text;
}

// The command file's lines once it is written whole (its size unchanged for 250 ms); empty when
// there is none. The file is deleted.
std::vector<std::string> take_commands(const std::filesystem::path& file) {
  std::error_code e;
  if (!std::filesystem::exists(file, e)) return {};
  const auto first = std::filesystem::file_size(file, e);
  Sleep(250);
  if (e || std::filesystem::file_size(file, e) != first || e) return {};
  std::vector<std::string> lines;
  {
    std::ifstream in(file);
    std::string line;
    while (std::getline(in, line)) {
      while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
      if (!line.empty()) lines.push_back(line);
    }
  }
  std::filesystem::remove(file, e);
  return lines;
}

double ms_since(std::chrono::steady_clock::time_point t) {
  return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
}

}  // namespace

void replay_note_piece(const Recording& r, uint32_t from) {
  if (!capturing()) return;
  std::lock_guard g(g_lock);
  if (from == 0 || !g_index.count(&r)) {
    // A list's first part (or a later one of a list whose first went before the frame): its
    // recording, whole (closed: parts go only once the list is).
    g_index[&r] = g_frame.size();
    g_commands += r.commands.size();
    g_frame.push_back(std::make_shared<Recording>(r));
  }
  g_steps.emplace_back(g_index[&r], from);
}

bool replay_capturing() { return capturing(); }

bool replay_capture_soon() {
  if (g_ran.load(std::memory_order_relaxed)) return false;
  const uint64_t t = target_frame();
  // A few: the presents the title may have queued (its swap resources) and this one.
  return t != UINT64_MAX && t <= frames_presented() + 4;
}

void replay_note_world_draw() {
  if (capturing()) g_world_seen.store(true, std::memory_order_relaxed);
}

// The freeze key (F9, game_input.cpp): the next world frame is captured and the title stands still
// in the lab, as AMERICAS_REPLAY does, while the player looks at something odd on screen (the user,
// 2026-12-14); pressed again in the lab, the title goes on ("resume").
void replay_freeze_key() {
  if (g_in_lab.load()) {
    g_key_resume = true;
    return;
  }
  if (!g_ran.load() && g_again.load() != UINT64_MAX && g_again.load() > frames_presented()) {
    logf("lab: the freeze key (F9): the lab already waits for frame %llu", static_cast<unsigned long long>(g_again.load()));
    return;
  }
  {
    std::lock_guard g(g_lock);
    g_frame.clear();
    g_steps.clear();
    g_index.clear();
    g_commands = 0;
  }
  g_world_seen = false;
  g_by_key = true;
  g_ran = false;
  // The next frame, whole (this one may be half recorded already).
  g_again = frames_presented() + 2;
  logf("lab: the freeze key (F9): the lab captures the next world frame (from frame %llu)", static_cast<unsigned long long>(g_again.load()));
}

bool replay_lab_due() {
  if (!capturing()) return false;
  static const bool any = GetEnvironmentVariableA("AMERICAS_REPLAY_ANY", nullptr, 0) != 0;
  if (any || g_world_seen.load(std::memory_order_relaxed)) return true;
  // Not a world frame: the next one is captured instead (this present is frame
  // frames_presented() + 1).
  {
    std::lock_guard g(g_lock);
    g_frame.clear();
    g_steps.clear();
    g_index.clear();
    g_commands = 0;
  }
  g_again = frames_presented() + 2;
  if (g_skipped++ % 20 == 0) {
    logf("lab: frame %llu draws no world (a menu, a fade or a loading screen): the lab takes the next one (%llu let go so far)",
         static_cast<unsigned long long>(frames_presented() + 1), static_cast<unsigned long long>(g_skipped));
  }
  return false;
}

void replay_lab(const std::function<void(const char* shot)>& show) {
  if (g_ran.exchange(true)) return;
  present::HostGpu* gpu = present::host_gpu();
  std::vector<std::shared_ptr<Recording>> frame;
  std::vector<std::pair<size_t, uint32_t>> steps;
  {
    std::lock_guard g(g_lock);
    frame = g_frame;
    steps = g_steps;
  }
  const std::filesystem::path dir = lab_dir(), file = dir / "do.txt";
  std::error_code e;
  std::filesystem::remove(file, e);
  logf("lab: frame %llu captured: %zu lists, %llu commands. The title stands still. Commands, one a line, in %s: frame [n], shot "
       "<name>, dump, stats <texts>, upto <k> <texts>, upto-time <k,...> [n], taps <k,...> <texts>, region <x0 y0 x1 y1>, texture <address>, reload <marker prefix>, count <texts>, depth-always <text>, depth-normal, snapshots, debug, vram <all|pool|big|n|off>, free <GiB>, reupload, peek <address> <bytes>, peek-gpu <address> <bytes>, set NAME=VALUE, profile [n], resume [n], count-live <texts> [n], quit",
       static_cast<unsigned long long>(frames_presented() + 1), frame.size(), static_cast<unsigned long long>(g_commands),
       file.string().c_str());
  if (gpu) gpu->wait_idle();
  // Frozen by the key: the picture the player saw, as the title's own run of the frame drew it.
  if (g_by_key.exchange(false)) {
    const std::string shot = "lab/frozen-" + std::to_string(frames_presented() + 1);
    show(shot.c_str());
    logf("lab: the frozen picture saved as logs\\%s.bmp", shot.c_str());
  }
  if (g_count_live.exchange(false)) {
    logf("lab: count-live: the draws counted in the title's own frames since, the last 400 in the order recorded:");
    report_draw_counts(true);
  }
  // What the frame does, in the GPU's order with "upto"'s numbers: which draw writes a target.
  const std::filesystem::path commands = dir / "commands.txt";
  logf("lab: the frame's commands (%zu lines) in %s", write_frame_commands(frame, steps, commands.string()), commands.string().c_str());
  std::vector<void*> lists;
  int dumps = 0;
  // The lab's "texture" addresses: their host textures are read with the frame's targets, also
  // in the frames "resume <n>" captures next (dump-live: what the game's own run of it left there).
  static std::vector<uint64_t> textures;
  const auto note_targets = [&] {
    for (const auto& r : frame) note_recording_targets(*r);
    for (const uint64_t a : textures) {
      D3D12_RESOURCE_DESC d{};
      ID3D12Resource* t = host_texture_at(a, &d);
      char label[48];
      std::snprintf(label, sizeof label, "texture 0x%llx", static_cast<unsigned long long>(a));
      if (t) note_frame_target(t, d.Format, label);
      else logf("lab: %s: no host texture there now", label);
    }
  };
  // The frame's targets as the game's own run of it left them, before a replay overwrites them:
  // beside a replay's dump, what differs between the frame as it ran and its replays (run 244's
  // tile squares were in the frame as it ran, not in its replays).
  {
    const std::filesystem::path to = dir / "dump-live";
    std::filesystem::remove_all(to, e);  // (the last capture's: other targets, other names)
    std::filesystem::create_directories(to, e);
    force_target_dumps(true, to.string());
    note_targets();
    dump_frame_targets();
    force_target_dumps(false);
    logf("lab: the frame's targets as it ran saved in %s", to.string().c_str());
  }
  // A replay: the frame's lists translated and submitted again, then waited for.
  const auto replay = [&](double* cpu_ms, double* all_ms) {
    const auto t0 = std::chrono::steady_clock::now();
    replay_recordings(frame, steps, lists);
    *cpu_ms = ms_since(t0);
    if (gpu) gpu->wait_idle();
    *all_ms = ms_since(t0);
  };
  g_in_lab = true;
  struct Leave {
    ~Leave() { g_in_lab = false; }
  } leave;
  // The switches the lab set go back to their values before it when the title goes on for good
  // (a describe or a skip left on slowed the title's binds fourfold for the rest of run
  // play-hunt-5; run play-hunt-6 went on through F9 with its describe still set).
  const auto give_back_switches = [] {
    for (const auto& [name, before] : g_set_before) {
      SetEnvironmentVariableA(name.c_str(), before ? before->c_str() : nullptr);
      logf("lab: %s given back (%s)", name.c_str(), before ? before->c_str() : "unset");
    }
    g_set_before.clear();
    lab_switches_changed();
  };
  for (;;) {
    Sleep(250);
    if (g_key_resume.exchange(false)) {
      give_back_switches();
      logf("lab: the freeze key (F9): the title goes on");
      return;
    }
    for (const std::string& line : take_commands(file)) {
      std::istringstream words(line);
      std::string what;
      words >> what;
      if (what == "frame") {
        int n = 1;
        words >> n;
        n = std::max(n, 1);
        present::HostGpu* stamped = present::host_gpu();  // (now: a reattach makes another)
        if (stamped) stamped->take_busy_ms();  // (what ran before)
        for (int k = 0; k < n; ++k) {
          double cpu = 0, all = 0;
          replay(&cpu, &all);
          show(nullptr);
          // AMERICAS_GPU_BUSY: the GPU's time in the replay's submissions (the frame's GPU work,
          // its barriers' drains with it; the gaps while the CPU translates left out).
          const double busy = stamped ? stamped->take_busy_ms() : -1;
          char busy_text[64] = "";
          if (busy >= 0) std::snprintf(busy_text, sizeof busy_text, ", the GPU busy %.2f ms", busy);
          logf("lab: frame replayed (%d of %d): translated and submitted in %.1f ms, done on the GPU after %.1f ms%s", k + 1, n, cpu, all, busy_text);
          lab_timing_report();  // AMERICAS_GPU_TIMING: the replay's calls by program
        }
      } else if (what == "profile") {
        // Where the replay's CPU time goes, by function (the frame is CPU-bound in our layer: run
        // 237, 220-300 ms a replay for 13,347 commands). A thread of its own stops this one every
        // millisecond (a high-resolution timer); stacks are kept as addresses and named once
        // after the replays, so the sampling costs microseconds.
        int n = 10;
        words >> n;
        n = std::max(n, 1);
        HANDLE me = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_LIMITED_INFORMATION, FALSE, GetCurrentThreadId());
        if (!me) {
          logf("lab: profile: this thread cannot be opened (error %lu)", GetLastError());
          continue;
        }
        std::map<std::vector<uint64_t>, uint64_t> stacks;
        std::atomic<bool> stop{false};
        uint64_t samples = 0;
        std::thread sampler([&] {
          SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
          HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
          uint64_t frames[96];
          while (!stop.load(std::memory_order_relaxed)) {
            if (timer) {
              LARGE_INTEGER due;
              due.QuadPart = -10000;  // 1 ms
              SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
              WaitForSingleObject(timer, INFINITE);
            } else {
              Sleep(1);
            }
            const int count = sample_thread_stack(me, frames, 96);
            if (count <= 0) continue;
            ++stacks[std::vector<uint64_t>(frames, frames + count)];
            ++samples;
          }
          if (timer) CloseHandle(timer);
        });
        double cpu_total = 0, all_total = 0;
        for (int k = 0; k < n; ++k) {
          double cpu = 0, all = 0;
          replay(&cpu, &all);
          cpu_total += cpu;
          all_total += all;
        }
        stop = true;
        sampler.join();
        CloseHandle(me);
        show(nullptr);
        static int profiles = 0;
        const std::filesystem::path out = dir / ("profile-" + std::to_string(++profiles) + ".txt");
        std::map<uint64_t, std::string> names;
        std::ofstream f(out, std::ios::binary);
        f << "# " << n << " replays, " << samples << " samples (1 ms), translated and submitted " << cpu_total / n << " ms, done on the GPU "
          << all_total / n << " ms a replay\n";
        for (const auto& [stack, count] : stacks) {
          f << count << '\t';
          for (size_t k = 0; k < stack.size(); ++k) {
            auto it = names.find(stack[k]);
            if (it == names.end()) it = names.emplace(stack[k], process()->describe_address(stack[k])).first;
            f << (k ? ";" : "") << it->second;
          }
          f << '\n';
        }
        logf("lab: profile: %d replays (%.1f ms each translated and submitted, %.1f ms done on the GPU), %llu samples in %s", n, cpu_total / n,
             all_total / n, static_cast<unsigned long long>(samples), out.string().c_str());
      } else if (what == "shot") {
        std::string name;
        words >> name;
        if (name.empty()) name = "shot";
        const std::string shot = "lab/" + name;
        show(shot.c_str());
        logf("lab: picture saved as logs\\%s.bmp", shot.c_str());
      } else if (what == "dump") {
        const std::filesystem::path to = dir / ("dump-" + std::to_string(++dumps));
        std::filesystem::create_directories(to, e);
        force_target_dumps(true, to.string());
        note_targets();
        double cpu = 0, all = 0;
        replay(&cpu, &all);
        dump_frame_targets();
        force_target_dumps(false);
        show(nullptr);
        logf("lab: frame replayed and its targets saved in %s (%.1f ms)", to.string().c_str(), all);
      } else if (what == "stats") {
        // One replay; the statistics (and NaN / infinite / negative counts) of the targets whose
        // label holds one of the comma-separated texts (e.g. "0xdda540000,1x1"), no pictures.
        std::string only;
        words >> only;
        force_target_dumps(true, dir.string(), only.empty() ? std::string("0x") : only);
        note_targets();
        double cpu = 0, all = 0;
        replay(&cpu, &all);
        dump_frame_targets();
        force_target_dumps(false);
        show(nullptr);
        logf("lab: stats of targets with \"%s\" logged (%.1f ms)", only.c_str(), all);
      } else if (what == "region") {
        // Statistics of a rectangle of every target from now on, beside the whole's: fractions
        // of its width and height (e.g. "region 0.1 0.7 0.3 0.95"); "region off" ends it.
        float r[4] = {};
        std::string first;
        words >> first;
        if (first == "off") {
          set_target_region(0, 0, 0, 0);
          logf("lab: region off");
        } else {
          r[0] = std::strtof(first.c_str(), nullptr);
          words >> r[1] >> r[2] >> r[3];
          set_target_region(r[0], r[1], r[2], r[3]);
          logf("lab: region %.3f %.3f - %.3f %.3f", r[0], r[1], r[2], r[3]);
        }
      } else if (what == "texture") {
        std::string at;
        words >> at;
        if (at == "off") {
          textures.clear();
          logf("lab: texture off");
        } else {
          const uint64_t a = std::strtoull(at.c_str(), nullptr, 16);
          D3D12_RESOURCE_DESC d{};
          if (host_texture_at(a, &d)) {
            textures.push_back(a);
            logf("lab: texture 0x%llx (%llux%u, format %d) read with the targets from now on (pick it by its address)", static_cast<unsigned long long>(a),
                 static_cast<unsigned long long>(d.Width), d.Height, static_cast<int>(d.Format));
          } else {
            logf("lab: no host texture of a GPU-written console texture at 0x%llx", static_cast<unsigned long long>(a));
          }
        }
      } else if (what == "upto") {
        // A replay of the frame's first k draws and dispatches only, then the statistics of the
        // targets whose label holds one of the texts (as "stats"): which operation first writes
        // what into a target (bisect k).
        uint64_t k = 0;
        std::string only;
        words >> k >> only;
        // Zeroed first (as the last dump found them): a target the prefix does not write stays 0.
        const size_t cleared = clear_dumped_targets(only.empty() ? std::string("0x") : only);
        arm_op_limit(k);
        // The named targets' pictures too, in upto-<k> (all targets' statistics only).
        const std::filesystem::path to = dir / ("upto-" + std::to_string(k));
        if (!only.empty()) std::filesystem::create_directories(to, e);
        force_target_dumps(true, only.empty() ? dir.string() : to.string(), only.empty() ? std::string("0x") : only, !only.empty());
        note_targets();
        double cpu = 0, all = 0;
        replay(&cpu, &all);
        dump_frame_targets();
        force_target_dumps(false);
        show(nullptr);
        logf("lab: upto %llu (%zu targets zeroed first): %s", static_cast<unsigned long long>(k), cleared, op_limit_report().c_str());
      } else if (what == "upto-time") {
        // AMERICAS_GPU_BUSY: the GPU's time in replays of the frame's commands up to the k-th in
        // the GPU's order (draws and dispatches past it left out, as "upto"; nothing zeroed or
        // dumped), n replays at each k of the comma-separated list: over a series of k, where the
        // frame's GPU time goes.
        std::string ks;
        int n = 1;
        words >> ks >> n;
        n = std::max(n, 1);
        present::HostGpu* stamped = present::host_gpu();
        for (size_t from = 0; from < ks.size();) {
          const size_t end = std::min(ks.find(',', from), ks.size());
          const uint64_t k = std::strtoull(ks.substr(from, end - from).c_str(), nullptr, 10);
          from = end + 1;
          for (int r = 0; r < n; ++r) {
            if (stamped) stamped->take_busy_ms();  // (what ran before)
            arm_op_limit(k);
            double cpu = 0, all = 0;
            replay(&cpu, &all);
            const double busy = stamped ? stamped->take_busy_ms() : -1;
            logf("lab: upto-time %llu (%d of %d): the GPU busy %.2f ms; %s", static_cast<unsigned long long>(k), r + 1, n, busy,
                 op_limit_report().c_str());
          }
        }
        show(nullptr);
      } else if (what == "taps") {
        // One replay of the whole frame, with the targets whose label holds one of the texts
        // copied right after each of the commands named (numbered as "upto" counts): what each
        // step of a pass did to them, from one replay (a frame's later replays start from what
        // the earlier ones left in its buffers: counters, appended lists).
        std::string at, only;
        words >> at >> only;
        std::vector<uint64_t> ranks;
        for (size_t from = 0; from < at.size();) {
          const size_t end = std::min(at.find(',', from), at.size());
          if (end > from) ranks.push_back(std::strtoull(at.substr(from, end - from).c_str(), nullptr, 10));
          from = end + 1;
        }
        const std::filesystem::path to = dir / "taps";
        std::filesystem::remove_all(to, e);  // (the last taps': other places, other targets)
        std::filesystem::create_directories(to, e);
        force_target_dumps(true, to.string(), "tap ", true);
        note_targets();
        const auto found = noted_targets(only.empty() ? std::string("0x") : only);
        std::vector<ReplayTap> taps;
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> copies;
        std::vector<std::pair<DXGI_FORMAT, std::string>> labels;
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        for (const uint64_t k : ranks) {
          for (const auto& [from, view, label] : found) {
            const D3D12_RESOURCE_DESC d = from->GetDesc();
            Microsoft::WRL::ComPtr<ID3D12Resource> copy;
            if (!gpu || FAILED(gpu->device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&copy)))) {
              logf("lab: taps: no copy of %s could be made", label.c_str());
              continue;
            }
            taps.push_back({k, from, copy.Get()});
            copies.push_back(copy);
            labels.emplace_back(view, "tap " + std::to_string(k) + ": " + label);
          }
        }
        if (taps.empty()) {
          force_target_dumps(false);
          logf("lab: taps: no target of the frame's labels holds \"%s\", or no places named", only.c_str());
        } else {
          arm_replay_taps(taps);
          double cpu = 0, all = 0;
          replay(&cpu, &all);
          const size_t taken = replay_taps_taken();
          for (size_t i = 0; i < copies.size(); ++i) note_frame_target(copies[i].Get(), labels[i].first, labels[i].second);
          dump_frame_targets();
          force_target_dumps(false);
          show(nullptr);
          logf("lab: taps: %zu targets at %zu places, %zu copies taken of %zu (a place whose command is in no host list takes none), pictures in %s",
               found.size(), ranks.size(), taken, taps.size(), to.string().c_str());
        }
      } else if (what == "reload") {
        std::string prefix;
        words >> prefix;
        if (gpu) gpu->wait_idle();
        logf("lab: %zu pipelines with a program %s... are made again at their next use", forget_pipelines_of(prefix), prefix.c_str());
      } else if (what == "count") {
        std::string text;
        words >> text;
        if (!arm_draw_counts(text)) {
          logf("lab: count: no query heaps");
          continue;
        }
        double cpu = 0, all = 0;
        replay(&cpu, &all);
        report_draw_counts();
        show(nullptr);
      } else if (what == "depth-always" || what == "depth-normal") {
        std::string text;
        if (what == "depth-always") words >> text;
        if (gpu) gpu->wait_idle();
        logf("lab: depth test %s for pipelines with \"%s\": %zu made again at their next use", text.empty() ? "as the title has it" : "always",
             text.c_str(), set_lab_depth_always(text));
      } else if (what == "snapshots") {
        if (gpu) gpu->wait_idle();
        logf("lab: %zu GPU snapshots of described draws written (AMERICAS_DESCRIBE_DRAWS at the start makes them)", native_write_snapshots());
      } else if (what == "debug") {
        report_debug_buffer_now();
        logf("lab: debug buffer reported (AMERICAS_DEBUG_BUFFER=1 at the start makes it)");
      } else if (what == "reupload") {
        const uint64_t pages = lab_lazy_pool_all_written();
        notify_storage_write(0, UINT64_MAX);
        logf("lab: every texture from title memory marked written, and %llu lazy-pool pages: the next replays upload them again",
             static_cast<unsigned long long>(pages));
      } else if (what == "peek") {
        std::string at_text;
        uint64_t bytes = 0;
        words >> at_text >> bytes;
        const uint64_t at = std::strtoull(at_text.c_str(), nullptr, 16);
        if (!at || !bytes || bytes > (uint64_t{1} << 30)) {
          logf("lab: peek <hex address> <bytes (at most 1 GiB)>, not \"%s %llu\"", at_text.c_str(), static_cast<unsigned long long>(bytes));
        } else {
          std::vector<uint8_t> data(bytes);
          uint64_t unreadable = 0;
          for (uint64_t from = 0; from < bytes; from += 4096) {
            const size_t n = static_cast<size_t>(std::min<uint64_t>(4096, bytes - from));
            if (!read_title_bytes(at + from, data.data() + from, n)) unreadable += n;
          }
          const std::filesystem::path peeked = lab_dir() / ("peek-" + at_text + ".bin");
          std::ofstream(peeked, std::ios::binary).write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
          logf("lab: peek 0x%llx: %llu bytes (%llu unreadable, zeros) in %s", static_cast<unsigned long long>(at),
               static_cast<unsigned long long>(bytes), static_cast<unsigned long long>(unreadable), peeked.string().c_str());
        }
      } else if (what == "peek-gpu") {
        std::string at_text;
        uint64_t bytes = 0;
        words >> at_text >> bytes;
        const uint64_t at = std::strtoull(at_text.c_str(), nullptr, 16);
        if (!at || !bytes || bytes > (uint64_t{1} << 30)) {
          logf("lab: peek-gpu <hex address> <bytes (at most 1 GiB)>, not \"%s %llu\"", at_text.c_str(), static_cast<unsigned long long>(bytes));
        } else {
          const std::filesystem::path to = lab_dir() / ("peek-gpu-" + at_text + ".bin"), owners = lab_dir() / ("peek-gpu-" + at_text + ".txt");
          logf("lab: peek-gpu 0x%llx: %s; in %s, each page's memory in %s", static_cast<unsigned long long>(at),
               peek_gpu(at, bytes, to, owners).c_str(), to.string().c_str(), owners.string().c_str());
        }
      } else if (what == "save-texture") {
        std::string at_text;
        words >> at_text;
        const uint64_t at = std::strtoull(at_text.c_str(), nullptr, 16);
        if (gpu) gpu->wait_idle();
        logf("lab: save-texture 0x%llx (in %s): %s", static_cast<unsigned long long>(at), lab_dir().string().c_str(),
             at ? lab_save_texture(at, lab_dir().string()).c_str() : "save-texture <hex address>");
      } else if (what == "free") {
        double gib = 0;
        words >> gib;
        logf("lab: free %.2f GiB: %s", gib, lab_free_textures(static_cast<uint64_t>(gib * 1073741824.0)).c_str());
      } else if (what == "vram") {
        std::string which;
        words >> which;
        logf("lab: vram %s: %s", which.c_str(), lab_windows_in_vram(which.empty() ? std::string("all") : which).c_str());
      } else if (what == "set") {
        std::string pair;
        words >> pair;
        const size_t eq = pair.find('=');
        if (eq == std::string::npos) {
          logf("lab: set NAME=VALUE, not \"%s\"", pair.c_str());
        } else {
          const std::string name = pair.substr(0, eq);
          if (!g_set_before.count(name)) {
            // Its value before the lab's first `set` of it: given back when the title goes on.
            char before[1024] = {};
            const DWORD got = GetEnvironmentVariableA(name.c_str(), before, sizeof before);
            g_set_before[name] = got && got < sizeof before ? std::optional<std::string>(before) : std::nullopt;
          }
          SetEnvironmentVariableA(name.c_str(), pair.substr(eq + 1).c_str());
          lab_switches_changed();
          logf("lab: %s set (switches read once keep their first value; given back at `resume`)", pair.c_str());
        }
      } else if (what == "resume" || what == "count-live") {
        // "resume <n>": the title goes on for n frames, then the lab captures that frame and
        // stays in it again (a captured frame that shows nothing to measure, a fade or a cut,
        // costs a minute, not a run). Without n the lab does not come back.
        // "count-live <texts> [n]": the same (n 1 by default) with the counts armed first.
        uint64_t n = 0;
        if (what == "count-live") {
          std::string text;
          words >> text;
          if (!(words >> n)) n = 1;
          if (text.empty() || !arm_draw_counts(text)) {
            logf("lab: count-live: %s", text.empty() ? "no texts" : "no query heaps");
            continue;
          }
          g_count_live = true;
        } else {
          words >> n;
        }
        if (n) {
          {
            std::lock_guard g(g_lock);
            g_frame.clear();
            g_steps.clear();
            g_index.clear();
            g_commands = 0;
          }
          g_world_seen = false;
          g_again = frames_presented() + n + 1;
          logf("lab: the title goes on for %llu frames, then the lab captures frame %llu", static_cast<unsigned long long>(n),
               static_cast<unsigned long long>(g_again.load()));
          g_ran = false;
        } else {
          give_back_switches();
          logf("lab: the title goes on");
        }
        return;
      } else if (what == "quit") {
        logf("lab: quit");
        Sleep(500);  // the log is written by a thread of its own
        TerminateProcess(GetCurrentProcess(), 0);
      } else {
        logf("lab: not a command: %s", line.c_str());
      }
    }
  }
}

}  // namespace am::rt::d3d12x
