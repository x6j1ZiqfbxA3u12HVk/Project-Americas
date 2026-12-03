// XGameSave: the game's saves (GDKX "XGameSave API overview" and the XGameSave reference). An
// offline console keeps them on the host, under userdata\saves (beside S:\ and T:\): a folder per
// service configuration (the provider), a file per container. A container exists once an update
// to it is submitted.
//
// An update is all or nothing, as the console's is: the container's new contents (its unchanged
// blobs, the written ones, without the deleted ones) go into a file of their own, flushed, which
// then replaces the old file in one rename. A crash leaves the old save or the new one.
//
// A container file: "AMGS", version 1, the container's exact name, its display name, then each
// blob's name and bytes (lengths as 32-bit values). Its file name is the container's name made
// safe for the host (shortened) plus a hash of the exact name, so names the host would fold
// together (case, characters it refuses) stay apart; the exact name is read from the file.
//
// Limits are the console's documented ones: 16 MB written per update (E_GS_UPDATE_TOO_BIG), a
// quota of 256 MB per user and title (E_GS_QUOTA_EXCEEDED). There is no cloud copy, so nothing
// ever needs a sync.

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "core/text.h"
#include "runtime/gdk/runtime.h"
#include "runtime/gdk/task_queue.h"
#include "runtime/hle/registry.h"
#include "runtime/log.h"

namespace am::rt::gdk {
namespace {

using Self = void*;
namespace fs = std::filesystem;

constexpr HRESULT kInvalidContainerName = static_cast<HRESULT>(0x80830001);
constexpr HRESULT kNoAccess = static_cast<HRESULT>(0x80830002);
constexpr HRESULT kOutOfLocalStorage = static_cast<HRESULT>(0x80830003);
constexpr HRESULT kUpdateTooBig = static_cast<HRESULT>(0x80830005);
constexpr HRESULT kQuotaExceeded = static_cast<HRESULT>(0x80830006);
constexpr HRESULT kBufferTooSmall = static_cast<HRESULT>(0x80830007);
constexpr HRESULT kBlobNotFound = static_cast<HRESULT>(0x80830008);

constexpr uint64_t kQuota = uint64_t{256} << 20;  // per user and title (the overview's "Quotas")
constexpr uint64_t kMaxUpdate = uint64_t{16} << 20;  // GS_MAX_BLOB_SIZE: what one update may write
constexpr uint32_t kFileMagic = 0x53474D41;  // "AMGS"
constexpr uint32_t kFileVersion = 1;

// The public structures (XGameSaveContainerInfo, XGameSaveBlobInfo, XGameSaveBlob).
struct ContainerInfo {
  const char* name;
  const char* display_name;
  uint32_t blob_count;
  uint64_t total_size;
  int64_t last_modified;  // time_t
  bool needs_sync;
};
static_assert(sizeof(ContainerInfo) == 48);
struct BlobInfo {
  const char* name;
  uint32_t size;
};
static_assert(sizeof(BlobInfo) == 16);
struct Blob {
  BlobInfo info;
  uint8_t* data;
};
static_assert(sizeof(Blob) == 24);
using ContainerCallback = bool (*)(const ContainerInfo* info, void* context);
using BlobCallback = bool (*)(const BlobInfo* info, void* context);

// Every save operation, so none sees another's half-written container.
std::mutex g_lock;

// ---- containers on the host ----

struct Contents {
  std::string name, display;
  std::vector<std::pair<std::string, std::vector<uint8_t>>> blobs;  // in name order
};

uint64_t fnv64(const std::string& s) {
  uint64_t h = 0xcbf29ce484222325ull;
  for (const unsigned char c : s) h = (h ^ c) * 0x100000001b3ull;
  return h;
}

fs::path container_file(const fs::path& dir, const std::string& name) {
  std::string safe;
  for (const char c : name) {
    const bool plain = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
    safe += plain ? c : '_';
    if (safe.size() >= 80) break;
  }
  char hash[24];
  std::snprintf(hash, sizeof hash, "~%016llx.save", static_cast<unsigned long long>(fnv64(name)));
  return dir / widen(safe + hash);
}

// Container names as the reference pages give them: not empty, 256 characters at most. (Their
// character rules are the console's to enforce on its own titles; a name it accepts is kept.)
bool valid_name(const char* name) { return name && *name && std::strlen(name) <= 256; }

bool read_all(const fs::path& path, std::vector<uint8_t>& out) {
  HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (f == INVALID_HANDLE_VALUE) return false;
  LARGE_INTEGER size{};
  bool ok = GetFileSizeEx(f, &size) && size.QuadPart <= static_cast<LONGLONG>(4 * kQuota);
  if (ok) {
    out.resize(static_cast<size_t>(size.QuadPart));
    DWORD got = 0;
    ok = out.empty() || (ReadFile(f, out.data(), static_cast<DWORD>(out.size()), &got, nullptr) && got == out.size());
  }
  CloseHandle(f);
  return ok;
}

// A container file's contents; false when it is not one (or is damaged).
bool parse(const std::vector<uint8_t>& bytes, Contents& c) {
  size_t at = 0;
  const auto u32 = [&](uint32_t& v) {
    if (bytes.size() - at < 4) return false;
    std::memcpy(&v, bytes.data() + at, 4);
    at += 4;
    return true;
  };
  const auto text = [&](std::string& s) {
    uint32_t n = 0;
    if (!u32(n) || bytes.size() - at < n) return false;
    s.assign(reinterpret_cast<const char*>(bytes.data() + at), n);
    at += n;
    return true;
  };
  uint32_t magic = 0, version = 0, count = 0;
  if (!u32(magic) || magic != kFileMagic || !u32(version) || version != kFileVersion) return false;
  if (!text(c.name) || !text(c.display) || !u32(count)) return false;
  c.blobs.clear();
  for (uint32_t k = 0; k < count; ++k) {
    std::string name;
    uint32_t size = 0;
    if (!text(name) || !u32(size) || bytes.size() - at < size) return false;
    c.blobs.emplace_back(std::move(name), std::vector<uint8_t>(bytes.begin() + static_cast<std::ptrdiff_t>(at),
                                                               bytes.begin() + static_cast<std::ptrdiff_t>(at + size)));
    at += size;
  }
  return at == bytes.size();
}

std::vector<uint8_t> serialize(const Contents& c) {
  std::vector<uint8_t> out;
  const auto u32 = [&](uint32_t v) {
    const auto* p = reinterpret_cast<const uint8_t*>(&v);
    out.insert(out.end(), p, p + 4);
  };
  const auto text = [&](const std::string& s) {
    u32(static_cast<uint32_t>(s.size()));
    out.insert(out.end(), s.begin(), s.end());
  };
  u32(kFileMagic);
  u32(kFileVersion);
  text(c.name);
  text(c.display);
  u32(static_cast<uint32_t>(c.blobs.size()));
  for (const auto& [name, data] : c.blobs) {
    text(name);
    u32(static_cast<uint32_t>(data.size()));
    out.insert(out.end(), data.begin(), data.end());
  }
  return out;
}

// A file's last write as a time_t.
int64_t modified_of(const fs::path& file) {
  std::error_code ec;
  const auto t = fs::last_write_time(file, ec);
  if (ec) return 0;
  return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::clock_cast<std::chrono::system_clock>(t).time_since_epoch()).count();
}

// The container `name` in `dir`: false when it does not exist (no update was ever submitted).
bool load(const fs::path& dir, const std::string& name, Contents& c, int64_t* modified = nullptr) {
  const fs::path file = container_file(dir, name);
  std::vector<uint8_t> bytes;
  if (!read_all(file, bytes) || !parse(bytes, c) || c.name != name) return false;
  if (modified) *modified = modified_of(file);
  return true;
}

// Writes the whole container to a file of its own, flushed, then puts it in place in one rename.
HRESULT store(const fs::path& dir, const Contents& c) {
  std::error_code ec;
  fs::create_directories(dir, ec);
  const fs::path file = container_file(dir, c.name);
  fs::path fresh = file;
  fresh += L".new";
  const std::vector<uint8_t> bytes = serialize(c);
  HANDLE f = CreateFileW(fresh.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, nullptr);
  if (f == INVALID_HANDLE_VALUE) return kNoAccess;
  DWORD wrote = 0;
  const bool ok = WriteFile(f, bytes.data(), static_cast<DWORD>(bytes.size()), &wrote, nullptr) && wrote == bytes.size() &&
                  FlushFileBuffers(f);
  const DWORD error = ok ? 0 : GetLastError();
  CloseHandle(f);
  if (!ok || !MoveFileExW(fresh.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
    DeleteFileW(fresh.c_str());
    const DWORD why = ok ? GetLastError() : error;
    logf("saves: container %s not written (error %lu)", c.name.c_str(), static_cast<unsigned long>(why));
    return why == ERROR_DISK_FULL || why == ERROR_HANDLE_DISK_FULL ? kOutOfLocalStorage : kNoAccess;
  }
  return S_OK;
}

// Every container in `dir`, with its file's time.
std::vector<std::pair<Contents, int64_t>> all_containers(const fs::path& dir) {
  std::vector<std::pair<Contents, int64_t>> out;
  std::error_code ec;
  for (const auto& e : fs::directory_iterator(dir, ec)) {
    if (e.path().extension() != L".save") continue;
    std::vector<uint8_t> bytes;
    Contents c;
    if (!read_all(e.path(), bytes) || !parse(bytes, c) || container_file(dir, c.name) != e.path()) continue;
    out.emplace_back(std::move(c), modified_of(e.path()));
  }
  std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) { return a.first.name < b.first.name; });
  return out;
}

uint64_t used_bytes(const fs::path& dir) {
  uint64_t used = 0;
  std::error_code ec;
  for (const auto& e : fs::directory_iterator(dir, ec)) {
    if (e.path().extension() == L".save") used += e.file_size(ec);
  }
  return used;
}

uint64_t blob_bytes(const Contents& c) {
  uint64_t n = 0;
  for (const auto& b : c.blobs) n += b.second.size();
  return n;
}

// ---- handles ----

constexpr uint32_t kProviderMagic = 0x56505341, kContainerMagic = 0x4e435341, kUpdateMagic = 0x50555341;
struct Provider {
  uint32_t magic = kProviderMagic;
  fs::path dir;
};
struct Container {
  uint32_t magic = kContainerMagic;
  fs::path dir;
  std::string name;
};
struct Update {
  uint32_t magic = kUpdateMagic;
  fs::path dir;
  std::string name, display;
  std::map<std::string, std::vector<uint8_t>> writes;
  std::vector<std::string> deletes;
  uint64_t bytes = 0;
};
template <class T>
bool is(const T* p, uint32_t magic) {
  return p && p->magic == magic;
}

// The provider's folder: userdata\saves\<service configuration>.
fs::path provider_dir(const char* configuration) {
  std::string id = configuration && *configuration ? configuration : "default";
  for (char& c : id) {
    if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_')) c = '_';
  }
  return fs::path(files::saves_folder()) / widen(id);
}

HRESULT make_provider(const char* configuration, Provider** out) {
  if (!out) return E_POINTER;
  if (files::saves_folder().empty()) return kNoAccess;
  auto* p = new Provider;
  p->dir = provider_dir(configuration);
  std::error_code ec;
  fs::create_directories(p->dir, ec);
  if (ec) {
    delete p;
    return kNoAccess;
  }
  static std::atomic<int> told{0};
  if (told.fetch_add(1, std::memory_order_relaxed) < 4) {
    std::lock_guard g(g_lock);
    logf("saves: provider for configuration %s: %s (%zu containers)", configuration ? configuration : "(none)",
         narrow(p->dir.wstring()).c_str(), all_containers(p->dir).size());
  }
  *out = p;
  return S_OK;
}

void report(const Contents& c, int64_t modified, void* context, ContainerCallback callback, bool* go_on) {
  ContainerInfo info{};
  info.name = c.name.c_str();
  info.display_name = c.display.c_str();
  info.blob_count = static_cast<uint32_t>(c.blobs.size());
  info.total_size = blob_bytes(c);
  info.last_modified = modified;
  info.needs_sync = false;
  *go_on = callback(&info, context);
}

HRESULT enumerate(const Provider* p, const char* prefix, void* context, ContainerCallback callback) {
  if (!is(p, kProviderMagic) || !callback) return E_INVALIDARG;
  std::vector<std::pair<Contents, int64_t>> list;
  {
    std::lock_guard g(g_lock);
    list = all_containers(p->dir);
  }
  const size_t n = prefix ? std::strlen(prefix) : 0;
  bool go_on = true;
  for (const auto& [c, modified] : list) {
    if (n && c.name.compare(0, n, prefix) != 0) continue;
    report(c, modified, context, callback, &go_on);
    if (!go_on) break;
  }
  return S_OK;
}

HRESULT delete_container(const Provider* p, const char* name) {
  if (!is(p, kProviderMagic)) return E_INVALIDARG;
  if (!valid_name(name)) return kInvalidContainerName;
  std::lock_guard g(g_lock);
  const fs::path file = container_file(p->dir, name);
  if (!DeleteFileW(file.c_str()) && GetLastError() != ERROR_FILE_NOT_FOUND) return kNoAccess;
  logf("saves: container %s deleted", name);
  return S_OK;
}

int64_t remaining(const Provider* p) {
  std::lock_guard g(g_lock);
  const uint64_t used = used_bytes(p->dir);
  return static_cast<int64_t>(used >= kQuota ? 0 : kQuota - used);
}

HRESULT submit(const Update& u) {
  std::lock_guard g(g_lock);
  Contents c;
  if (!load(u.dir, u.name, c)) {
    c = Contents{};
    c.name = u.name;
  }
  if (!u.display.empty()) c.display = u.display;
  for (const std::string& name : u.deletes) {
    std::erase_if(c.blobs, [&](const auto& b) { return b.first == name; });
  }
  for (const auto& [name, data] : u.writes) {
    auto it = std::find_if(c.blobs.begin(), c.blobs.end(), [&](const auto& b) { return b.first == name; });
    if (it != c.blobs.end()) {
      it->second = data;
    } else {
      c.blobs.emplace_back(name, data);
    }
  }
  std::sort(c.blobs.begin(), c.blobs.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
  const std::vector<uint8_t> bytes = serialize(c);
  std::error_code ec;
  const uint64_t before = fs::file_size(container_file(u.dir, u.name), ec);
  const uint64_t used = used_bytes(u.dir) - (ec ? 0 : before);
  if (used + bytes.size() > kQuota) return kQuotaExceeded;
  const HRESULT hr = store(u.dir, c);
  static std::atomic<int> told{0};
  if (SUCCEEDED(hr) && told.fetch_add(1, std::memory_order_relaxed) < 64) {
    logf("saves: container %s (%s) saved: %zu blobs, %s (%zu written, %zu deleted)", c.name.c_str(), c.display.c_str(),
         c.blobs.size(), format_bytes(blob_bytes(c)).c_str(), u.writes.size(), u.deletes.size());
  }
  return hr;
}

// Blobs `names` (all of them when null) of the container, laid out in `buffer` as the console
// does: the XGameSaveBlob array, then each blob's name and bytes. `size` 0: only the size needed.
HRESULT read_blobs(const Container* c, const char* const* names, uint32_t count, size_t size, void* buffer, size_t* needed,
                   uint32_t* read) {
  if (!is(c, kContainerMagic)) return E_INVALIDARG;
  Contents contents;
  {
    std::lock_guard g(g_lock);
    if (!load(c->dir, c->name, contents)) contents = Contents{};
  }
  std::vector<const std::pair<std::string, std::vector<uint8_t>>*> chosen;
  if (!names) {
    for (const auto& b : contents.blobs) chosen.push_back(&b);
  } else {
    for (uint32_t k = 0; k < count; ++k) {
      if (!names[k]) return E_INVALIDARG;
      auto it = std::find_if(contents.blobs.begin(), contents.blobs.end(), [&](const auto& b) { return b.first == names[k]; });
      if (it == contents.blobs.end()) return kBlobNotFound;
      chosen.push_back(&*it);
    }
  }
  size_t total = chosen.size() * sizeof(Blob);
  for (const auto* b : chosen) total += b->first.size() + 1 + b->second.size();
  if (needed) *needed = total;
  if (!buffer) return S_OK;
  if (size < total) return kBufferTooSmall;
  auto* blobs = static_cast<Blob*>(buffer);
  auto* at = static_cast<uint8_t*>(buffer) + chosen.size() * sizeof(Blob);
  for (size_t k = 0; k < chosen.size(); ++k) {
    const auto& [name, data] = *chosen[k];
    blobs[k].data = at;
    if (!data.empty()) std::memcpy(at, data.data(), data.size());
    at += data.size();
    blobs[k].info.name = reinterpret_cast<const char*>(at);
    std::memcpy(at, name.c_str(), name.size() + 1);
    at += name.size() + 1;
    blobs[k].info.size = static_cast<uint32_t>(data.size());
  }
  if (read) *read = static_cast<uint32_t>(chosen.size());
  return S_OK;
}

// ---- the methods (the object first, then the public function's arguments) ----

HRESULT WINAPI initialize(Self, void* /*user*/, const char* configuration, bool /*sync_on_demand*/, Provider** out) {
  return make_provider(configuration, out);
}

int g_init_identity;
HRESULT CALLBACK init_provider(AsyncOp op, const AsyncProviderData* data) {
  auto* p = static_cast<Provider*>(data->context);
  switch (op) {
    case AsyncOp::Begin:
      async_complete(data->async, p ? S_OK : kNoAccess, sizeof(Provider*));
      return S_OK;
    case AsyncOp::GetResult:
      *static_cast<Provider**>(data->buffer) = p;
      return S_OK;
    default:
      return S_OK;
  }
}
HRESULT WINAPI initialize_async(Self, void* /*user*/, const char* configuration, bool /*sync_on_demand*/, AsyncBlock* block) {
  Provider* p = nullptr;
  make_provider(configuration, &p);
  return async_begin(block, p, &g_init_identity, "XGameSaveInitializeProviderAsync", &init_provider);
}
HRESULT WINAPI initialize_result(Self, AsyncBlock* block, Provider** out) {
  if (!out) return E_POINTER;
  return async_get_result(block, &g_init_identity, sizeof(Provider*), out, nullptr);
}
void WINAPI close_provider(Self, Provider* p) {
  if (is(p, kProviderMagic)) {
    p->magic = 0;
    delete p;
  }
}

HRESULT WINAPI quota(Self, const Provider* p, int64_t* out) {
  if (!is(p, kProviderMagic) || !out) return E_INVALIDARG;
  *out = remaining(p);
  return S_OK;
}
int g_quota_identity;
HRESULT CALLBACK quota_provider(AsyncOp op, const AsyncProviderData* data) {
  const auto* p = static_cast<const Provider*>(data->context);
  switch (op) {
    case AsyncOp::Begin:
      return async_schedule(data->async, 0);
    case AsyncOp::DoWork:
      async_complete(data->async, S_OK, sizeof(int64_t));
      return S_OK;
    case AsyncOp::GetResult:
      *static_cast<int64_t*>(data->buffer) = remaining(p);
      return S_OK;
    default:
      return S_OK;
  }
}
HRESULT WINAPI quota_async(Self, const Provider* p, AsyncBlock* block) {
  if (!is(p, kProviderMagic)) return E_INVALIDARG;
  return async_begin(block, const_cast<Provider*>(p), &g_quota_identity, "XGameSaveGetRemainingQuotaAsync", &quota_provider);
}
HRESULT WINAPI quota_result(Self, AsyncBlock* block, int64_t* out) {
  if (!out) return E_POINTER;
  return async_get_result(block, &g_quota_identity, sizeof(int64_t), out, nullptr);
}

HRESULT WINAPI delete_sync(Self, const Provider* p, const char* name) { return delete_container(p, name); }
struct DeleteWork {
  const Provider* provider;
  std::string name;
};
int g_delete_identity;
HRESULT CALLBACK delete_provider(AsyncOp op, const AsyncProviderData* data) {
  auto* w = static_cast<DeleteWork*>(data->context);
  switch (op) {
    case AsyncOp::Begin:
      return async_schedule(data->async, 0);
    case AsyncOp::DoWork:
      async_complete(data->async, delete_container(w->provider, w->name.c_str()), 0);
      return S_OK;
    case AsyncOp::Cleanup:
      delete w;
      return S_OK;
    default:
      return S_OK;
  }
}
HRESULT WINAPI delete_async(Self, const Provider* p, const char* name, AsyncBlock* block) {
  if (!is(p, kProviderMagic)) return E_INVALIDARG;
  if (!valid_name(name)) return kInvalidContainerName;
  return async_begin(block, new DeleteWork{p, name}, &g_delete_identity, "XGameSaveDeleteContainerAsync", &delete_provider);
}
HRESULT WINAPI delete_result(Self, AsyncBlock* block) { return async_get_result(block, &g_delete_identity, 0, nullptr, nullptr); }

HRESULT WINAPI container_info(Self, const Provider* p, const char* name, void* context, ContainerCallback callback) {
  if (!is(p, kProviderMagic) || !callback) return E_INVALIDARG;
  if (!valid_name(name)) return kInvalidContainerName;
  Contents c;
  int64_t modified = 0;
  bool found = false;
  {
    std::lock_guard g(g_lock);
    found = load(p->dir, name, c, &modified);
  }
  bool go_on = true;
  if (found) report(c, modified, context, callback, &go_on);  // none: no call (S_OK, as the console)
  return S_OK;
}
HRESULT WINAPI enumerate_containers(Self, const Provider* p, void* context, ContainerCallback callback) {
  return enumerate(p, nullptr, context, callback);
}
HRESULT WINAPI enumerate_containers_by_name(Self, const Provider* p, const char* prefix, void* context, ContainerCallback callback) {
  return enumerate(p, prefix, context, callback);
}

HRESULT WINAPI create_container(Self, const Provider* p, const char* name, Container** out) {
  if (!is(p, kProviderMagic) || !out) return E_INVALIDARG;
  if (!valid_name(name)) return kInvalidContainerName;
  auto* c = new Container;
  c->dir = p->dir;
  c->name = name;
  *out = c;
  return S_OK;
}
void WINAPI close_container(Self, Container* c) {
  if (is(c, kContainerMagic)) {
    c->magic = 0;
    delete c;
  }
}

HRESULT enumerate_blobs(const Container* c, const char* prefix, void* context, BlobCallback callback) {
  if (!is(c, kContainerMagic) || !callback) return E_INVALIDARG;
  Contents contents;
  {
    std::lock_guard g(g_lock);
    if (!load(c->dir, c->name, contents)) return S_OK;
  }
  const size_t n = prefix ? std::strlen(prefix) : 0;
  for (const auto& [name, data] : contents.blobs) {
    if (n && name.compare(0, n, prefix) != 0) continue;
    const BlobInfo info{name.c_str(), static_cast<uint32_t>(data.size())};
    if (!callback(&info, context)) break;
  }
  return S_OK;
}
HRESULT WINAPI enumerate_all_blobs(Self, const Container* c, void* context, BlobCallback callback) {
  return enumerate_blobs(c, nullptr, context, callback);
}
HRESULT WINAPI enumerate_blobs_by_name(Self, const Container* c, const char* prefix, void* context, BlobCallback callback) {
  return enumerate_blobs(c, prefix, context, callback);
}

// XGameSaveReadBlobData: `count` in, the names' count; out, the blobs read.
HRESULT WINAPI read_sync(Self, const Container* c, const char* const* names, uint32_t* count, size_t size, Blob* out) {
  if (!count) return E_INVALIDARG;
  return read_blobs(c, names, *count, size, out, nullptr, count);
}
struct ReadWork {
  const Container* container;
  std::vector<std::string> names;
  bool all = false;
  size_t needed = 0;
};
int g_read_identity;
thread_local uint32_t t_blobs_read = 0;  // the GetResult's count, for read_result on the same thread
HRESULT read_into(ReadWork* w, size_t size, void* buffer, size_t* needed) {
  std::vector<const char*> names;
  for (const std::string& n : w->names) names.push_back(n.c_str());
  return read_blobs(w->container, w->all ? nullptr : names.data(), static_cast<uint32_t>(names.size()), size, buffer, needed,
                    &t_blobs_read);
}
HRESULT CALLBACK read_provider(AsyncOp op, const AsyncProviderData* data) {
  auto* w = static_cast<ReadWork*>(data->context);
  switch (op) {
    case AsyncOp::Begin:
      return async_schedule(data->async, 0);
    case AsyncOp::DoWork: {
      const HRESULT hr = read_into(w, 0, nullptr, &w->needed);
      async_complete(data->async, hr, w->needed);
      return S_OK;
    }
    case AsyncOp::GetResult:
      return read_into(w, data->buffer_size, data->buffer, nullptr);
    case AsyncOp::Cleanup:
      delete w;
      return S_OK;
    default:
      return S_OK;
  }
}
HRESULT WINAPI read_async(Self, const Container* c, const char* const* names, uint32_t count, AsyncBlock* block) {
  if (!is(c, kContainerMagic)) return E_INVALIDARG;
  auto* w = new ReadWork{c};
  w->all = !names;
  for (uint32_t k = 0; names && k < count; ++k) w->names.emplace_back(names[k] ? names[k] : "");
  return async_begin(block, w, &g_read_identity, "XGameSaveReadBlobDataAsync", &read_provider);
}
HRESULT WINAPI read_result(Self, AsyncBlock* block, size_t size, Blob* out, uint32_t* count) {
  if (count) *count = 0;
  t_blobs_read = 0;
  const HRESULT hr = async_get_result(block, &g_read_identity, size, out, nullptr);
  if (SUCCEEDED(hr) && count) *count = t_blobs_read;
  return hr;
}

HRESULT WINAPI create_update(Self, const Container* c, const char* display, Update** out) {
  if (!is(c, kContainerMagic) || !out) return E_INVALIDARG;
  auto* u = new Update;
  u->dir = c->dir;
  u->name = c->name;
  u->display = display ? display : "";
  *out = u;
  return S_OK;
}
void WINAPI close_update(Self, Update* u) {
  if (is(u, kUpdateMagic)) {
    u->magic = 0;
    delete u;
  }
}
HRESULT WINAPI write_blob(Self, Update* u, const char* name, const uint8_t* data, size_t size) {
  if (!is(u, kUpdateMagic) || !name || !*name || (size && !data)) return E_INVALIDARG;
  if (u->writes.count(name) || std::find(u->deletes.begin(), u->deletes.end(), name) != u->deletes.end()) return E_INVALIDARG;  // one change a blob
  if (u->bytes + size > kMaxUpdate) return kUpdateTooBig;
  u->writes.emplace(name, std::vector<uint8_t>(data, data + size));
  u->bytes += size;
  return S_OK;
}
HRESULT WINAPI delete_blob(Self, Update* u, const char* name) {
  if (!is(u, kUpdateMagic) || !name || !*name) return E_INVALIDARG;
  if (u->writes.count(name) || std::find(u->deletes.begin(), u->deletes.end(), name) != u->deletes.end()) return E_INVALIDARG;
  u->deletes.emplace_back(name);
  return S_OK;
}
HRESULT WINAPI submit_sync(Self, const Update* u) {
  if (!is(u, kUpdateMagic)) return E_INVALIDARG;
  return submit(*u);
}
int g_submit_identity;
HRESULT CALLBACK submit_provider(AsyncOp op, const AsyncProviderData* data) {
  auto* u = static_cast<Update*>(data->context);  // a copy: the title may close its handle meanwhile
  switch (op) {
    case AsyncOp::Begin:
      return async_schedule(data->async, 0);
    case AsyncOp::DoWork:
      async_complete(data->async, submit(*u), 0);
      return S_OK;
    case AsyncOp::Cleanup:
      delete u;
      return S_OK;
    default:
      return S_OK;
  }
}
HRESULT WINAPI submit_async(Self, const Update* u, AsyncBlock* block) {
  if (!is(u, kUpdateMagic)) return E_INVALIDARG;
  return async_begin(block, new Update(*u), &g_submit_identity, "XGameSaveSubmitUpdateAsync", &submit_provider);
}
HRESULT WINAPI submit_result(Self, AsyncBlock* block) { return async_get_result(block, &g_submit_identity, 0, nullptr, nullptr); }

}  // namespace

void add_game_save_interfaces(std::vector<Interface>& out) {
  constexpr auto Z = Returns::Zero;
  // The slots as the title's thunks call them (the public API's order; the 2026 interface id).
  out.push_back({"XGameSave", guid("704c3f58-e629-4cc2-b197-30511b996fe2"), guid("1bfff3af-f14a-40a3-8e35-9ada906593f9"), {
      {3, "XGameSaveInitializeProvider", AM_GDK(initialize)},
      {4, "XGameSaveInitializeProviderAsync", AM_GDK(initialize_async)},
      {5, "XGameSaveInitializeProviderResult", AM_GDK(initialize_result)},
      {6, "XGameSaveCloseProvider", AM_GDK(close_provider), Z},
      {7, "XGameSaveGetRemainingQuota", AM_GDK(quota)},
      {8, "XGameSaveGetRemainingQuotaAsync", AM_GDK(quota_async)},
      {9, "XGameSaveGetRemainingQuotaResult", AM_GDK(quota_result)},
      {10, "XGameSaveDeleteContainer", AM_GDK(delete_sync)},
      {11, "XGameSaveDeleteContainerAsync", AM_GDK(delete_async)},
      {12, "XGameSaveDeleteContainerResult", AM_GDK(delete_result)},
      {13, "XGameSaveGetContainerInfo", AM_GDK(container_info)},
      {14, "XGameSaveEnumerateContainerInfo", AM_GDK(enumerate_containers)},
      {15, "XGameSaveEnumerateContainerInfoByName", AM_GDK(enumerate_containers_by_name)},
      {16, "XGameSaveCreateContainer", AM_GDK(create_container)},
      {17, "XGameSaveCloseContainer", AM_GDK(close_container), Z},
      {18, "XGameSaveEnumerateBlobInfo", AM_GDK(enumerate_all_blobs)},
      {19, "XGameSaveEnumerateBlobInfoByName", AM_GDK(enumerate_blobs_by_name)},
      {20, "XGameSaveReadBlobData", AM_GDK(read_sync)},
      {21, "XGameSaveReadBlobDataAsync", AM_GDK(read_async)},
      {22, "XGameSaveReadBlobDataResult", AM_GDK(read_result)},
      {23, "XGameSaveCreateUpdate", AM_GDK(create_update)},
      {24, "XGameSaveCloseUpdate", AM_GDK(close_update), Z},
      {25, "XGameSaveSubmitBlobWrite", AM_GDK(write_blob)},
      {26, "XGameSaveSubmitBlobDelete", AM_GDK(delete_blob)},
      {27, "XGameSaveSubmitUpdate", AM_GDK(submit_sync)},
      {28, "XGameSaveSubmitUpdateAsync", AM_GDK(submit_async)},
      {29, "XGameSaveSubmitUpdateResult", AM_GDK(submit_result)},
  }});
}

}  // namespace am::rt::gdk
