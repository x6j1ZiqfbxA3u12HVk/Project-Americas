// XGameRuntime: QueryApiImpl and the XTaskQueue / XAsync core every other area builds on.

#include <windows.h>

#include <atomic>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include "runtime/constant_ring.h"
#include "runtime/gdk/runtime.h"
#include "runtime/gdk/task_queue.h"
#include "runtime/files/console_paths.h"
#include "runtime/hle/registry.h"
#include "test.h"

namespace {

using namespace am::rt::gdk;

struct Log {
  std::vector<int> order;
  int canceled = 0;
};
struct Call {
  Log* log;
  int id;
};

void CALLBACK record(void* context, bool canceled) {
  auto* c = static_cast<Call*>(context);
  c->log->order.push_back(c->id);
  if (canceled) ++c->log->canceled;
}

std::atomic<int> g_count{0};
std::atomic<int> g_concurrent{0};
std::atomic<int> g_max_concurrent{0};
void CALLBACK count(void* event, bool) {
  const int now = ++g_concurrent;
  int seen = g_max_concurrent.load();
  while (now > seen && !g_max_concurrent.compare_exchange_weak(seen, now)) {
  }
  Sleep(1);
  --g_concurrent;
  if (++g_count == 20) SetEvent(static_cast<HANDLE>(event));
}

void CALLBACK terminated(void* flag) { *static_cast<bool*>(flag) = true; }

int g_monitored = 0;
void CALLBACK monitor(void*, TaskQueue*, PortId port) { g_monitored += port == PortId::Work; }

// A provider that schedules its work, and completes with 4 bytes of result.
HRESULT CALLBACK four_bytes(AsyncOp op, const AsyncProviderData* data) {
  switch (op) {
    case AsyncOp::Begin:
      return async_schedule(data->async, 0);
    case AsyncOp::DoWork:
      async_complete(data->async, S_OK, 4);
      return S_OK;
    case AsyncOp::GetResult:
      std::memcpy(data->buffer, "done", 4);
      return S_OK;
    default:
      return S_OK;
  }
}
HRESULT CALLBACK fails_to_begin(AsyncOp op, const AsyncProviderData*) { return op == AsyncOp::Begin ? E_FAIL : S_OK; }
HRESULT CALLBACK does_nothing(AsyncOp, const AsyncProviderData*) { return S_OK; }
HRESULT CALLBACK aborts_on_cancel(AsyncOp op, const AsyncProviderData* data) {
  if (op == AsyncOp::Cancel) async_complete(data->async, E_ABORT, 0);
  return S_OK;
}
HRESULT CALLBACK work_returns_7(AsyncBlock*) { return 7; }

int g_completions = 0;
void CALLBACK completed(AsyncBlock*) { ++g_completions; }

}  // namespace

TEST_CASE(runtime_guid_and_query) {
  const GUID g = guid("073b7dcb-1fcf-4030-94be-e3c9eb623428");
  CHECK(g.Data1 == 0x073b7dcb && g.Data2 == 0x1fcf && g.Data3 == 0x4030 && g.Data4[0] == 0x94 && g.Data4[7] == 0x28);
  void* object = reinterpret_cast<void*>(1);
  CHECK(query_api(&g, &g, &object) == S_OK && object);
  // Slot 12 is XTaskQueueCreate, called with the object first.
  using Create = HRESULT(WINAPI*)(void*, DispatchMode, DispatchMode, TaskQueue**);
  const auto create = reinterpret_cast<Create>((*static_cast<void***>(object))[12]);
  TaskQueue* q = nullptr;
  CHECK(create(object, DispatchMode::Manual, DispatchMode::Manual, &q) == S_OK && q);
  queue_close(q);
  const GUID store = guid("0dd112ac-7c24-448c-b92b-3960fb5bd30c");  // catalogued, nothing implemented yet
  const GUID store_iid = guid("b09d803c-2414-4a05-82c6-66dfdc9e9a44");
  CHECK(query_api(&store, &store_iid, &object) == E_NOINTERFACE && object == nullptr);
  const GUID unknown = guid("00000000-0000-0000-0000-000000000001");
  CHECK(query_api(&unknown, &unknown, &object) == E_NOINTERFACE);
}

TEST_CASE(task_queue_manual_immediate_and_delayed) {
  TaskQueue* q = nullptr;
  CHECK(queue_create(DispatchMode::Manual, DispatchMode::Immediate, &q) == S_OK);
  Log log;
  Call a{&log, 1}, b{&log, 2}, c{&log, 3};
  CHECK(queue_submit(q, PortId::Work, 0, &a, &record) == S_OK);
  CHECK(queue_submit(q, PortId::Work, 0, &b, &record) == S_OK);
  CHECK(log.order.empty());  // Manual: nothing runs until dispatched
  CHECK(queue_submit(q, PortId::Completion, 0, &c, &record) == S_OK);
  CHECK(log.order.size() == 1 && log.order[0] == 3);  // Immediate: on the submitting thread
  CHECK(queue_dispatch(q, PortId::Work, 0) && queue_dispatch(q, PortId::Work, 0));
  CHECK(!queue_dispatch(q, PortId::Work, 0));
  CHECK(log.order.size() == 3 && log.order[1] == 1 && log.order[2] == 2);
  Call d{&log, 4};
  CHECK(queue_submit(q, PortId::Work, 30, &d, &record) == S_OK);
  CHECK(!queue_dispatch(q, PortId::Work, 0));
  CHECK(queue_dispatch(q, PortId::Work, 2000) && log.order.back() == 4);
  queue_close(q);
}

TEST_CASE(task_queue_thread_pools) {
  HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  for (DispatchMode mode : {DispatchMode::ThreadPool, DispatchMode::SerializedThreadPool}) {
    g_count = 0;
    g_max_concurrent = 0;
    ResetEvent(done);
    TaskQueue* q = nullptr;
    CHECK(queue_create(mode, mode, &q) == S_OK);
    for (int i = 0; i < 20; ++i) CHECK(queue_submit(q, PortId::Work, 0, done, &count) == S_OK);
    CHECK(WaitForSingleObject(done, 10000) == WAIT_OBJECT_0);
    if (mode == DispatchMode::SerializedThreadPool) CHECK(g_max_concurrent == 1);
    queue_close(q);
  }
  // The process queue stands in for a null queue.
  g_count = 0;
  ResetEvent(done);
  for (int i = 0; i < 20; ++i) CHECK(queue_submit(nullptr, PortId::Work, 0, done, &count) == S_OK);
  CHECK(WaitForSingleObject(done, 10000) == WAIT_OBJECT_0);
  TaskQueue* process = nullptr;
  CHECK(process_queue_get(&process) && process);
  queue_close(process);
  CloseHandle(done);
}

TEST_CASE(task_queue_terminate_monitor_composite_waiter) {
  TaskQueue* q = nullptr;
  CHECK(queue_create(DispatchMode::Manual, DispatchMode::Manual, &q) == S_OK);
  uint64_t token = 0;
  g_monitored = 0;
  CHECK(queue_register_monitor(q, nullptr, &monitor, &token) == S_OK);
  Log log;
  Call a{&log, 1}, b{&log, 2};
  CHECK(queue_submit(q, PortId::Work, 0, &a, &record) == S_OK);
  CHECK(queue_submit(q, PortId::Work, 5000, &b, &record) == S_OK);  // delayed: cancelled too
  CHECK(g_monitored == 1);
  queue_unregister_monitor(q, token);

  // A composite queue over the first's ports: submitted through one, dispatched through either.
  TaskQueuePort* work = nullptr;
  TaskQueuePort* completion = nullptr;
  CHECK(queue_get_port(q, PortId::Work, &work) == S_OK && queue_get_port(q, PortId::Completion, &completion) == S_OK);
  TaskQueue* composite = nullptr;
  CHECK(queue_create_composite(work, completion, &composite) == S_OK);
  Call c{&log, 3};
  CHECK(queue_submit(composite, PortId::Completion, 0, &c, &record) == S_OK);
  CHECK(queue_dispatch(q, PortId::Completion, 0) && log.order.size() == 1 && log.order[0] == 3);

  HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  Call w{&log, 4};
  CHECK(queue_register_waiter(composite, PortId::Completion, event, &w, &record, &token) == S_OK);
  SetEvent(event);
  CHECK(queue_dispatch(q, PortId::Completion, 5000) && log.order.back() == 4);
  queue_unregister_waiter(composite, token);
  CloseHandle(event);

  // Termination cancels what is pending through that queue, then reports.
  bool ended = false;
  CHECK(queue_terminate(q, true, &ended, &terminated) == S_OK);
  CHECK(ended && log.canceled == 2 && log.order.size() == 4);
  CHECK(queue_submit(q, PortId::Work, 0, &a, &record) == E_ABORT);
  queue_close(composite);
  queue_close(q);
}

TEST_CASE(async_provider_protocol) {
  TaskQueue* q = nullptr;
  CHECK(queue_create(DispatchMode::Manual, DispatchMode::Manual, &q) == S_OK);
  AsyncBlock block{};
  block.queue = q;
  block.callback = &completed;
  g_completions = 0;
  static int identity;
  CHECK(async_begin(&block, nullptr, &identity, "test", &four_bytes) == S_OK);
  CHECK(async_get_status(&block, false) == kPending);
  CHECK(queue_dispatch(q, PortId::Work, 0));  // DoWork
  CHECK(g_completions == 0);                   // the routine goes through the completion port
  CHECK(queue_dispatch(q, PortId::Completion, 0) && g_completions == 1);
  CHECK(async_get_status(&block, true) == S_OK);
  size_t size = 0;
  CHECK(async_get_result_size(&block, &size) == S_OK && size == 4);
  char small[2];
  CHECK(async_get_result(&block, &identity, sizeof small, small, nullptr) == kNotSufficientBuffer);
  char result[4] = {};
  size_t used = 0;
  CHECK(async_get_result(&block, &identity, sizeof result, result, &used) == S_OK && used == 4);
  CHECK(std::memcmp(result, "done", 4) == 0);
  CHECK(async_get_status(&block, false) == S_OK);  // the block keeps its status
  queue_close(q);
}

TEST_CASE(async_begin_failure_cancel_and_run) {
  AsyncBlock a{};
  CHECK(async_begin(&a, nullptr, nullptr, nullptr, &fails_to_begin) == S_OK);  // the call fails, not Begin
  CHECK(async_get_status(&a, true) == E_FAIL);

  AsyncBlock b{};
  CHECK(async_begin(&b, nullptr, nullptr, nullptr, &does_nothing) == S_OK);
  async_cancel(&b);  // a provider that ignores Cancel goes on
  CHECK(async_get_status(&b, false) == kPending);
  async_complete(&b, kPending, 0);  // not a completion
  CHECK(async_get_status(&b, false) == kPending);
  async_complete(&b, S_OK, 0);
  CHECK(async_get_status(&b, true) == S_OK);

  AsyncBlock c{};
  CHECK(async_begin(&c, nullptr, nullptr, nullptr, &aborts_on_cancel) == S_OK);
  async_cancel(&c);
  CHECK(async_get_status(&c, true) == E_ABORT);

  AsyncBlock d{};
  CHECK(async_run(&d, &work_returns_7) == S_OK);
  CHECK(async_get_status(&d, true) == 7);
  CHECK(thread_set_time_sensitive(true) == S_OK && thread_is_time_sensitive());
  thread_set_time_sensitive(false);
}

// XGameSave (game_save.cpp): a container's blobs written, read back, changed all at once, and
// found again by a new provider; in a folder of its own under the temp directory.
TEST_CASE(game_save_round_trip) {
  wchar_t temp[MAX_PATH] = {};
  GetTempPathW(MAX_PATH, temp);
  const std::filesystem::path root = std::filesystem::path(temp) / (L"am_saves_test_" + std::to_wstring(GetCurrentProcessId()));
  std::error_code ec;
  std::filesystem::remove_all(root, ec);
  am::rt::files::configure({root / L"title", root / L"userdata" / L"persistent", root / L"userdata" / L"temp"});
  const GUID cls = guid("704c3f58-e629-4cc2-b197-30511b996fe2"), iid = guid("1bfff3af-f14a-40a3-8e35-9ada906593f9");
  void* object = nullptr;
  CHECK(query_api(&cls, &iid, &object) == S_OK && object);
  void** vt = *static_cast<void***>(object);
  struct Info {
    const char* name;
    const char* display;
    uint32_t blobs;
    uint64_t size;
    int64_t time;
    bool sync;
  };
  struct BlobInfo {
    const char* name;
    uint32_t size;
  };
  struct Blob {
    BlobInfo info;
    uint8_t* data;
  };
  using InfoCallback = bool (*)(const Info*, void*);
  using Init = HRESULT(WINAPI*)(void*, void*, const char*, bool, void**);
  using Close = void(WINAPI*)(void*, void*);
  using Quota = HRESULT(WINAPI*)(void*, void*, int64_t*);
  using Delete = HRESULT(WINAPI*)(void*, void*, const char*);
  using GetInfo = HRESULT(WINAPI*)(void*, void*, const char*, void*, InfoCallback);
  using Enumerate = HRESULT(WINAPI*)(void*, void*, void*, InfoCallback);
  using Create = HRESULT(WINAPI*)(void*, void*, const char*, void**);
  using Read = HRESULT(WINAPI*)(void*, void*, const char* const*, uint32_t*, size_t, Blob*);
  using CreateUpdate = HRESULT(WINAPI*)(void*, void*, const char*, void**);
  using Write = HRESULT(WINAPI*)(void*, void*, const char*, const uint8_t*, size_t);
  using DeleteBlob = HRESULT(WINAPI*)(void*, void*, const char*);
  using Submit = HRESULT(WINAPI*)(void*, void*);
  using SubmitAsync = HRESULT(WINAPI*)(void*, void*, AsyncBlock*);
  using SubmitResult = HRESULT(WINAPI*)(void*, AsyncBlock*);
  const auto init = reinterpret_cast<Init>(vt[3]);
  const auto close_provider = reinterpret_cast<Close>(vt[6]);
  const auto quota = reinterpret_cast<Quota>(vt[7]);
  const auto remove = reinterpret_cast<Delete>(vt[10]);
  const auto info = reinterpret_cast<GetInfo>(vt[13]);
  const auto enumerate = reinterpret_cast<Enumerate>(vt[14]);
  const auto create = reinterpret_cast<Create>(vt[16]);
  const auto close_container = reinterpret_cast<Close>(vt[17]);
  const auto read = reinterpret_cast<Read>(vt[20]);
  const auto create_update = reinterpret_cast<CreateUpdate>(vt[23]);
  const auto close_update = reinterpret_cast<Close>(vt[24]);
  const auto write = reinterpret_cast<Write>(vt[25]);
  const auto delete_blob = reinterpret_cast<DeleteBlob>(vt[26]);
  const auto submit = reinterpret_cast<Submit>(vt[27]);
  const auto submit_async = reinterpret_cast<SubmitAsync>(vt[28]);
  const auto submit_result = reinterpret_cast<SubmitResult>(vt[29]);

  void* provider = nullptr;
  CHECK(init(object, nullptr, "00000000-0000-0000-0000-00006f3a1c2b", false, &provider) == S_OK && provider);
  int64_t left = 0;
  CHECK(quota(object, provider, &left) == S_OK && left == (int64_t{256} << 20));
  void* container = nullptr;
  CHECK(create(object, provider, "Saves/Slot_1.dat", &container) == S_OK && container);
  int seen = 0;
  const InfoCallback count = [](const Info*, void* n) {
    ++*static_cast<int*>(n);
    return true;
  };
  CHECK(info(object, provider, "Saves/Slot_1.dat", &seen, count) == S_OK && seen == 0);  // no update yet: none

  void* update = nullptr;
  const uint8_t a[] = {1, 2, 3}, b[] = {9, 8, 7, 6, 5};
  CHECK(create_update(object, container, "Slot one", &update) == S_OK && update);
  CHECK(write(object, update, "state", a, sizeof a) == S_OK);
  CHECK(write(object, update, "player", b, sizeof b) == S_OK);
  CHECK(write(object, update, "state", b, sizeof b) == E_INVALIDARG);  // one change a blob
  CHECK(submit(object, update) == S_OK);
  close_update(object, update);

  struct Seen {
    std::string name, display;
    uint32_t blobs = 0;
    uint64_t size = 0;
  } got;
  const InfoCallback keep = [](const Info* i, void* out) {
    auto* s = static_cast<Seen*>(out);
    s->name = i->name, s->display = i->display, s->blobs = i->blobs, s->size = i->size;
    return true;
  };
  CHECK(info(object, provider, "Saves/Slot_1.dat", &got, keep) == S_OK);
  CHECK(got.name == "Saves/Slot_1.dat" && got.display == "Slot one" && got.blobs == 2 && got.size == 8);

  // Read: the XGameSaveBlob array, then each blob's bytes and name, in the caller's buffer.
  const char* names[] = {"player", "state"};
  uint32_t n = 2;
  const size_t need = 2 * sizeof(Blob) + sizeof b + 7 + sizeof a + 6;
  std::vector<uint8_t> buffer(need);
  CHECK(read(object, container, names, &n, need - 1, reinterpret_cast<Blob*>(buffer.data())) == static_cast<HRESULT>(0x80830007));
  n = 2;
  CHECK(read(object, container, names, &n, need, reinterpret_cast<Blob*>(buffer.data())) == S_OK && n == 2);
  const Blob* blobs = reinterpret_cast<const Blob*>(buffer.data());
  CHECK(std::string(blobs[0].info.name) == "player" && blobs[0].info.size == sizeof b && std::memcmp(blobs[0].data, b, sizeof b) == 0);
  CHECK(std::string(blobs[1].info.name) == "state" && blobs[1].info.size == sizeof a && std::memcmp(blobs[1].data, a, sizeof a) == 0);
  const char* missing[] = {"nothing"};
  n = 1;
  CHECK(read(object, container, missing, &n, need, reinterpret_cast<Blob*>(buffer.data())) == static_cast<HRESULT>(0x80830008));

  // An update on a queue: one blob deleted, one changed; the rest kept.
  TaskQueue* q = nullptr;
  CHECK(queue_create(DispatchMode::Manual, DispatchMode::Manual, &q) == S_OK);
  CHECK(create_update(object, container, nullptr, &update) == S_OK);
  CHECK(delete_blob(object, update, "player") == S_OK);
  CHECK(write(object, update, "state", b, sizeof b) == S_OK);
  AsyncBlock block{};
  block.queue = q;
  CHECK(submit_async(object, update, &block) == S_OK);
  close_update(object, update);  // the submission keeps its own copy
  CHECK(queue_dispatch(q, PortId::Work, 0));
  queue_dispatch(q, PortId::Completion, 0);
  CHECK(async_get_status(&block, true) == S_OK && submit_result(object, &block) == S_OK);
  queue_close(q);
  close_container(object, container);
  close_provider(object, provider);

  // A new provider (the next run) finds it.
  CHECK(init(object, nullptr, "00000000-0000-0000-0000-00006f3a1c2b", false, &provider) == S_OK);
  got = Seen{};
  int containers = 0;
  CHECK(enumerate(object, provider, &containers, count) == S_OK && containers == 1);
  CHECK(info(object, provider, "Saves/Slot_1.dat", &got, keep) == S_OK && got.blobs == 1 && got.size == sizeof b &&
        got.display == "Slot one");
  CHECK(quota(object, provider, &left) == S_OK && left < (int64_t{256} << 20));
  CHECK(remove(object, provider, "Saves/Slot_1.dat") == S_OK);
  containers = 0;
  CHECK(enumerate(object, provider, &containers, count) == S_OK && containers == 0);
  close_provider(object, provider);
  std::filesystem::remove_all(root, ec);
}

// The constant ring's entries (constant_ring.h): a fake entry of the title's shape, whose alloc
// gives back the alignment it was asked for, answers 256 for 16 once patched and keeps 512.
TEST_CASE(constant_ring_alignment_raised) {
  auto* code = static_cast<uint8_t*>(VirtualAlloc(nullptr, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
  CHECK(code != nullptr);
  if (!code) return;
  // push rsi ; sub rsp, 20h ; call +0x20 ; mov rcx, rax ; mov rsi, rax ; call +0x40 ; mov rax, rsi ;
  // add rsp, 20h ; pop rsi ; ret
  const uint8_t entry[30] = {0x56, 0x48, 0x83, 0xEC, 0x20, 0xE8, 0x16, 0, 0, 0, 0x48, 0x89, 0xC1, 0x48, 0x89,
                             0xC6, 0xE8, 0x2B, 0, 0, 0, 0x48, 0x89, 0xF0, 0x48, 0x83, 0xC4, 0x20, 0x5E, 0xC3};
  std::memcpy(code, entry, sizeof entry);
  const uint8_t alloc[] = {0x44, 0x89, 0xC0, 0xC3};  // mov eax, r8d ; ret
  std::memcpy(code + 0x20, alloc, sizeof alloc);
  code[0x40] = 0xC3;  // the count: ret
  FlushInstructionCache(GetCurrentProcess(), code, 4096);
  using Entry = uint64_t (*)(void* context, uint32_t bytes, uint32_t align);
  const Entry call = reinterpret_cast<Entry>(code);
  CHECK(call(nullptr, 96, 16) == 16);
  uint8_t* const entries[1] = {code};
  CHECK(am::rt::raise_ring_alignment(entries, 1));
  CHECK(call(nullptr, 96, 16) == 256);
  CHECK(call(nullptr, 96, 512) == 512);
  CHECK(!am::rt::raise_ring_alignment(entries, 1));  // patched already: no longer the title's shape
  VirtualFree(code, 0, MEM_RELEASE);
}
