#include "runtime/present/window.h"

#include <algorithm>
#include <atomic>
#include <mutex>

#include "runtime/log.h"
#include "runtime/process.h"

namespace am::rt::present {
namespace {

constexpr wchar_t kClass[] = L"ProjectAmericasWindow";
constexpr wchar_t kName[] = L"Project Americas";

HWND g_window = nullptr;
constexpr UINT kSetStatus = WM_APP + 1;
std::atomic<bool> g_cursor_hidden{false};
std::mutex g_status_lock;
std::wstring g_status;

// The keys held, from the window's keyboard messages (keys_held). Asked of the system key by key
// (GetAsyncKeyState for 247 keys at each of the input thread's polls, 250 a second) it was 62,000
// system calls a second: 16.7 s of kernel time in the stress flight (run 1218-0532).
std::atomic<uint64_t> g_keys[4];

void note_key(WPARAM w, LPARAM l, bool down) {
  UINT vk = static_cast<UINT>(w);
  const UINT scan = (static_cast<UINT>(l) >> 16) & 0xFF;
  const bool extended = (l >> 24) & 1;
  if (vk == VK_SHIFT) vk = MapVirtualKeyW(scan, MAPVK_VSC_TO_VK_EX);  // left or right, by its scan code
  else if (vk == VK_CONTROL) vk = extended ? VK_RCONTROL : VK_LCONTROL;
  else if (vk == VK_MENU) vk = extended ? VK_RMENU : VK_LMENU;
  if (vk >= 256) return;
  const uint64_t bit = uint64_t{1} << (vk & 63);
  if (down) {
    g_keys[vk >> 6].fetch_or(bit, std::memory_order_relaxed);
  } else {
    g_keys[vk >> 6].fetch_and(~bit, std::memory_order_relaxed);
  }
}

LRESULT CALLBACK window_proc(HWND hwnd, UINT message, WPARAM w, LPARAM l) {
  switch (message) {
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
    case WM_KEYUP:
    case WM_SYSKEYUP:
      note_key(w, l, message == WM_KEYDOWN || message == WM_SYSKEYDOWN);
      return DefWindowProcW(hwnd, message, w, l);
    case WM_KILLFOCUS:
      for (auto& k : g_keys) k.store(0, std::memory_order_relaxed);  // its key-ups go elsewhere
      return DefWindowProcW(hwnd, message, w, l);
    case WM_CLOSE:
      logf("window: closed; ending the run");
      if (TitleProcess* p = process()) p->write_report();
      TerminateProcess(GetCurrentProcess(), 0);
      return 0;
    case kSetStatus: {
      std::wstring text;
      {
        std::lock_guard g(g_status_lock);
        text = g_status;
      }
      SetWindowTextW(hwnd, text.c_str());
      return 0;
    }
    case WM_ERASEBKGND:
      return 1;  // the swap chain covers the client area
    case WM_SETCURSOR:
      if (LOWORD(l) == HTCLIENT && g_cursor_hidden.load(std::memory_order_relaxed)) {
        SetCursor(nullptr);
        return TRUE;
      }
      return DefWindowProcW(hwnd, message, w, l);
    default:
      return DefWindowProcW(hwnd, message, w, l);
  }
}

// A 16:9 client area of about two thirds of the main display's work area, centred.
RECT initial_rect(DWORD style) {
  RECT work{0, 0, 1920, 1080};
  SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
  const LONG work_w = work.right - work.left, work_h = work.bottom - work.top;
  LONG w = std::min<LONG>(work_w * 2 / 3, work_h * 3 / 4 * 16 / 9);
  w = std::max<LONG>(w, 640);
  const LONG h = w * 9 / 16;
  RECT r{0, 0, w, h};
  AdjustWindowRectEx(&r, style, FALSE, 0);
  const LONG outer_w = r.right - r.left, outer_h = r.bottom - r.top;
  const LONG x = work.left + (work_w - outer_w) / 2, y = work.top + (work_h - outer_h) / 2;
  return RECT{x, y, x + outer_w, y + outer_h};
}

struct Start {
  HANDLE ready;
};

DWORD WINAPI window_thread(void* arg) {
  auto* start = static_cast<Start*>(arg);
  SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  SetThreadDescription(GetCurrentThread(), L"Project Americas window");
  WNDCLASSEXW wc{};
  wc.cbSize = sizeof wc;
  wc.lpfnWndProc = &window_proc;
  wc.hInstance = GetModuleHandleW(nullptr);
  wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
  wc.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
  wc.lpszClassName = kClass;
  RegisterClassExW(&wc);
  constexpr DWORD style = WS_OVERLAPPEDWINDOW;
  const RECT r = initial_rect(style);
  g_window = CreateWindowExW(0, kClass, kName, style, r.left, r.top, r.right - r.left, r.bottom - r.top, nullptr,
                             nullptr, wc.hInstance, nullptr);
  if (g_window) {
    ShowWindow(g_window, SW_SHOWNORMAL);
    UpdateWindow(g_window);
    logf("window: %ldx%ld", r.right - r.left, r.bottom - r.top);
  } else {
    logf("window: cannot make one (error %lu)", GetLastError());
  }
  SetEvent(start->ready);
  if (!g_window) return 1;
  MSG m;
  while (GetMessageW(&m, nullptr, 0, 0) > 0) {
    TranslateMessage(&m);
    DispatchMessageW(&m);
  }
  return 0;
}

}  // namespace

HWND game_window() {
  static std::once_flag once;
  std::call_once(once, [] {
    Start start{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    if (HANDLE t = CreateThread(nullptr, 0, &window_thread, &start, 0, nullptr)) {
      WaitForSingleObject(start.ready, INFINITE);
      CloseHandle(t);
    }
    CloseHandle(start.ready);
  });
  return g_window;
}

void set_cursor_hidden(bool hidden) {
  if (g_cursor_hidden.exchange(hidden) == hidden || !g_window) return;
  // The cursor's shape is set again at its next move; nudged now so it changes at once.
  POINT p;
  if (GetCursorPos(&p)) SetCursorPos(p.x, p.y);
}

void keys_held(uint64_t out[4]) {
  for (int k = 0; k < 4; ++k) out[k] = g_keys[k].load(std::memory_order_relaxed);
}

void set_window_status(const std::wstring& status) {
  if (!g_window) return;
  {
    std::lock_guard g(g_status_lock);
    g_status = status.empty() ? std::wstring(kName) : std::wstring(kName) + L" \u2014 " + status;
  }
  // Posted, never sent: the title's frame must not wait on the window's thread.
  PostMessageW(g_window, kSetStatus, 0, 0);
}

}  // namespace am::rt::present
