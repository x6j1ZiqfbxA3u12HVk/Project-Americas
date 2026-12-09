#pragma once

// Shows the title's presented images in the game window, through the host's D3D12 (host_gpu.h):
// a flip-model swap chain, scaled to the window by DXGI.
//
// One image over the whole display (a Series X title's one plane) is copied: GPU to GPU when it
// lives on the GPU (a render target the back end draws into), else from the title's memory
// through an upload buffer; the swap chain is the image's size.
//
// Several (a Series S title presents its picture and, in front, a HUD plane with the loading
// screens and the interface) are put together as the console's display hardware does (SDK page
// hardware-overlays): each, in order (plane 0 the background, plane 1 the HUD in front), scaled
// from its source rectangle into its destination rectangle, its colours premultiplied by alpha
// (out = plane + (1 - plane alpha) * what is behind), over black. The swap chain is the size at
// which the largest plane is shown 1:1.

#include <windows.h>
#include <d3d12.h>
#include <dxgiformat.h>

#include <cstdint>
#include <vector>

namespace am::rt::present {

// One presented image. `gpu` set: a host resource, in the COMMON state between command lists.
// Else `memory`: rows of `row_pitch` bytes in the title's memory.
struct Image {
  ID3D12Resource* gpu = nullptr;
  const uint8_t* memory = nullptr;
  uint32_t left = 0, top = 0;  // the region shown, in the resource
  uint32_t width = 0, height = 0;
  uint32_t row_pitch = 0;
  uint32_t format = 0;       // the resource's DXGI format
  uint32_t color_space = 0;  // DXGI_COLOR_SPACE_TYPE, as the title gives it
  // Where on the display, as parts of it (left, top, right, bottom; D3D12XBOX_VIEW_RECT).
  float dest[4] = {0.0f, 0.0f, 1.0f, 1.0f};
};

// The swap chain format an image of `format` is shown in (DXGI_FORMAT_UNKNOWN: none).
DXGI_FORMAT swap_chain_format(uint32_t format);
// Bytes per pixel of the formats the swap chain takes (0 for others).
uint32_t swap_chain_pixel_bytes(DXGI_FORMAT format);

class Presenter {
 public:
  explicit Presenter(HWND window);
  ~Presenter();
  Presenter(const Presenter&) = delete;
  Presenter& operator=(const Presenter&) = delete;

  // Shows `image`. With `capture`, also returns the swap chain buffer's bytes as shown (rows of
  // width * pixel bytes, shown_size; tests). False when it could not be shown.
  bool present(const Image& image, std::vector<uint8_t>* capture = nullptr);
  // Shows `count` images, back to front (the planes of one present).
  bool present(const Image* images, uint32_t count, std::vector<uint8_t>* capture = nullptr);
  // The swap chain's size: what the last present showed.
  void shown_size(uint32_t* width, uint32_t* height) const;
  bool usable() const;  // false when the host has no D3D12 device

 private:
  struct State;
  State* s_;
};

}  // namespace am::rt::present
