#include "runtime/d3d12x/bindings_internal.h"

namespace am::rt::d3d12x {

namespace binding {

namespace {

// A quick checksum of title memory (0 when it cannot be read): native_views.cpp's shadows of buffer
// views compare it to know whether the title's bytes changed since their last copy.
// Four lanes, so it runs at memory speed rather than at one multiply's latency a word.
uint64_t checksum_span(uint64_t h, const uint64_t* p, uint64_t words) {
  constexpr uint64_t kOdd = 0x9E3779B97F4A7C15ull;
  uint64_t a = h, b = h ^ 0x6A09E667F3BCC909ull, c = h ^ 0xBB67AE8584CAA73Bull, d = h ^ 0x3C6EF372FE94F82Bull;
  __try {
    uint64_t k = 0;
    for (; k + 4 <= words; k += 4) {
      a = _rotl64((a ^ p[k]) * kOdd, 29);
      b = _rotl64((b ^ p[k + 1]) * kOdd, 29);
      c = _rotl64((c ^ p[k + 2]) * kOdd, 29);
      d = _rotl64((d ^ p[k + 3]) * kOdd, 29);
    }
    for (; k < words; ++k) a = _rotl64((a ^ p[k]) * kOdd, 29);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return 0;
  }
  h = (a ^ _rotl64(b, 17) ^ _rotl64(c, 31) ^ _rotl64(d, 47)) * kOdd;
  h ^= h >> 29;
  return h ? h : 1;  // 0 means unreadable
}

}  // namespace

// Pages whose RAM page holds nothing are not read (TitleMemory::no_ram_page): those that live on
// the card change only by storage writes and GPU writes, both reported, or by a CPU write, which
// faults them back to RAM first, and a CPU read would fault them back too (2 ms a page); those
// never touched are zeros, and a read would commit them in RAM (run 214: 2,931 pages), keeping
// the storage writes that follow off the card. Either becoming a RAM page changes the sum.
uint64_t checksum_of(uint64_t address, uint64_t size) {
  uint64_t h = 0x9E3779B97F4A7C15ull;
  const mem::TitleMemory& tm = mem::title_memory();
  for (uint64_t at = address, end = address + size / 8 * 8; at < end;) {
    uint64_t run = 0;
    const void* from = gpu_bytes_at(at, &run);
    const uint64_t n = std::min(end - at, std::max<uint64_t>(run, 8)) / 8 * 8;
    if (from) {
      for (uint64_t done = 0; done < n;) {
        const uint64_t src = reinterpret_cast<uint64_t>(from) + done;
        const uint64_t piece = std::min(n - done, mem::kPage64K - src % mem::kPage64K);
        if (!tm.no_ram_page(src)) h = checksum_span(h, reinterpret_cast<const uint64_t*>(src), piece / 8);
        if (!h) return 0;
        done += piece;
      }
    }
    h += n;
    at += n;
  }
  return h;
}

void Bindings::take_cpu_writes() {
  written_ranges.clear();
  mem::take_written(written_ranges);
  if (written_ranges.empty()) return;
  // Sorted and merged, then each texture looked up in them: one pass over the textures, not one a
  // range written (thousands of ranges an upkeep while the world loads, 50,000 textures).
  std::sort(written_ranges.begin(), written_ranges.end());
  size_t merged = 0;
  for (const auto& r : written_ranges) {
    if (merged && r.first <= written_ranges[merged - 1].second) {
      written_ranges[merged - 1].second = std::max(written_ranges[merged - 1].second, r.second);
    } else {
      written_ranges[merged++] = r;
    }
  }
  written_ranges.resize(merged);
  for (const auto& [first, end] : written_ranges) {
    lazy_pool_range_written(first, end - first);  // the pool's card copies of the pages there
    // A texture over a written view of the lazy pool (a glyph atlas the title fills as new text
    // appears, when it does so outside a lock of its own).
    each_texture_over(first, end, [&](size_t k) {
      Texture& t = textures[k];
      if (!t.resource) return;
      if (!t.dirty && cpu_writes_told < 24) {
        ++cpu_writes_told;
        logf("bindings: the CPU wrote 0x%llx+0x%llx over texture 0x%llx %llux%u fmt %u outside a lock: uploaded again now",
             static_cast<unsigned long long>(first), static_cast<unsigned long long>(end - first), static_cast<unsigned long long>(t.address),
             static_cast<unsigned long long>(t.desc.Width), t.desc.Height, static_cast<unsigned>(t.desc.Format));
      }
      t.mark_range(first, end);
      t.why = kWhyCopy;
    });
  }
}

void Bindings::log_upload_reasons() {
  const uint64_t now = GetTickCount64();
  if (!why_logged_at) why_logged_at = now;
  if (now - why_logged_at < 5000) return;
  why_logged_at = now;
  uint64_t total = 0;
  for (uint64_t n : why_uploads) total += n;
  if (total && why_lines++ < 40) {
    std::string line;
    for (int k = 0; k < kWhyCount; ++k) {
      if (why_uploads[k]) line += std::string(line.empty() ? "" : ", ") + kWhyNames[k] + " " + std::to_string(why_uploads[k]) + " (" + format_bytes(why_bytes[k]) + ")";
    }
    std::string paths;
    for (int k = 0; k < kPathCount; ++k) {
      if (path_uploads[k]) paths += std::string(paths.empty() ? "" : ", ") + kPathNames[k] + " " + std::to_string(path_uploads[k]) + " (" + format_bytes(path_bytes[k]) + ")";
    }
    logf("bindings: uploads in 5 s by what marked them: %s; by path: %s; %zu textures; changed but named by no slot, left to wait: %llu (%s)",
         line.c_str(), paths.c_str(), textures.size(), static_cast<unsigned long long>(unnamed_waits), format_bytes(unnamed_bytes).c_str());
    std::vector<const Texture*> most;
    for (const Texture& t : textures) {
      if (t.uploads_lately >= 3) most.push_back(&t);
    }
    std::sort(most.begin(), most.end(), [](const Texture* a, const Texture* b) { return a->uploads_lately * a->size > b->uploads_lately * b->size; });
    for (size_t k = 0; k < most.size() && k < 10; ++k) {
      const Texture& t = *most[k];
      logf("bindings:   0x%llx %s %llux%llu fmt %u mips %u: %u uploads, last by %s", static_cast<unsigned long long>(t.address),
           format_bytes(t.size).c_str(), static_cast<unsigned long long>(t.desc.Width), static_cast<unsigned long long>(t.desc.Height),
           static_cast<unsigned>(t.desc.Format), static_cast<unsigned>(t.desc.MipLevels), t.uploads_lately, kWhyNames[t.why]);
    }
  }
  for (Texture& t : textures) t.uploads_lately = 0;
  std::fill(std::begin(why_uploads), std::end(why_uploads), 0);
  std::fill(std::begin(why_bytes), std::end(why_bytes), 0);
  std::fill(std::begin(path_uploads), std::end(path_uploads), 0);
  std::fill(std::begin(path_bytes), std::end(path_bytes), 0);
  unnamed_waits = unnamed_bytes = 0;
}

void Bindings::apply_title_writes() {
  std::vector<TitleWrite> writes, later;
  {
    std::lock_guard g(g_title_writes_lock);
    writes.swap(g_title_writes);
  }
  for (TitleWrite& w : writes) {
    if (w.live) later.push_back(w);
  }
  std::erase_if(writes, [](const TitleWrite& w) { return w.live; });
  writes.insert(writes.end(), held_gpu_writes.begin(), held_gpu_writes.end());
  held_gpu_writes.swap(later);
  // Sorted and merged where they touch, of a kind (the storage threads write the same pages many
  // times between upkeeps): each texture's marked range is the same, looked up once.
  std::sort(writes.begin(), writes.end(), [](const TitleWrite& a, const TitleWrite& b) {
    return a.live != b.live ? a.live < b.live : a.whole != b.whole ? a.whole < b.whole : a.address < b.address;
  });
  size_t merged = 0;
  for (const TitleWrite& w : writes) {
    if (merged && writes[merged - 1].live == w.live && writes[merged - 1].whole == w.whole && w.address <= writes[merged - 1].end) {
      writes[merged - 1].end = std::max(writes[merged - 1].end, w.end);
    } else {
      writes[merged++] = w;
    }
  }
  writes.resize(merged);
  for (const TitleWrite& w : writes) {
    each_texture_over(w.address, w.end, [&](size_t k) {
      Texture& t = textures[k];
      if (w.whole) {
        t.mark_whole();
        t.why = kWhyVideo;
      } else {
        t.mark_range(w.address, w.end);
        t.why = w.live ? kWhyGpuWrite : kWhyCopy;
      }
      t.last_use = frames;
    });
  }
}

}  // namespace binding

using namespace binding;

// Title writes are noted here and applied by the next upkeep (apply_title_writes, under the
// bindings' lock): the storage threads write thousands of times a second, and each waited for
// that lock (which the upkeep holds while it uploads) to look through every texture.
std::mutex g_title_writes_lock;
std::vector<TitleWrite> g_title_writes;

void notify_storage_write(uint64_t address, uint64_t size) {
  std::lock_guard g(g_title_writes_lock);
  g_title_writes.push_back({address, address + size, false, false});
}

void notify_texture_rewritten(uint64_t address) {
  std::lock_guard g(g_title_writes_lock);
  g_title_writes.push_back({address, address + 1, false, true});
}

void notify_title_write(uint64_t address, uint64_t size, bool live) {
  if (!live) lazy_pool_range_written(address, size);  // their video memory copies (gpu_memory.cpp)
  std::lock_guard g(g_title_writes_lock);
  if (!g_title_writes.empty()) {
    TitleWrite& last = g_title_writes.back();
    if (last.live == live && !last.whole && address <= last.end && last.address <= address + size) {  // touches the last one: merged
      last.address = std::min(last.address, address);
      last.end = std::max(last.end, address + size);
      return;
    }
  }
  g_title_writes.push_back({address, address + size, live, false});
}

}  // namespace am::rt::d3d12x
