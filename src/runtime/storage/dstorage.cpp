// XCRDAPI.dll: the console's DirectStorage (plan, section 5.7). A factory opens files and makes
// status arrays and request queues; the title enqueues reads, each from a file or memory into
// memory or physical pages, optionally zlib-compressed, and polls status entries.
//
// The interfaces' slots are the ones the game calls, read from its code: factory 4 OpenFile,
// 5 CreateStatusArray, 8 SetStagingBufferSize, 10 CreateQueue; queue 3 EnqueueRequest,
// 4 EnqueueStatus, 6 Submit, 8 Close; status array 3 IsComplete, 4 GetHResult. Others log
// themselves when called.
//
// Requests of all queues run on one pool of workers, in parallel. Completion keeps queue order:
// a status entry is written once every request enqueued before it on its queue has finished,
// with the first failure since the previous status entry, or S_OK. A queue submits on its own
// when half full and blocks the title while full, as the console's does.
//
// Not yet: BCPack (texture data; plan, section 9, risk 5: its tables need a legitimate source)
// and the further transforms; such requests fail with E_NOTIMPL and are logged.

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "core/json.h"
#include "core/text.h"
#include "formats/bcpack.h"
#include "formats/inflate.h"
#include "runtime/process.h"
#include "runtime/d3d12x/bindings.h"
#include "runtime/gdk/runtime.h"
#include "runtime/hle/registry.h"
#include "runtime/log.h"
#include "runtime/memory/title_memory.h"
#include "runtime/script.h"

namespace am::rt::storage {
namespace {

constexpr HRESULT kPending = static_cast<HRESULT>(0x8000000A);
constexpr uint64_t kZlib = 1;
constexpr uint64_t kBcpackMask = 0xFull << 1;
constexpr uint64_t kTransformMask = 0xFFFFull << 5;  // bits 5-20: further transforms
constexpr uint64_t kPageDestination = 1ull << 21;
constexpr uint64_t kMemorySource = 1ull << 22;
constexpr uint64_t kPageSource = 1ull << 23;
constexpr uint64_t kPage = 64 * 1024;

// ---- objects ----

enum class Kind : uint32_t { Factory = 0x46534441, File, StatusArray, Queue };  // "ADSF"...

// No virtual functions: title code reads our vtable at offset 0.
struct Object {
  void* const* vtable;
  Kind kind;
  std::atomic<long> refs{1};
};
void destroy(Object* o);

const char* kind_name(Kind k) {
  switch (k) {
    case Kind::Factory: return "factory";
    case Kind::File: return "file";
    case Kind::StatusArray: return "status array";
    case Kind::Queue: return "queue";
  }
  return "?";
}

void add_ref(Object* o) { o->refs.fetch_add(1, std::memory_order_relaxed); }
void release(Object* o) {
  if (o->kind == Kind::Factory) return;  // static
  if (o->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) destroy(o);
}

template <int N>
HRESULT WINAPI missing(Object* self) {
  static std::atomic<bool> logged{false};
  if (!logged.exchange(true)) logf("dstorage: %s slot %d is not implemented", kind_name(self->kind), N);
  return E_NOTIMPL;
}
HRESULT WINAPI query_interface(Object* self, const GUID*, void** out) {
  if (!out) return E_POINTER;
  add_ref(self);
  *out = self;
  return S_OK;
}
ULONG WINAPI add_ref_method(Object* self) { return static_cast<ULONG>(self->refs.fetch_add(1) + 1); }
ULONG WINAPI release_method(Object* self) {
  if (self->kind == Kind::Factory) return 1;
  const long left = self->refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
  if (left == 0) destroy(self);
  return static_cast<ULONG>(left);
}

struct File : Object {
  HANDLE handle = INVALID_HANDLE_VALUE;
  std::string name;
  ~File() {
    if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
  }
};

struct StatusArray : Object {
  uint32_t capacity = 0;
  std::unique_ptr<std::atomic<HRESULT>[]> entries;
};

// A read request as the title builds it.
struct Request {
  uint64_t options;
  void* destination;     // an address, or with kPageDestination an array of page numbers
  uint64_t page_offset;  // with kPageDestination: the low 16 bits, where in the first page it starts
  uint32_t destination_size;
  uint32_t reserved;
  const void* source;    // our file object, or with kMemorySource an address
  uint64_t offset;
  uint32_t source_size;
  uint32_t intermediate_size;
  uint64_t tag;
  const char* name;
};
static_assert(sizeof(Request) == 0x48);
static_assert(offsetof(Object, vtable) == 0);

struct QueueDesc {
  uint64_t source_type;
  uint16_t capacity;
  int8_t priority;
  const char* name;
  uint64_t unknown;  // the game sets 1
};

// A file request's read, made when the request is submitted (make_read, under the scheduler's
// lock: no system call, no buffer fill) and issued right after by the submitting thread with the
// lock let go (issue_reads), so the disk works on every submitted request at once while the
// workers decompress, and the workers never wait on the lock for it. The worker that runs the
// request waits for its read to be issued, then for its bytes. Ended (cancelled if still going)
// before its file is let go: drop().
struct Read {
  HANDLE file = INVALID_HANDLE_VALUE;
  OVERLAPPED ov{};
  std::unique_ptr<uint8_t[]> bytes;  // not filled first: the read writes all of it
  uint32_t size = 0;
  enum : int { kNotIssued, kIssued, kNotStarted };  // kNotStarted: the worker reads it itself
  std::atomic<int> issued{kNotIssued};
  bool pending = false;  // issued and not yet waited for
  ~Read() {
    if (pending) {
      CancelIoEx(file, &ov);
      DWORD got = 0;
      GetOverlappedResult(file, &ov, &got, TRUE);
    }
    if (ov.hEvent) CloseHandle(ov.hEvent);
  }
};

struct Command {
  bool status = false;
  bool submitted = false;
  enum State : uint8_t { Waiting, Running, Done } state = Waiting;
  HRESULT result = S_OK;
  Request request{};
  File* file = nullptr;          // referenced while the command lives
  StatusArray* array = nullptr;  // referenced while the command lives
  std::unique_ptr<Read> read;    // a file request's read, once submitted
  uint32_t index = 0;
  std::chrono::steady_clock::time_point at{};  // when submitted (the timing below)
};

struct Queue : Object {
  std::string name;
  uint32_t capacity = 0;
  bool closed = false;
  HRESULT failure = S_OK;  // the first since the previous status entry
  std::deque<Command> commands;
  size_t running = 0;
  size_t next = 0;     // commands before this index were taken by a worker, or are status entries
  size_t issuing = 0;  // submits issuing reads outside the lock (close waits for them)
};

void close_queue(Queue* q);

void destroy(Object* o) {
  switch (o->kind) {
    case Kind::File: delete static_cast<File*>(o); break;
    case Kind::StatusArray: delete static_cast<StatusArray*>(o); break;
    case Kind::Queue:
      close_queue(static_cast<Queue*>(o));
      delete static_cast<Queue*>(o);
      break;
    case Kind::Factory: break;
  }
}

// ---- the scheduler ----

struct Scheduler {
  std::mutex lock;
  std::condition_variable work;      // a request to start
  std::condition_variable finished;  // a request finished (full queues, Close)
  std::vector<Queue*> queues;
  size_t next_queue = 0;
  std::vector<std::thread> workers;
};

// Totals for report.json, apart from the scheduler: reporting must not start its threads.
std::atomic<uint64_t> g_requests{0}, g_bytes{0}, g_failures{0};
// Where the bytes go (memory-plan 2a: which writes can live on the card): to physical pages by
// number; to addresses in views of physical pages (of them, to card pages), elsewhere; and the
// requests that read title memory (their source in views of physical pages, on card pages).
struct Flow {
  std::atomic<uint64_t> to_pages{0}, to_views{0}, views_to_card{0}, to_other{0};
  std::atomic<uint64_t> from_memory{0}, from_views{0}, from_card{0};
};
Flow g_flow;

// How long the title's reads take, since the previous progress line (under the scheduler's lock):
// from submit to a worker starting the request, the request itself, and from submit to its status
// entry being written (what the title sees: its loads wait on these); the time the title was held
// in EnqueueRequest by a full queue. Tells reads slow on our side from loads paced by the frame.
struct Timing {
  std::chrono::steady_clock::time_point since = std::chrono::steady_clock::now();
  uint64_t requests = 0, waited_us = 0, waited_max_us = 0, ran_us = 0, ran_max_us = 0;
  uint64_t statuses = 0, status_us = 0, status_max_us = 0, held = 0, held_us = 0;
  uint64_t issued = 0, issue_us = 0;  // reads issued by the submitting threads, and their time
};
Timing g_timing;
uint64_t micros(std::chrono::steady_clock::duration d) {
  return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(d).count());
}
// The requests' time by step, in microseconds, summed since the last timing line (taken by it):
// the source read, zlib, BCPack, and the writes to the destination (the rest of the request).
enum Step { kStepRead, kStepZlib, kStepBcpack, kStepWrite, kSteps };
std::atomic<uint64_t> g_step_us[kSteps];
// Each step's time since the last mark; what follows the last mark counts as the writes.
struct Steps {
  std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();
  void mark(Step k) {
    const auto now = std::chrono::steady_clock::now();
    g_step_us[k].fetch_add(micros(now - last), std::memory_order_relaxed);
    last = now;
  }
  ~Steps() { mark(kStepWrite); }
};

Scheduler& scheduler();

void drop(Command& c) {
  c.read.reset();  // its read ended before its file can close
  if (c.file) release(c.file);
  if (c.array) release(c.array);
  c.file = nullptr;
  c.array = nullptr;
}

// Retires the queue's finished front: failures noted, status entries written in order.
void retire(Queue* q) {
  while (!q->commands.empty()) {
    Command& c = q->commands.front();
    if (!c.submitted) break;
    if (c.status) {
      c.array->entries[c.index].store(q->failure, std::memory_order_release);
      q->failure = S_OK;
      const uint64_t us = micros(std::chrono::steady_clock::now() - c.at);
      ++g_timing.statuses;
      g_timing.status_us += us;
      g_timing.status_max_us = std::max(g_timing.status_max_us, us);
    } else {
      if (c.state != Command::Done) break;
      if (FAILED(c.result) && q->failure == S_OK) q->failure = c.result;
    }
    drop(c);
    q->commands.pop_front();
    if (q->next) --q->next;
  }
}

// ---- executing a request ----

// A worker's buffers: the source's bytes, zlib's output, BCPack's. Kept from request to request
// while it has work, and given back once it has had none for kIdleMs (the bindings' pools' rule,
// kPoolIdleMs): run 254 found the workers holding 158 MiB in 12 such buffers long after the load,
// where the console's queues decompress through the title's staging buffer (32 MiB here).
thread_local std::vector<uint8_t> t_source, t_out, t_blocks;
constexpr auto kIdleMs = std::chrono::milliseconds(1000);

// BCPack's constant tables: not ours and not in the repository, read once from
// <root>	oolscpack	ables.bin (AMERICAS_BCPACK_TABLES names another file). nullptr when there
// are none: BCPack requests are then refused.
const formats::bcpack::Tables* bcpack_tables() {
  static const std::unique_ptr<formats::bcpack::Tables> tables = [] {
    std::filesystem::path file;
    wchar_t named[MAX_PATH] = {};
    if (GetEnvironmentVariableW(L"AMERICAS_BCPACK_TABLES", named, MAX_PATH)) file = named;
    else if (TitleProcess* p = process(); p && !p->cache_dir().empty()) file = p->cache_dir().parent_path() / "tools" / "bcpack" / "tables.bin";
    std::string error;
    std::vector<uint8_t> bytes;
    if (std::ifstream in = file.empty() ? std::ifstream() : std::ifstream(file, std::ios::binary); in) {
      bytes.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    } else {
      error = "no table file";
    }
    std::unique_ptr<formats::bcpack::Tables> t = error.empty() ? formats::bcpack::Tables::load(bytes, error) : nullptr;
    logf("dstorage: BCPack tables %s (%s)", t ? "loaded" : "unavailable", t ? narrow(file.wstring()).c_str() : error.c_str());
    return t;
  }();
  return tables.get();
}

// AMERICAS_BCPACK_CHECK=1 (diagnosis): every BCPack stream decoded again by the GDK's own decoder
// (BCPackDecompress in the GDK's devpctools BCPack.dll, under <root>\tools\gdkx-tools; or the DLL
// the switch names) and the two results compared: the streams by BC format, those that differ, and
// for the first 16 of them the first block that does. The GDK's decoder is the console's
// (ref\larp compared its own with it byte for byte on the title's streams).
using BcpackDecompress = HRESULT(__cdecl*)(size_t, void*, size_t, const void*, size_t);
BcpackDecompress gdk_bcpack() {
  static const BcpackDecompress fn = []() -> BcpackDecompress {
    wchar_t text[MAX_PATH] = {};
    const DWORD n = GetEnvironmentVariableW(L"AMERICAS_BCPACK_CHECK", text, MAX_PATH);
    if (!n || n >= MAX_PATH || (n == 1 && text[0] == L'0')) return nullptr;
    std::filesystem::path dll = text;
    if (n == 1 && text[0] == L'1') {
      dll.clear();
      std::error_code e;
      if (TitleProcess* p = process(); p && !p->cache_dir().empty()) {
        for (const auto& version : std::filesystem::directory_iterator(p->cache_dir().parent_path() / "tools" / "gdkx-tools" / "Microsoft GDK", e)) {
          const std::filesystem::path at = version.path() / "xbox" / "bin" / "devpctools" / "gen9" / "BCPack.dll";
          if (std::filesystem::exists(at, e)) dll = at;
        }
      }
    }
    HMODULE m = dll.empty() ? nullptr : LoadLibraryExW(dll.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    const auto f = m ? reinterpret_cast<BcpackDecompress>(GetProcAddress(m, "BCPackDecompress")) : nullptr;
    logf("dstorage: BCPack check %s (%s)", f ? "on: each stream decoded by the GDK's BCPackDecompress too" : "off: no GDK decoder",
         dll.empty() ? "no BCPack.dll found" : narrow(dll.wstring()).c_str());
    return f;
  }();
  return fn;
}

struct BcpackCheck {
  std::atomic<uint64_t> streams[8] = {}, differ[8] = {}, gdk_failed[8] = {}, ours_failed[8] = {};
  std::atomic<uint64_t> told{0}, checked{0};
};
BcpackCheck& bcpack_check_counts() {
  static BcpackCheck c;
  return c;
}

// AMERICAS_BCPACK_DUMP=<file> (measurement): the streams BCPack decodes, appended to <file> as
// records (u32 BC format, u32 packed bytes, u32 block bytes, the packed bytes), the first 20000 of
// the run: real streams for the decoder's bench (am-bcpack), which times ours and checks it against
// the GDK's decoder.
void bcpack_dump(int bc, std::span<const uint8_t> packed, size_t size) {
  static const std::wstring path = [] {
    wchar_t text[MAX_PATH] = {};
    const DWORD n = GetEnvironmentVariableW(L"AMERICAS_BCPACK_DUMP", text, MAX_PATH);
    return n && n < MAX_PATH ? std::wstring(text, n) : std::wstring();
  }();
  if (path.empty()) return;
  static std::mutex lock;
  static FILE* f = nullptr;
  static uint32_t streams = 0;
  std::lock_guard g(lock);
  if (streams >= 20000) return;
  if (!f && (_wfopen_s(&f, path.c_str(), L"wb") != 0 || !f)) {
    streams = 20000;
    logf("dstorage: AMERICAS_BCPACK_DUMP: %s not opened", narrow(path).c_str());
    return;
  }
  const uint32_t head[3] = {static_cast<uint32_t>(bc), static_cast<uint32_t>(packed.size()), static_cast<uint32_t>(size)};
  std::fwrite(head, sizeof head, 1, f);
  std::fwrite(packed.data(), 1, packed.size(), f);
  if (++streams == 20000) {
    std::fclose(f);
    logf("dstorage: AMERICAS_BCPACK_DUMP: 20000 streams written to %s", narrow(path).c_str());
  }
}

// `ours`: our decoder's blocks (empty when it failed).
void bcpack_check(int bc, std::span<const uint8_t> packed, std::span<const uint8_t> ours, size_t size, const char* source, uint64_t offset) {
  const BcpackDecompress gdk = gdk_bcpack();
  if (!gdk || bc < 1 || bc > 7) return;
  BcpackCheck& c = bcpack_check_counts();
  thread_local std::vector<uint8_t> theirs;
  theirs.assign(size, 0);
  const HRESULT hr = gdk(static_cast<size_t>(bc), theirs.data(), size, packed.data(), packed.size());
  ++c.streams[bc];
  const size_t block = bc == 1 || bc == 4 ? 8 : 16;
  std::string what;
  if (FAILED(hr)) {
    ++c.gdk_failed[bc];
    if (!ours.empty()) what = "the GDK's decoder failed (" + hex(static_cast<uint32_t>(hr)) + "), ours did not";
  } else if (ours.empty()) {
    ++c.ours_failed[bc];
    what = "ours failed, the GDK's did not";
  } else if (std::memcmp(ours.data(), theirs.data(), size) != 0) {
    ++c.differ[bc];
    size_t at = 0;
    while (at < size && ours[at] == theirs[at]) ++at;
    size_t blocks_differ = 0;
    for (size_t b = 0; b + block <= size; b += block) blocks_differ += std::memcmp(ours.data() + b, theirs.data() + b, block) != 0;
    const size_t first = at / block * block;
    what = "blocks differ: " + std::to_string(blocks_differ) + " of " + std::to_string(size / block) + ", the first " +
           std::to_string(at / block) + ": ours " + hex_bytes(ours.data() + first, block) + ", the GDK's " + hex_bytes(theirs.data() + first, block);
  }
  if (!what.empty() && c.told.fetch_add(1, std::memory_order_relaxed) < 16) {
    logf("dstorage: BCPack check (BC%d, %zu -> %zu bytes, %s offset 0x%llx): %s", bc, packed.size(), size, source,
         static_cast<unsigned long long>(offset), what.c_str());
  }
  if ((c.checked.fetch_add(1, std::memory_order_relaxed) + 1) % 2000 == 0) {
    std::string line;
    for (int k = 1; k <= 7; ++k) {
      if (!c.streams[k]) continue;
      line += " BC" + std::to_string(k) + " " + std::to_string(c.streams[k].load()) + " (differ " + std::to_string(c.differ[k].load()) +
              ", the GDK's failed " + std::to_string(c.gdk_failed[k].load()) + ", ours failed " + std::to_string(c.ours_failed[k].load()) + ")";
    }
    logf("dstorage: BCPack check, streams so far:%s", line.c_str());
  }
}

// A read on this thread, waited for (the file is opened for overlapped reads: its own event).
bool read_file(File* f, uint64_t offset, uint32_t size, std::vector<uint8_t>& out, HRESULT& hr) {
  thread_local HANDLE event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  out.resize(size);
  uint32_t done = 0;
  while (done < size) {
    OVERLAPPED ov{};
    const uint64_t at = offset + done;
    ov.Offset = static_cast<DWORD>(at);
    ov.OffsetHigh = static_cast<DWORD>(at >> 32);
    ov.hEvent = event;
    DWORD got = 0;
    if ((!ReadFile(f->handle, out.data() + done, size - done, nullptr, &ov) && GetLastError() != ERROR_IO_PENDING) ||
        !GetOverlappedResult(f->handle, &ov, &got, TRUE)) {
      hr = HRESULT_FROM_WIN32(GetLastError());
      return false;
    }
    if (!got) {
      hr = HRESULT_FROM_WIN32(ERROR_HANDLE_EOF);
      return false;
    }
    done += got;
  }
  return true;
}

// The title's memory may be bad; a fault fails the request instead of the process.
bool guarded_copy(void* to, const void* from, size_t size) {
  __try {
    std::memcpy(to, from, size);
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}

void log_refused(const Request& r, const char* why) {
  static std::atomic<int> logged{0};
  if (logged.fetch_add(1) < 24) {
    logf("dstorage: request refused (%s): options 0x%s, %u -> %u bytes, %s", why, hex(r.options).c_str(), r.source_size,
         r.destination_size, r.name ? r.name : "");
  }
}

// Under the scheduler's lock, at submit: a file request's read made, to be issued once the lock is
// let go (none: the worker reads it).
Read* make_read(Command& c) {
  if (c.status || c.read || !c.file || (c.request.options & (kMemorySource | kTransformMask | kPageSource)) || !c.request.source_size) return nullptr;
  auto r = std::make_unique<Read>();
  r->file = c.file->handle;
  r->size = c.request.source_size;
  r->ov.Offset = static_cast<DWORD>(c.request.offset);
  r->ov.OffsetHigh = static_cast<DWORD>(c.request.offset >> 32);
  c.read = std::move(r);
  return c.read.get();
}

// Outside the lock, in submit order: each read's buffer, event and ReadFile; a worker that took the
// request waits for this (Read::issued).
void issue_read(Read* r) {
  int state = Read::kNotStarted;
  r->bytes.reset(new (std::nothrow) uint8_t[r->size]);
  r->ov.hEvent = r->bytes ? CreateEventW(nullptr, TRUE, FALSE, nullptr) : nullptr;
  if (r->ov.hEvent && (ReadFile(r->file, r->bytes.get(), r->size, nullptr, &r->ov) || GetLastError() == ERROR_IO_PENDING)) {
    r->pending = true;
    state = Read::kIssued;
  }
  r->issued.store(state, std::memory_order_release);
  r->issued.notify_all();
}

// The bytes of a read issued at submit, waited for; false (hr set) when it failed or came short,
// or was never started (the caller reads the file itself).
bool finish_read(Read* read, uint32_t size, HRESULT& hr) {
  read->issued.wait(Read::kNotIssued, std::memory_order_acquire);
  if (read->issued.load(std::memory_order_acquire) == Read::kNotStarted) {
    hr = E_PENDING;
    return false;
  }
  DWORD got = 0;
  const bool ok = GetOverlappedResult(read->file, &read->ov, &got, TRUE) != 0;
  read->pending = false;
  if (!ok) {
    hr = HRESULT_FROM_WIN32(GetLastError());
    return false;
  }
  if (got != size) {
    hr = HRESULT_FROM_WIN32(ERROR_HANDLE_EOF);
    return false;
  }
  return true;
}

HRESULT execute(const Request& r, Read* read) {
  script_on_load();  // AMERICAS_SCRIPT's "next" waits for loading to stop
  if (r.options & (kTransformMask | kPageSource)) {
    log_refused(r, "transform not implemented yet");
    return E_NOTIMPL;
  }
  const int bc = static_cast<int>((r.options & kBcpackMask) >> 1);
  const formats::bcpack::Tables* tables = bc ? bcpack_tables() : nullptr;
  if (bc && !tables) {
    log_refused(r, "no BCPack tables (tools\bcpack\tables.bin)");
    return E_NOTIMPL;
  }
  Steps steps;
  // The source's bytes.
  const uint8_t* src = nullptr;
  HRESULT hr = S_OK;
  if (r.options & kMemorySource) {
    g_flow.from_memory += r.source_size;
    if (mem::title_memory().in_physical_view(r.source)) g_flow.from_views += r.source_size;
    if (mem::title_memory().card_homed_any(reinterpret_cast<uint64_t>(r.source), r.source_size)) g_flow.from_card += r.source_size;
    t_source.resize(r.source_size);
    if (!guarded_copy(t_source.data(), r.source, r.source_size)) return E_INVALIDARG;
    src = t_source.data();
  } else if (read && (finish_read(read, r.source_size, hr) || hr != E_PENDING)) {
    if (FAILED(hr)) return hr;
    src = read->bytes.get();
  } else {
    hr = S_OK;  // (a read never started: read here)
    auto* f = static_cast<File*>(const_cast<void*>(r.source));
    if (!f || f->kind != Kind::File) return E_INVALIDARG;
    if (!read_file(f, r.offset, r.source_size, t_source, hr)) return hr;
    src = t_source.data();
  }
  steps.mark(kStepRead);
  // What goes to the destination.
  std::span<const uint8_t> data(src, r.source_size);
  // The console's order: zlib first (into the intermediate size when BCPack follows), then BCPack.
  if (r.options & kZlib) {
    t_out.resize(bc ? r.intermediate_size : r.destination_size);
    const auto res = formats::inflate_zlib(data, t_out);
    // The destination full before the stream ends: what fits is kept, as the decompression
    // hardware stops at the destination's size (the game reads parts of larger streams so).
    const bool full = res.status == formats::InflateStatus::OutputFull;
    if (full) {
      static std::atomic<int> told{0};
      if (told.fetch_add(1) < 32) {
        // How long the stream really is, to tell a short destination from a wrong source.
        std::vector<uint8_t> whole(std::max<size_t>(t_out.size() * 64, size_t{16} << 20));
        const auto all = formats::inflate_zlib(data, whole);
        logf("dstorage: zlib stream longer than its destination (%u -> %zu bytes, whole stream %s %llu bytes): what fits is "
             "kept; options 0x%s, %s offset 0x%llx, intermediate %u, %s",
             r.source_size, t_out.size(), formats::inflate_status_name(all.status), static_cast<unsigned long long>(all.written),
             hex(r.options).c_str(), (r.options & kMemorySource) ? "memory" : static_cast<const File*>(r.source)->name.c_str(),
             static_cast<unsigned long long>(r.offset), r.intermediate_size, r.name ? r.name : "");
        const auto* q = reinterpret_cast<const uint64_t*>(&r);
        logf("dstorage:   request words %016llx %016llx %016llx %016llx %016llx %016llx %016llx %016llx %016llx",
             q[0], q[1], q[2], q[3], q[4], q[5], q[6], q[7], q[8]);
      }
    }
    if (res.status != formats::InflateStatus::Ok && !full) {
      static std::atomic<int> told{0};
      if (told.fetch_add(1) < 8) {
        logf("dstorage: zlib %s: %u -> %llu of %zu bytes", formats::inflate_status_name(res.status), r.source_size,
             static_cast<unsigned long long>(res.written), t_out.size());
      }
      log_refused(r, "zlib stream does not inflate");
      return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    }
    data = std::span<const uint8_t>(t_out.data(), full ? t_out.size() : res.written);
    steps.mark(kStepZlib);
  } else if (!bc && r.source_size != r.destination_size) {
    return E_INVALIDARG;
  }
  if (bc) {
    t_blocks.resize(r.destination_size);
    const formats::bcpack::Status st = formats::bcpack::decode(bc, data, t_blocks, *tables);
    bcpack_dump(bc, data, t_blocks.size());
    bcpack_check(bc, data, st == formats::bcpack::Status::Ok ? std::span<const uint8_t>(t_blocks) : std::span<const uint8_t>(), t_blocks.size(),
                 (r.options & kMemorySource) ? "memory" : static_cast<const File*>(r.source)->name.c_str(), r.offset);
    if (st != formats::bcpack::Status::Ok) {
      static std::atomic<int> told{0};
      if (told.fetch_add(1) < 8) logf("dstorage: BCPack (BC%d) %s", bc, formats::bcpack::status_name(st));
      log_refused(r, "BCPack");
      return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    }
    data = t_blocks;
    steps.mark(kStepBcpack);
  }
  if (r.options & kPageDestination) {
    // AMERICAS_SKIP_PAGE_WRITES (diagnosis): page destinations are not written, the request
    // reported done.
    static const bool skip = GetEnvironmentVariableA("AMERICAS_SKIP_PAGE_WRITES", nullptr, 0) != 0;
    if (skip) return S_OK;
    g_flow.to_pages += data.size();
    const uint64_t within = r.page_offset & 0xFFFF;
    const uint64_t pages = (within + data.size() + kPage - 1) / kPage;
    std::vector<uint64_t> numbers(pages);
    if (!guarded_copy(numbers.data(), r.destination, pages * sizeof(uint64_t))) return E_INVALIDARG;
    // A page list still holding 0 (no page) is filled later by the title, possibly by GPU work
    // behind us (octa_imposters.ttpf's page lists sit in GPU-visible memory): read it again for
    // up to 20 s before giving up. (2 s was too short while the world loads at a frame or two a
    // second: props' page lists were filled after the requests had failed.)
    if (std::find(numbers.begin(), numbers.end(), uint64_t{0}) != numbers.end()) {
      const ULONGLONG start = GetTickCount64();
      bool filled = false;
      while (!filled && GetTickCount64() - start < 20000) {
        Sleep(5);
        if (!guarded_copy(numbers.data(), r.destination, pages * sizeof(uint64_t))) return E_INVALIDARG;
        filled = std::find(numbers.begin(), numbers.end(), uint64_t{0}) == numbers.end();
      }
      static std::atomic<int> told{0};
      if (told.fetch_add(1) < 16) {
        logf("dstorage: a page list held page 0 at execution; %s after %llu ms", filled ? "filled" : "still 0",
             static_cast<unsigned long long>(GetTickCount64() - start));
      }
    }
    if (!mem::title_memory().write_pages(numbers.data(), pages, within, data.data(), data.size())) {
      const DWORD error = GetLastError();
      static std::atomic<int> told{0};
      if (told.fetch_add(1) < 16) {
        // Which page numbers the pool refuses: not a multiple of 16, or not allocated (freed?).
        std::string list;
        for (uint64_t k = 0; k < pages && k < 8; ++k) {
          list += (k ? " " : "") + hex(numbers[k]) + (mem::title_memory().is_allocated_page(numbers[k]) ? "" : "(not allocated)");
        }
        logf("dstorage: page destination refused (error %lu): %llu bytes at +0x%llx over %llu pages: %s", error,
             static_cast<unsigned long long>(data.size()), static_cast<unsigned long long>(within),
             static_cast<unsigned long long>(pages), list.c_str());
      }
      return HRESULT_FROM_WIN32(error);
    }
    // The title may move what the list names while the request runs (its pages handed elsewhere
    // and the list rewritten; run 1217-2328 found lists rewritten 15-94 ms after their requests
    // were enqueued, then crashed on a resource whose pointers read null). The list is read again
    // after the write and the bytes written to its new pages too, until it holds still: what the
    // title reads after the status entry is what the list names then (pengvin's land() does the same).
    std::vector<uint64_t> now(pages);
    for (int again = 0; again < 3; ++again) {
      if (!guarded_copy(now.data(), r.destination, pages * sizeof(uint64_t))) break;
      if (now == numbers || std::find(now.begin(), now.end(), uint64_t{0}) != now.end()) break;
      static std::atomic<int> told{0};
      if (told.fetch_add(1) < 16) {
        logf("dstorage: a page list changed during its write (first page 0x%llx, now 0x%llx): written to its new pages too",
             static_cast<unsigned long long>(numbers[0]), static_cast<unsigned long long>(now[0]));
      }
      numbers.swap(now);
      if (!mem::title_memory().write_pages(numbers.data(), pages, within, data.data(), data.size())) break;
    }
    return S_OK;
  }
  // Into the title's views of physical pages: the bytes of pages that live on the card, or never
  // touched can, go to their card pages (memory-plan 2a); the rest through the views, whose pages
  // commit on touch.
  thread_local std::vector<std::pair<uint64_t, uint64_t>> left;
  const auto destination = reinterpret_cast<uint64_t>(r.destination);
  const bool in_views = mem::title_memory().in_physical_view(r.destination);
  if (in_views) {
    g_flow.to_views += data.size();
    mem::title_memory().write_to_card(destination, data.data(), data.size(), left);
  } else {
    g_flow.to_other += data.size();
    left.assign(1, {0, data.size()});
  }
  uint64_t to_ram = 0;
  for (const auto& [from, end] : left) {
    if (!guarded_copy(reinterpret_cast<void*>(destination + from), data.data() + from, end - from)) return E_INVALIDARG;
    to_ram += end - from;
  }
  if (in_views) {
    g_flow.views_to_card += data.size() - to_ram;
    mem::title_memory().census_written(destination, data.size());  // AMERICAS_PAGE_CENSUS=1
  }
  // AMERICAS_WATCH_ADDR=<hex> (diagnosis): requests whose destination covers that address are
  // logged with their source and the 8 bytes they put there.
  static const uint64_t watch = [] {
    char text[32] = {};
    return GetEnvironmentVariableA("AMERICAS_WATCH_ADDR", text, sizeof text) ? std::strtoull(text, nullptr, 16) : 0ull;
  }();
  if (const uint64_t at = reinterpret_cast<uint64_t>(r.destination); watch && watch >= at && watch < at + data.size()) {
    uint64_t v = 0;
    std::memcpy(&v, data.data() + (watch - at), std::min<size_t>(8, data.size() - (watch - at)));
    logf("dstorage: watched 0x%llx written by a request: %s offset 0x%llx, %u -> %zu bytes at 0x%llx, options 0x%s: 0x%016llx",
         static_cast<unsigned long long>(watch),
         (r.options & kMemorySource) ? "memory" : static_cast<const File*>(r.source)->name.c_str(),
         static_cast<unsigned long long>(r.offset), r.source_size, data.size(), static_cast<unsigned long long>(at),
         hex(r.options).c_str(), static_cast<unsigned long long>(v));
  }
  // Textures over these bytes are uploaded again, lazy-pool copies of their pages too. (Page
  // destinations above are reported by write_pages, through gpu_memory's storage_pages_written.)
  d3d12x::notify_title_write(reinterpret_cast<uint64_t>(r.destination), data.size());
  return S_OK;
}

void worker() {
  Scheduler& s = scheduler();
  std::unique_lock<std::mutex> lock(s.lock);
  for (;;) {
    // The next submitted request waiting, queues served in turn.
    Queue* q = nullptr;
    Command* c = nullptr;
    for (size_t n = 0; n < s.queues.size() && !c; ++n) {
      Queue* candidate = s.queues[(s.next_queue + n) % s.queues.size()];
      // Requests start in queue order: from the queue's cursor, past status entries and requests
      // a close ended.
      while (candidate->next < candidate->commands.size()) {
        Command& x = candidate->commands[candidate->next];
        if (!x.submitted) break;
        ++candidate->next;
        if (!x.status && x.state == Command::Waiting) {
          q = candidate;
          c = &x;
          s.next_queue = (s.next_queue + n + 1) % s.queues.size();
          break;
        }
      }
    }
    if (!c) {
      if (s.work.wait_for(lock, kIdleMs) == std::cv_status::timeout) {
        for (std::vector<uint8_t>* v : {&t_source, &t_out, &t_blocks}) std::vector<uint8_t>().swap(*v);
      }
      continue;
    }
    c->state = Command::Running;
    ++q->running;
    const Request request = c->request;
    Read* const read = c->read.get();  // (the command stays put while it runs)
    const auto started = std::chrono::steady_clock::now();
    {
      const uint64_t us = micros(started - c->at);
      g_timing.waited_us += us;
      g_timing.waited_max_us = std::max(g_timing.waited_max_us, us);
    }
    lock.unlock();
    HRESULT hr;
    try {
      hr = execute(request, read);
    } catch (const std::bad_alloc&) {
      // A request larger than the memory there is: refused, not the end of the run.
      log_refused(request, "out of memory");
      logf("dstorage: request refused for want of memory: options 0x%s, offset 0x%llx, %u -> %u bytes (intermediate %u)",
           hex(request.options).c_str(), static_cast<unsigned long long>(request.offset), request.source_size,
           request.destination_size, request.intermediate_size);
      hr = E_OUTOFMEMORY;
    }
    // A large request's buffers are let go rather than kept for the next.
    for (std::vector<uint8_t>* v : {&t_source, &t_out, &t_blocks}) {
      if (v->capacity() > (64u << 20)) std::vector<uint8_t>().swap(*v);
    }
    // Progress, for telling a slow load from a stalled one.
    const uint64_t n = g_requests.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n % 1000 == 0) {
      logf("dstorage: %llu requests so far, %llu MiB, %llu failed (last %s); written to physical pages by number %llu MiB, to "
           "addresses in their views %llu MiB (to card pages %llu), elsewhere %llu MiB; read from memory %llu MiB (in physical pages' views %llu, on "
           "card pages %llu); at %.1f s",
           static_cast<unsigned long long>(n), static_cast<unsigned long long>(g_bytes.load() >> 20),
           static_cast<unsigned long long>(g_failures.load()),
           (request.options & kMemorySource) ? "from memory" : static_cast<const File*>(request.source)->name.c_str(),
           static_cast<unsigned long long>(g_flow.to_pages.load() >> 20), static_cast<unsigned long long>(g_flow.to_views.load() >> 20),
           static_cast<unsigned long long>(g_flow.views_to_card.load() >> 20), static_cast<unsigned long long>(g_flow.to_other.load() >> 20), static_cast<unsigned long long>(g_flow.from_memory.load() >> 20),
           static_cast<unsigned long long>(g_flow.from_views.load() >> 20), static_cast<unsigned long long>(g_flow.from_card.load() >> 20), run_seconds());
    }
    g_bytes.fetch_add(request.destination_size, std::memory_order_relaxed);
    if (FAILED(hr) && g_failures.fetch_add(1, std::memory_order_relaxed) < 16) {
      // The first failures, whatever their path (the refusals above say why; these say what).
      logf("dstorage: request failed 0x%08lx: options 0x%s, %s offset 0x%llx, %u -> %u bytes (intermediate %u), to %p",
           static_cast<unsigned long>(hr), hex(request.options).c_str(),
           (request.options & kMemorySource) ? "memory" : static_cast<const File*>(request.source)->name.c_str(),
           static_cast<unsigned long long>(request.offset), request.source_size, request.destination_size,
           request.intermediate_size, request.destination);
    }
    lock.lock();
    {
      const uint64_t us = micros(std::chrono::steady_clock::now() - started);
      ++g_timing.requests;
      g_timing.ran_us += us;
      g_timing.ran_max_us = std::max(g_timing.ran_max_us, us);
    }
    c->state = Command::Done;  // deque elements stay put: only the front is ever removed
    c->result = hr;
    --q->running;
    retire(q);
    s.finished.notify_all();
    if (n % 1000 == 0) {
      const Timing t = g_timing;
      g_timing = Timing{};
      size_t waiting = 0;
      for (const Queue* x : s.queues) {
        for (const Command& y : x->commands) waiting += !y.status && y.state == Command::Waiting;
      }
      const double over = std::chrono::duration<double>(g_timing.since - t.since).count();
      const auto avg = [](uint64_t sum, uint64_t count) { return count ? sum / 1000.0 / count : 0.0; };
      logf("dstorage: the last %llu requests in %.1f s (%u workers busy %.0f%%): waited for a worker %.1f ms on average (the "
           "longest %.1f), ran %.2f ms (the longest %.1f); %llu status entries written %.1f ms after their submit on average "
           "(the longest %.1f); the title held by a full queue %llu times, %.1f ms; %zu waiting now; %llu reads issued by the "
           "submitting threads in %.1f ms (outside the lock); their running by step: "
           "reading %.0f ms, zlib %.0f ms, BCPack %.0f ms, writing %.0f ms",
           static_cast<unsigned long long>(t.requests), over, static_cast<unsigned>(s.workers.size()),
           over > 0 && !s.workers.empty() ? t.ran_us / 1e4 / over / s.workers.size() : 0.0, avg(t.waited_us, t.requests),
           t.waited_max_us / 1000.0, avg(t.ran_us, t.requests), t.ran_max_us / 1000.0,
           static_cast<unsigned long long>(t.statuses), avg(t.status_us, t.statuses), t.status_max_us / 1000.0,
           static_cast<unsigned long long>(t.held), t.held_us / 1000.0, waiting, static_cast<unsigned long long>(t.issued),
           t.issue_us / 1000.0, g_step_us[kStepRead].exchange(0) / 1000.0,
           g_step_us[kStepZlib].exchange(0) / 1000.0, g_step_us[kStepBcpack].exchange(0) / 1000.0,
           g_step_us[kStepWrite].exchange(0) / 1000.0);
    }
  }
}

Scheduler& scheduler() {
  static Scheduler* const s = [] {
    auto* sch = new Scheduler;
    // A worker per hardware thread (no cap of our own): requests come in bursts, and with half as
    // many a burst's requests waited 30-700 ms for a worker on average while the workers were
    // busy 7-26% of the time (run slot-views, the timing line below).
    const unsigned n = std::max(std::thread::hardware_concurrency(), 2u);
    for (unsigned i = 0; i < n; ++i) {
      sch->workers.emplace_back(&worker);
      SetThreadDescription(sch->workers.back().native_handle(), L"americas dstorage");
      // Highest: a request it is late to take holds the title's load, and a worker runs ~1 ms a
      // request and otherwise waits on the disk, so it starves nothing. Runs 1217-1853, -1913 and
      // -2037: 10-45 ms waits with the workers 1-25% busy, at normal, above normal and time-critical
      // alike, while the title's threads ran at the levels it asked (8 time-critical, 14 highest on
      // this PC's 8 hardware threads). Its levels are kept, not passed on, since (hle system.cpp):
      // its threads run at normal, and highest is above every one of them.
      SetThreadPriority(sch->workers.back().native_handle(), THREAD_PRIORITY_HIGHEST);
    }
    for (auto& t : sch->workers) t.detach();
    return sch;
  }();
  return *s;
}

// ---- queue methods ----

// Under the lock: the queue's unsubmitted commands submitted, their reads made (returned, to be
// issued by issue_reads once the lock is let go) and a worker woken for each request.
std::vector<Read*> submit_locked(Scheduler& s, Queue* q) {
  const auto now = std::chrono::steady_clock::now();
  std::vector<Read*> reads;
  size_t requests = 0;
  for (size_t k = q->commands.size(); k-- > 0;) {  // the unsubmitted are at the back
    Command& c = q->commands[k];
    if (c.submitted) break;
    requests += !c.status;
  }
  for (Command& c : q->commands) {
    if (c.submitted) continue;
    c.submitted = true;
    c.at = now;
    if (Read* r = make_read(c)) reads.push_back(r);
  }
  if (!reads.empty()) ++q->issuing;
  retire(q);
  if (requests >= s.workers.size()) s.work.notify_all();
  else for (size_t k = 0; k < requests; ++k) s.work.notify_one();
  s.finished.notify_all();
  return reads;
}

// With the lock held on entry and on return: the reads submit_locked made, issued with it let go.
void issue_reads(Scheduler& s, Queue* q, const std::vector<Read*>& reads, std::unique_lock<std::mutex>& lock) {
  if (reads.empty()) return;
  lock.unlock();
  const auto started = std::chrono::steady_clock::now();
  for (Read* r : reads) issue_read(r);
  const uint64_t us = micros(std::chrono::steady_clock::now() - started);
  lock.lock();
  g_timing.issued += reads.size();
  g_timing.issue_us += us;
  --q->issuing;
  s.finished.notify_all();
}

void enqueue(Queue* q, Command c) {
  Scheduler& s = scheduler();
  std::unique_lock<std::mutex> lock(s.lock);
  // One slot stays free, as the console's count of empty slots says.
  const auto room = [&] { return q->closed || q->commands.size() + 1 < std::max<uint32_t>(q->capacity, 2); };
  if (!room()) {
    const auto held = std::chrono::steady_clock::now();
    s.finished.wait(lock, room);
    ++g_timing.held;
    g_timing.held_us += micros(std::chrono::steady_clock::now() - held);
  }
  if (q->closed) {
    drop(c);
    return;
  }
  q->commands.push_back(std::move(c));
  size_t unsubmitted = 0;
  for (const Command& x : q->commands) unsubmitted += !x.submitted;
  if (unsubmitted >= std::max<uint32_t>(q->capacity / 2, 1)) issue_reads(s, q, submit_locked(s, q), lock);
}

void WINAPI queue_enqueue_request(Queue* q, const Request* r) {
  if (!r) return;
  Command c;
  c.request = *r;
  if (!(r->options & kMemorySource)) {
    auto* f = static_cast<File*>(const_cast<void*>(r->source));
    if (f && f->kind == Kind::File) {
      add_ref(f);
      c.file = f;
    }
  }
  enqueue(q, std::move(c));
}
void WINAPI queue_enqueue_status(Queue* q, StatusArray* a, uint32_t index) {
  if (!a || a->kind != Kind::StatusArray || index >= a->capacity) return;
  a->entries[index].store(kPending, std::memory_order_release);
  add_ref(a);
  Command c;
  c.status = true;
  c.array = a;
  c.index = index;
  enqueue(q, std::move(c));
}
void WINAPI queue_submit(Queue* q) {
  Scheduler& s = scheduler();
  std::unique_lock<std::mutex> lock(s.lock);
  issue_reads(s, q, submit_locked(s, q), lock);
}
// Ends the queue: what was not started never completes; returns once what runs has finished.
void close_queue(Queue* q) {
  Scheduler& s = scheduler();
  std::unique_lock<std::mutex> lock(s.lock);
  if (q->closed) return;
  q->closed = true;
  for (Command& c : q->commands) {
    if (c.state == Command::Waiting) c.state = Command::Done, c.result = E_ABORT;
  }
  s.finished.wait(lock, [&] { return q->running == 0 && q->issuing == 0; });
  for (Command& c : q->commands) drop(c);
  q->commands.clear();
  q->next = 0;
  s.queues.erase(std::remove(s.queues.begin(), s.queues.end(), q), s.queues.end());
  s.next_queue = 0;
  s.finished.notify_all();
}

void WINAPI queue_close(Queue* q) { close_queue(q); }

bool WINAPI status_is_complete(StatusArray* a, uint32_t index) {
  return a && index < a->capacity && a->entries[index].load(std::memory_order_acquire) != kPending;
}
HRESULT WINAPI status_result(StatusArray* a, uint32_t index) {
  if (!a || index >= a->capacity) return E_INVALIDARG;
  return a->entries[index].load(std::memory_order_acquire);
}

#define AM_SLOT(f) reinterpret_cast<void*>(&f)
void* const kFileVtable[] = {AM_SLOT(query_interface), AM_SLOT(add_ref_method), AM_SLOT(release_method),
                             AM_SLOT(missing<3>), AM_SLOT(missing<4>), AM_SLOT(missing<5>), AM_SLOT(missing<6>),
                             AM_SLOT(missing<7>)};
void* const kStatusVtable[] = {AM_SLOT(query_interface), AM_SLOT(add_ref_method), AM_SLOT(release_method),
                               AM_SLOT(status_is_complete), AM_SLOT(status_result), AM_SLOT(missing<5>),
                               AM_SLOT(missing<6>)};
void* const kQueueVtable[] = {AM_SLOT(query_interface), AM_SLOT(add_ref_method), AM_SLOT(release_method),
                              AM_SLOT(queue_enqueue_request), AM_SLOT(queue_enqueue_status), AM_SLOT(missing<5>),
                              AM_SLOT(queue_submit), AM_SLOT(missing<7>), AM_SLOT(queue_close), AM_SLOT(missing<9>),
                              AM_SLOT(missing<10>), AM_SLOT(missing<11>)};

// ---- the factory ----

HRESULT WINAPI factory_open_file(Object*, const wchar_t* path, const GUID*, void** out) {
  if (!path || !out) return E_INVALIDARG;
  *out = nullptr;
  HANDLE h = files::open_for_reading(path);
  if (h == INVALID_HANDLE_VALUE) {
    const DWORD error = GetLastError();
    logf("dstorage: cannot open %s (error %lu)", narrow(path).c_str(), error);
    return HRESULT_FROM_WIN32(error);
  }
  auto* f = new File;
  f->vtable = kFileVtable;
  f->kind = Kind::File;
  f->handle = h;
  f->name = narrow(path);
  static std::atomic<int> logged{0};
  if (logged.fetch_add(1) < 64) logf("dstorage: opened %s", f->name.c_str());
  *out = f;
  return S_OK;
}
HRESULT WINAPI factory_create_status_array(Object*, uint32_t capacity, const char* name, const GUID*, void** out) {
  if (!out || !capacity) return E_INVALIDARG;
  auto* a = new StatusArray;
  a->vtable = kStatusVtable;
  a->kind = Kind::StatusArray;
  a->capacity = capacity;
  a->entries = std::make_unique<std::atomic<HRESULT>[]>(capacity);
  for (uint32_t i = 0; i < capacity; ++i) a->entries[i].store(S_OK);
  logf("dstorage: status array of %u (%s)", capacity, name ? name : "");
  *out = a;
  return S_OK;
}
HRESULT WINAPI factory_set_staging_buffer_size(Object*, uint32_t size) {
  logf("dstorage: staging buffer %s", format_bytes(size).c_str());
  return S_OK;
}
HRESULT WINAPI factory_create_queue(Object*, const QueueDesc* desc, const GUID*, void** out) {
  if (!desc || !out) return E_INVALIDARG;
  auto* q = new Queue;
  q->vtable = kQueueVtable;
  q->kind = Kind::Queue;
  q->capacity = std::max<uint32_t>(desc->capacity, 2);
  q->name = desc->name ? desc->name : "";
  Scheduler& s = scheduler();
  {
    std::lock_guard<std::mutex> lock(s.lock);
    s.queues.push_back(q);
  }
  logf("dstorage: queue %s (source type %llu, capacity %u, priority %d)", q->name.c_str(),
       static_cast<unsigned long long>(desc->source_type), q->capacity, desc->priority);
  *out = q;
  return S_OK;
}

void* const kFactoryVtable[] = {
    AM_SLOT(query_interface), AM_SLOT(add_ref_method), AM_SLOT(release_method), AM_SLOT(missing<3>),
    AM_SLOT(factory_open_file), AM_SLOT(factory_create_status_array), AM_SLOT(missing<6>), AM_SLOT(missing<7>),
    AM_SLOT(factory_set_staging_buffer_size), AM_SLOT(missing<9>), AM_SLOT(factory_create_queue), AM_SLOT(missing<11>),
    AM_SLOT(missing<12>), AM_SLOT(missing<13>), AM_SLOT(missing<14>), AM_SLOT(missing<15>)};
#undef AM_SLOT

struct Factory : Object {};
Factory& factory() {
  static Factory* const f = [] {
    auto* x = new Factory;
    x->vtable = kFactoryVtable;
    x->kind = Kind::Factory;
    return x;
  }();
  return *f;
}

constexpr GUID kFactoryIid = gdk::guid("62959d11-d45f-4884-a0a3-f7862ea243ae");

HRESULT WINAPI my_DStorageGetFactory(const GUID* iid, void** out) {
  if (!out) return E_POINTER;
  *out = nullptr;
  if (!iid || !IsEqualGUID(*iid, kFactoryIid)) {
    logf("dstorage: DStorageGetFactory for an interface we do not know");
    return E_NOINTERFACE;
  }
  *out = &factory();
  return S_OK;
}

}  // namespace

void write_storage_report(JsonWriter& j) {
  j.begin_object().field("requests", g_requests.load()).field("bytes", g_bytes.load()).field("failures", g_failures.load());
  j.end_object();
}

void add_storage(std::vector<hle::Function>& out) {
  out.push_back(hle::Function{"xcrdapi.dll", "DStorageGetFactory", reinterpret_cast<void*>(&my_DStorageGetFactory)});
}

// The storage requests made so far (AMERICAS_SCRIPT's "storage <N>" waits for a count).
uint64_t requests_made() { return g_requests.load(std::memory_order_relaxed); }

}  // namespace am::rt::storage
