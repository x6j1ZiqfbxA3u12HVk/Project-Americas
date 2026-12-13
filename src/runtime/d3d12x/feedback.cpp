// The translated programs' feedback buffer (shader/feedback.h): what they report, read back and
// put to use; what they read (the frame for their texture marks and guards, the loop guard's
// limit), written.
//
// Programs of today's form (TranslateInput::feedback_plain off) report; older DXIL does not, and
// works as before (the textures it reads keep the older use signal, Texture::last_use from misses
// and names).
//
// What is done with each report, for now:
// * texture marks: a texture's last_use becomes the frame a program last looked it up, so the
//   budget's drops (drop_least_used) see what every frame reads through the binding table;
// * loop guards: a program slot whose frame moved on is counted and logged (the first time), with
//   the programs loaded at that slot (feedback_note_program).

#include <cstring>
#include <mutex>

#include "runtime/d3d12x/bindings_internal.h"
#include "shader/feedback.h"

namespace am::rt::d3d12x {

namespace {

// The programs loaded, by feedback slot (several when their markers share it).
std::mutex g_programs_lock;
std::map<uint32_t, std::vector<std::string>> g_programs;

std::string programs_at(uint32_t slot) {
  std::lock_guard g(g_programs_lock);
  const auto it = g_programs.find(slot);
  if (it == g_programs.end()) return "slot " + std::to_string(slot) + " (no program loaded there)";
  std::string text;
  for (const std::string& m : it->second) text += (text.empty() ? "" : " or ") + m;
  return text;
}

}  // namespace

void feedback_note_program(const std::string& marker) {
  const std::string own = marker.substr(0, marker.find('~'));
  const uint32_t slot = shader::feedback_program_slot(own);
  std::lock_guard g(g_programs_lock);
  std::vector<std::string>& at = g_programs[slot];
  if (std::find(at.begin(), at.end(), own) == at.end()) at.push_back(own);
}

namespace binding {

namespace {

// Small upload slots for the header's frame and limit: each upkeep takes the next, so one the
// GPU has not copied yet is not written over (far more slots than frames in flight).
constexpr uint32_t kRingSlots = 1024, kRingSlotBytes = 16;
// The readback: the marks, then the guards.
constexpr uint64_t kReadMarks = 0, kReadGuarded = uint64_t{shader::kFeedbackSlots} * 4;
constexpr uint64_t kReadBytes = kReadGuarded + uint64_t{shader::kFeedbackProgramSlots} * 4;
static_assert(shader::kFeedbackGuarded == shader::kFeedbackMarks + shader::kFeedbackSlots * 4, "marks and guards in a row");

uint32_t env_number(const char* name) {
  char text[24] = {};
  return GetEnvironmentVariableA(name, text, sizeof text) ? static_cast<uint32_t>(std::strtoul(text, nullptr, 10)) : 0u;
}

}  // namespace

void Bindings::feedback_flush(ID3D12GraphicsCommandList* list) {
  ID3D12Resource* fb = feedback_buffer();
  if (!fb) return;
  if (!fb_ring) {
    fb_ring = buffer(uint64_t{kRingSlots} * kRingSlotBytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE);
    void* p = nullptr;
    if (!fb_ring || FAILED(fb_ring->Map(0, nullptr, &p))) {
      fb_ring.Reset();
      return;
    }
    fb_ring_cpu = static_cast<uint8_t*>(p);  // upload heaps stay mapped
  }
  const uint64_t now = GetTickCount64();
  if (!fb_readback) fb_readback = buffer(kReadBytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_FLAG_NONE);
  const bool read = fb_readback && fb_state == Readback::idle && now - fb_read_at >= 1000;
  if (read) fb_loop_limit = env_number("AMERICAS_LOOP_LIMIT");  // the lab's `set` changes it while a run goes on
  D3D12_RESOURCE_BARRIER b{};
  b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  b.Transition = {fb, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST};
  if (read) {
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    list->ResourceBarrier(1, &b);
    list->CopyBufferRegion(fb_readback.Get(), 0, fb, shader::kFeedbackMarks, kReadBytes);
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
  }
  list->ResourceBarrier(1, &b);
  // The header: the frame plus one (0 is "never" in the marks and guards) and the limit.
  const uint32_t slot = fb_ring_next++ % kRingSlots;
  uint32_t words[kRingSlotBytes / 4] = {};
  words[shader::kFeedbackFrame / 4] = static_cast<uint32_t>(frames + 1);
  words[shader::kFeedbackLoopLimit / 4] = fb_loop_limit;
  std::memcpy(fb_ring_cpu + uint64_t{slot} * kRingSlotBytes, words, sizeof words);
  list->CopyBufferRegion(fb, 0, fb_ring.Get(), uint64_t{slot} * kRingSlotBytes, 8);
  b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
  b.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
  list->ResourceBarrier(1, &b);
  if (read) {
    fb_state = Readback::recorded;
    fb_list = list;
    fb_read_at = now;
  }
}

void Bindings::feedback_take() {
  if (fb_state != Readback::in_flight || !present::host_gpu()->done(fb_fence)) return;
  fb_state = Readback::idle;
  const uint8_t* p = nullptr;
  const D3D12_RANGE whole{0, static_cast<SIZE_T>(kReadBytes)};
  if (FAILED(fb_readback->Map(0, &whole, reinterpret_cast<void**>(const_cast<uint8_t**>(&p))))) return;
  ++fb_totals.reads;
  const auto word = [p](uint64_t at) {
    uint32_t v;
    std::memcpy(&v, p + at, 4);
    return v;
  };
  // Texture marks: the frame (plus one) a program last looked each view slot up.
  for (Texture& t : textures) {
    const uint32_t mark = word(kReadMarks + uint64_t{t.view & 0xFFFFu} * 4);
    if (mark == 0) continue;
    const uint64_t frame = mark - 1;
    if (frame > t.last_use && frame <= frames) {
      t.last_use = frame;
      t.written_since_named = false;  // read by a program since its bytes changed
      ++fb_totals.marks;
    }
  }
  // Loop guards: slots whose frame moved on since the last read.
  if (fb_guarded.size() != shader::kFeedbackProgramSlots) fb_guarded.assign(shader::kFeedbackProgramSlots, 0u);
  for (uint32_t s = 0; s < shader::kFeedbackProgramSlots; ++s) {
    const uint32_t f = word(kReadGuarded + uint64_t{s} * 4);
    if (f == fb_guarded[s]) continue;
    fb_guarded[s] = f;
    ++fb_totals.guards;
    if (fb_guard_programs[s]++ == 0) {
      logf("feedback: a loop guard ended program %s (a loop past %u passes) at frame %u", programs_at(s).c_str(),
           fb_loop_limit ? fb_loop_limit : shader::kDefaultLoopLimit, f - 1);
    }
  }
  const D3D12_RANGE none{0, 0};
  fb_readback->Unmap(0, &none);
}

std::string Bindings::feedback_line() const {
  if (!fb_totals.reads) return "feedback: none read yet";
  std::string text = "feedback (" + std::to_string(fb_totals.reads) + " reads): texture marks taken " + std::to_string(fb_totals.marks) +
                     ", loop guards reached " + std::to_string(fb_totals.guards) + " times (reads that saw a new one)";
  if (!fb_guard_programs.empty()) {
    text += ", by program slot (";
    int n = 0;
    for (const auto& [s, count] : fb_guard_programs) {
      if (n++ == 8) {
        text += ", ...";
        break;
      }
      text += (n > 1 ? ", " : "") + std::to_string(s) + " " + std::to_string(count);
    }
    text += ")";
  }
  return text;
}

}  // namespace binding
}  // namespace am::rt::d3d12x
