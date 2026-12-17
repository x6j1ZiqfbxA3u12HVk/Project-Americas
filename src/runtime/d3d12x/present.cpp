// PresentX, the command queue's slot 32: (plane count, plane parameters, present parameters).
// A plane's parameters (D3D12XBOX_PRESENT_PLANE_PARAMETERS), 72 bytes each:
//
//   +0x00 frame token (from WaitFrameEventX)    +0x08 resource count (1)
//   +0x10 resources                             +0x18 source rectangles (one per resource)
//   +0x20 destination placement (D3D12XBOX_VIEW_RECT: parts of the display, null for all of it)
//   +0x28 color space (DXGI_COLOR_SPACE_TYPE)
//
// As a Series X the game presents one plane; as a Series S two: its picture (plane 0, the
// background) and the HUD in front (plane 1: loading screens and the interface, 3840x2160 over a
// 1920x1080 picture). Every plane's first resource is shown in the game window, put together as
// the console's display does (runtime/present, presenter.h): from its host texture when the back
// end has one (GPU to GPU), else from the title's memory.

#include <windows.h>
#include <d3d12.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "core/text.h"
#include "runtime/d3d12x/commands.h"
#include "runtime/d3d12x/d3d12x.h"
#include "runtime/d3d12x/host.h"
#include "runtime/present/host_gpu.h"
#include "runtime/d3d12x/layout.h"
#include "runtime/d3d12x/object.h"
#include "runtime/bench.h"
#include "runtime/log.h"
#include "runtime/script.h"
#include "runtime/process.h"
#include "runtime/present/presenter.h"
#include "runtime/present/window.h"

namespace am::rt::d3d12x {
namespace {

struct PlaneParameters {
  uint64_t token;
  uint32_t resource_count;
  uint32_t reserved0;
  Object* const* resources;
  const D3D12_RECT* source_rects;
  const void* destination;
  uint32_t color_space;
  uint32_t reserved1[7];
};
static_assert(sizeof(PlaneParameters) == 0x48);

present::Presenter* presenter() {
  static present::Presenter* const p = [] {
    HWND window = present::game_window();
    return window ? new present::Presenter(window) : nullptr;
  }();
  return p;
}

// The frame rate in the title bar, once a second.
// AMERICAS_CAPTURE lists frame numbers (as "300,1500"): those frames are saved, as shown, to
// <logs>\frame-<n>.bmp. For looking at what the back end draws without watching the window.
bool capture_wanted(uint64_t frame) {
  static const std::vector<uint64_t> frames = [] {
    std::vector<uint64_t> f;
    char* text = nullptr;
    size_t size = 0;
    if (_dupenv_s(&text, &size, "AMERICAS_CAPTURE") == 0 && text) {
      for (char* p = text; *p;) {
        char* end = nullptr;
        const unsigned long long n = std::strtoull(p, &end, 10);
        if (end == p) break;
        f.push_back(n);
        p = *end ? end + 1 : end;
      }
      std::free(text);
    }
    return f;
  }();
  return std::find(frames.begin(), frames.end(), frame) != frames.end();
}

// Rows of 8-bit RGBA or BGRA (as the swap chain holds them) as a 24-bit BMP, bottom row first.
void save_bmp(const std::string& name, const std::vector<uint8_t>& pixels, uint32_t width, uint32_t height, bool rgba) {
  TitleProcess* p = process();
  if (!p || p->logs_dir().empty() || pixels.size() < uint64_t{width} * height * 4) return;
  const uint32_t row = (width * 3 + 3) & ~3u, image = row * height;
  uint8_t header[54] = {'B', 'M'};
  const auto put = [&](size_t at, uint32_t v) { std::memcpy(header + at, &v, 4); };
  put(2, 54 + image);
  put(10, 54);
  put(14, 40);
  put(18, width);
  put(22, height);
  header[26] = 1;
  header[28] = 24;
  put(34, image);
  std::vector<uint8_t> out(image, 0);
  for (uint32_t y = 0; y < height; ++y) {
    const uint8_t* from = pixels.data() + uint64_t{height - 1 - y} * width * 4;
    uint8_t* to = out.data() + uint64_t{y} * row;
    for (uint32_t x = 0; x < width; ++x, from += 4, to += 3) {
      to[0] = rgba ? from[2] : from[0];
      to[1] = from[1];
      to[2] = rgba ? from[0] : from[2];
    }
  }
  const std::filesystem::path file = p->logs_dir() / (name + ".bmp");
  std::ofstream f(file, std::ios::binary);
  f.write(reinterpret_cast<const char*>(header), sizeof header);
  f.write(reinterpret_cast<const char*>(out.data()), static_cast<std::streamsize>(out.size()));
  logf("present: %s saved to %s", name.c_str(), file.string().c_str());
}

void count_frame(bool shown) {
  static LARGE_INTEGER frequency{}, since{};
  static uint64_t frames = 0, total = 0;
  LARGE_INTEGER now;
  QueryPerformanceCounter(&now);
  if (!frequency.QuadPart) {
    QueryPerformanceFrequency(&frequency);
    since = now;
  }
  ++frames;
  ++total;
  const double seconds = static_cast<double>(now.QuadPart - since.QuadPart) / static_cast<double>(frequency.QuadPart);
  if (seconds < 1.0) return;
  wchar_t text[320];
  std::swprintf(text, 320, L"%.0f fps, frame %llu%s   |   WASD move, mouse look/shoot/aim, Shift sprint, Space jump, F vehicle, R reload, Tab weapons, Q cover, Esc pause",
                frames / seconds, static_cast<unsigned long long>(total), shown ? L"" : L" (not shown: see run.log)");
  present::set_window_status(text);
  frames = 0;
  since = now;
}

}  // namespace

namespace {

// A plane's first resource as an image for the presenter; false when it has none to show.
bool plane_image(const PlaneParameters& plane, present::GpuUse& use, present::Image& image) {
  if (!plane.resource_count || !plane.resources) return false;
  D3D12_RESOURCE_DESC desc{};
  uint64_t address = 0;
  TextureLayout layout;
  if (!resource_memory(plane.resources[0], &desc, &address) || !texture_layout(desc, layout) || layout.subresources.empty()) return false;
  const SubresourceLayout& top = layout.subresources[0];
  uint32_t left = 0, upper = 0, width = static_cast<uint32_t>(desc.Width), height = desc.Height;
  if (const D3D12_RECT* r = plane.source_rects; r && r->right > r->left && r->bottom > r->top) {
    left = static_cast<uint32_t>(std::max<LONG>(r->left, 0));
    upper = static_cast<uint32_t>(std::max<LONG>(r->top, 0));
    width = std::min<uint32_t>(static_cast<uint32_t>(r->right) - left, width - std::min(left, width));
    height = std::min<uint32_t>(static_cast<uint32_t>(r->bottom) - upper, height - std::min(upper, height));
  }
  // A target the back end draws into is on the GPU: shown from there. Else the title's memory.
  image.gpu = use.ok() ? host_texture(plane.resources[0], false) : nullptr;
  image.left = left;
  image.top = upper;
  image.memory = reinterpret_cast<const uint8_t*>(address) + top.offset + uint64_t{upper} * top.row_pitch + uint64_t{left} * layout.element_bytes;
  image.width = width;
  image.height = height;
  image.row_pitch = top.row_pitch;
  image.format = desc.Format;
  image.color_space = plane.color_space;
  if (const auto* d = static_cast<const float*>(plane.destination)) {
    for (int k = 0; k < 4; ++k) image.dest[k] = std::isfinite(d[k]) ? std::clamp(d[k], 0.0f, 1.0f) : (k < 2 ? 0.0f : 1.0f);
  }
  return true;
}

}  // namespace

// The planes the title presents, shown in the window (and saved as a picture when asked); whether
// they were shown. `lab_shot`: the frame lab's replay of it (replay.cpp), saved under that name,
// the frame counters and the menu script left alone.
static bool show_planes(UINT plane_count, const PlaneParameters* planes, const char* lab_shot) {
  if (!plane_count || !planes) return false;
  present::GpuUse use;  // the targets and their present on one device (a reattach waits for both)
  std::vector<present::Image> images;
  images.reserve(plane_count);
  for (UINT k = 0; k < plane_count; ++k) {
    present::Image image;
    if (plane_image(planes[k], use, image)) images.push_back(image);
  }
  if (images.empty()) return false;
  {
    // Where the frame shown comes from, said when that changes (and after each reattach): a
    // target the GPU draws, or the title's memory (black while the GPU draws elsewhere).
    static std::atomic<int> source{-1};
    static std::atomic<uint32_t> generation{UINT32_MAX};
    static std::atomic<int> told{0};
    const int now = images[0].gpu ? 1 : use.ok() ? 0 : 2;
    const uint32_t g = present::gpu_generation();
    if ((source.exchange(now) != now || generation.exchange(g) != g) && told.fetch_add(1, std::memory_order_relaxed) < 32) {
      logf("present: frames shown from %s (device generation %u)",
           now == 1 ? "the GPU's texture of the plane" : now == 0 ? "the title's memory (no host texture of the plane)" : "nothing (the device is being replaced)", g);
    }
  }
  static std::atomic<uint32_t> logged_planes{0};
  if (logged_planes.exchange(static_cast<uint32_t>(images.size())) != images.size()) {
    std::string text;
    for (size_t k = 0; k < images.size(); ++k) {
      const present::Image& m = images[k];
      char part[200];
      std::snprintf(part, sizeof part, "%s plane %zu: %ux%u format %u%s at (%.3f %.3f %.3f %.3f), color space %u", k ? ";" : "", k, m.width,
                    m.height, m.format, m.gpu ? " (on the GPU)" : " (title memory)", m.dest[0], m.dest[1], m.dest[2], m.dest[3], m.color_space);
      text += part;
    }
    logf("d3d12x: PresentX(%u planes):%s", plane_count, text.c_str());
  }
  static std::atomic<uint64_t> presented{0};
  const uint64_t frame = lab_shot ? presented.load() : ++presented;
  const DXGI_FORMAT shown_as = present::swap_chain_format(images[0].format);
  uint32_t shot = 0;
  if (!lab_shot) script_on_frame();                                 // AMERICAS_SCRIPT's "next" watches frames
  const bool scripted = !lab_shot && script_wants_capture(shot);  // AMERICAS_SCRIPT's "capture"
  std::string bench_shot;
  const bool benched = !lab_shot && !scripted && bench::wants_capture(bench_shot);  // AMERICAS_BENCH's pictures
  const bool capture = (lab_shot || capture_wanted(frame) || scripted || benched) &&
                       (shown_as == DXGI_FORMAT_R8G8B8A8_UNORM || shown_as == DXGI_FORMAT_B8G8R8A8_UNORM || shown_as == DXGI_FORMAT_R10G10B10A2_UNORM);
  std::vector<uint8_t> pixels;
  bool shown = false;
  uint32_t width = 0, height = 0;
  if (present::Presenter* p = presenter()) {
    shown = p->present(images.data(), static_cast<uint32_t>(images.size()), capture ? &pixels : nullptr);
    p->shown_size(&width, &height);
  }
  if (capture && shown && shown_as == DXGI_FORMAT_R10G10B10A2_UNORM) {  // to RGBA8 for the BMP
    for (size_t at = 0; at + 4 <= pixels.size(); at += 4) {
      uint32_t v = 0;
      std::memcpy(&v, pixels.data() + at, 4);
      pixels[at] = static_cast<uint8_t>((v & 0x3FF) >> 2);
      pixels[at + 1] = static_cast<uint8_t>(((v >> 10) & 0x3FF) >> 2);
      pixels[at + 2] = static_cast<uint8_t>(((v >> 20) & 0x3FF) >> 2);
      pixels[at + 3] = 255;
    }
  }
  if (capture && shown) {
    save_bmp(lab_shot ? std::string(lab_shot) : scripted ? "script-" + std::to_string(shot) : benched ? bench_shot : "frame-" + std::to_string(frame), pixels, width, height,
             shown_as == DXGI_FORMAT_R8G8B8A8_UNORM || shown_as == DXGI_FORMAT_R10G10B10A2_UNORM);
    if (scripted) logf("script: saved script-%u.bmp (frame %llu)", shot, static_cast<unsigned long long>(frame));
  }
  return shown;
}

namespace {

// A present's planes as queued: the title's parameters and what they point to, copied (the title
// may fill its arrays again once PresentX returns).
struct QueuedPresent {
  std::vector<PlaneParameters> planes;
  std::vector<std::vector<Object*>> resources;
  std::vector<std::vector<D3D12_RECT>> rects;
  std::vector<std::array<float, 4>> places;
};

std::shared_ptr<QueuedPresent> copy_planes(UINT plane_count, const PlaneParameters* planes) {
  auto q = std::make_shared<QueuedPresent>();
  if (!planes) plane_count = 0;
  q->planes.assign(planes, planes + plane_count);
  q->resources.resize(plane_count);
  q->rects.resize(plane_count);
  q->places.resize(plane_count);
  for (UINT k = 0; k < plane_count; ++k) {
    PlaneParameters& p = q->planes[k];
    const uint32_t n = p.resources ? p.resource_count : 0;
    q->resources[k].assign(p.resources, p.resources + n);
    if (p.source_rects) q->rects[k].assign(p.source_rects, p.source_rects + n);
    p.resources = q->resources[k].data();
    p.source_rects = p.source_rects ? q->rects[k].data() : nullptr;
    if (p.destination) {
      std::memcpy(q->places[k].data(), p.destination, sizeof(float) * 4);  // D3D12XBOX_VIEW_RECT
      p.destination = q->places[k].data();
    }
  }
  return q;
}

// The resources of the presents queued and not shown yet: PresentX waits while one of its own is
// among them, as the console's does without D3D12XBOX_PRESENT_FLAG_DO_NOT_WAIT ("currently
// displayed or queued for presentation"). That bounds how far the title runs ahead of its
// presents: its swap resources.
std::mutex g_queued_lock;
std::condition_variable g_queued_changed;
std::multiset<const Object*> g_queued;

}  // namespace

// PresentX (the GDK: the swap resources are "queued for presentation"): an op of the queue it is
// called on, behind the queue's work and its waits (queue.cpp). The title's graphics lists wait
// for a word its CPU's write-back job stores (the CPU gate, ref\larp queue.rs), and nothing on its
// CPU waits for that job before the frame's PresentX; run at the call, the frame's work went past
// the gate unmet on the previous frame's data (docs/notes/picture-audit.md 22: ghosts of the shot
// before in the depth of field).
HRESULT WINAPI queue_present_x(Object* self, UINT plane_count, const void* planes_in, const void* /*parameters*/) {
  trace(self, 32, "PresentX", plane_count, reinterpret_cast<uint64_t>(planes_in), 0);
  const std::shared_ptr<QueuedPresent> frame = copy_planes(plane_count, static_cast<const PlaneParameters*>(planes_in));
  {
    std::unique_lock g(g_queued_lock);
    g_queued_changed.wait(g, [&] {
      for (const auto& rs : frame->resources) {
        for (const Object* r : rs) {
          if (g_queued.count(r)) return false;
        }
      }
      return true;
    });
    for (const auto& rs : frame->resources) g_queued.insert(rs.begin(), rs.end());
  }
  // The frame lab stops the title at the captured frame's present: near it, this thread waits for
  // its present to run and then goes on as before (picture, frame counted, lab, frame ended).
  const bool lab = replay_capture_soon();
  struct Done {
    std::mutex lock;
    std::condition_variable changed;
    bool done = false;
  };
  const auto done = std::make_shared<Done>();
  trace_frame_event("present %llu queued", static_cast<unsigned long long>(frames_presented() + 1));
  queue_present(self, [frame, lab, done] {
    trace_frame_event("present %llu runs", static_cast<unsigned long long>(frames_presented() + 1));
    const bool shown = show_planes(static_cast<UINT>(frame->planes.size()), frame->planes.data(), nullptr);
    count_frame(shown);
    if (!lab) frame_present();
    {
      std::lock_guard g(g_queued_lock);
      for (const auto& rs : frame->resources) {
        for (const Object* r : rs) {
          if (const auto it = g_queued.find(r); it != g_queued.end()) g_queued.erase(it);
        }
      }
    }
    g_queued_changed.notify_all();
    {
      std::lock_guard g(done->lock);
      done->done = true;
    }
    done->changed.notify_all();
  });
  if (lab) {
    {
      std::unique_lock g(done->lock);
      done->changed.wait(g, [&] { return done->done; });
    }
    // AMERICAS_REPLAY: at the frame captured, the title stands still here (its render thread holds
    // the title's own lock) while the frame lab replays that frame on request.
    if (replay_lab_due()) {
      replay_lab([frame](const char* shot) { show_planes(static_cast<UINT>(frame->planes.size()), frame->planes.data(), shot); });
    }
    frame_present();
  }
  return S_OK;
}

}  // namespace am::rt::d3d12x
