/*
Copyright (c) 2009-2013 Peter "Corsix" Cawley and Edvin "Lego3" Linge

Permission is hereby granted, free of charge, to any person obtaining a copy of
this software and associated documentation files (the "Software"), to deal in
the Software without restriction, including without limitation the rights to
use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies
of the Software, and to permit persons to whom the Software is furnished to do
so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
*/

#include "th_gfx_soft.h"

#include "config.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <new>
#include <stack>
#include <stdexcept>
#include <vector>

#include "persist_lua.h"
#include "th_gfx.h"
#include "th_gfx_common.h"
#include "th_gfx_font.h"

full_colour_renderer::full_colour_renderer(int iWidth, int iHeight)
    : width(iWidth), height(iHeight) {}

namespace {

constexpr double pi = 3.14159265358979323846;

//! The number of game ticks between jelly the jelly effect activating.
constexpr int jelly_effect_period = 540;

//! The number of game ticks the jelly effect is active for when it runs.
constexpr int jelly_effect_duration = 90;

//! Convert a colour to an equivalent grey scale level.
/*!
    @param iOpacity Opacity of the pixel.
    @param iR Red colour intensity.
    @param iG Green colour intensity.
    @param iB Blue colour intensity.
    @return 32bpp colour pixel in grey scale.
 */
inline uint32_t makeGreyScale(uint8_t iOpacity, uint8_t iR, uint8_t iG,
                              uint8_t iB) {
  // http://en.wikipedia.org/wiki/Grayscale#Converting_color_to_grayscale
  // 0.2126*R + 0.7152*G + 0.0722*B
  // 0.2126 * 65536 = 13932.9536 -> 1393
  // 0.7152 * 65536 = 46871.3472
  // 0.0722 * 65536 =  4731.6992 -> 4732
  // 13933 + 46871 + 4732 = 65536 = 2**16
  uint8_t iGrey =
      static_cast<uint8_t>((13933 * iR + 46871 * iG + 4732 * iB) >> 16);
  return palette::pack_argb(iOpacity, iGrey, iGrey, iGrey);
}

//! Convert a colour by swapping red and blue channel.
/*!
    @param iOpacity Opacity of the pixel.
    @param iR Red colour intensity.
    @param iG Green colour intensity.
    @param iB Blue colour intensity.
    @return 32bpp colour pixel with red and blue swapped.
 */
inline uint32_t makeSwapRedBlue(uint8_t iOpacity, uint8_t iR, uint8_t iG,
                                uint8_t iB) {
  // http://en.wikipedia.org/wiki/Grayscale#Converting_color_to_grayscale
  // The Y factor for red is 0.2126, and for blue 0.0722. This means red is
  // about 3 times stronger than blue. Simple swapping channels will thus
  // distort the balance. This code compensates for that by computing red  =
  // blue * 0.0722 / 0.2126 = blue * 1083 / 3189 blue = red  * 0.2126 / 0.0722
  // = red  * 1063 / 361 (clipped at max blue, 255)
  uint8_t iNewRed = static_cast<uint8_t>(iB * 1083 / 3189);
  int iNewBlue = iR * 1063 / 361;
  if (iNewBlue > 255) iNewBlue = 255;
  return palette::pack_argb(iOpacity, iNewRed, iG,
                            static_cast<uint8_t>(iNewBlue));
}

uint8_t convert_6bit_to_8bit_colour_component(uint8_t colour_component) {
  constexpr uint8_t mask_6bit = 0x3F;
  return static_cast<uint8_t>(std::lround(
      (colour_component & mask_6bit) * static_cast<double>(0xFF) / mask_6bit));
}

//! Get the intersection of two SDL_Rects. The output rect can be a
//  pointer to either of the two input rects.
/*!
    @param a Pointer to first SDL_Rect to be intersected
    @param b Pointer to second SDL_Rect to be intersected
    @param[out] out The intersection of SDL_Rect |a| and |b|.
 */
void intersectRect(const SDL_Rect& a, const SDL_Rect& b, SDL_Rect* out) {
  // The intersection of the rectangles is the higher of the lower bounds and
  // the lower of the higher bounds, clamped to a zero size.
  clip_rect::x_y_type maxX = std::min(a.x + a.w, b.x + b.w);
  clip_rect::x_y_type maxY = std::min(a.y + a.h, b.y + b.h);
  out->x = std::max(a.x, b.x);
  out->y = std::max(a.y, b.y);
  out->w = maxX - out->x;
  out->h = maxY - out->y;

  // Make sure that we clamp the values to 0.
  if (out->w <= 0 || out->h <= 0) {
    out->w = 0;
    out->h = 0;
  }
}

//! Get the enclosing rect of an SDL_Rect scaled by the given scale factor.
//  Scaling the rect is location dependent, as non-integer scale factors
//  require that same size rects be +/-1 pixel different in size depending
//  on location.
/*!
    @param rect Pointer to the SDL_Rect to be scaled.
    @param scale_factor Scale to be applied to the rectangle.
    @param[out] dst_rect Enclosing SDL_Rect of rect scaled by scale_factor.
 */
void getEnclosingScaleRect(const SDL_Rect* rect, double scale_factor,
                           SDL_Rect* dst_rect) {
  if (scale_factor == 1.0) {  // the usual case, without double arithmetic
    *dst_rect = *rect;
    return;
  }
  // When scaling a rect, we use the scaled position of the bottom-right corner
  // to determine the size depending on where on the screen the rect is. Compute
  // width and height first so that we can support when rect == dst_rect.
  int dst_x = static_cast<int>(scale_factor * rect->x);
  int dst_y = static_cast<int>(scale_factor * rect->y);
  dst_rect->w =
      static_cast<int>(ceil(scale_factor * (rect->x + rect->w))) - dst_x;
  dst_rect->h =
      static_cast<int>(ceil(scale_factor * (rect->y + rect->h))) - dst_y;
  dst_rect->x = dst_x;
  dst_rect->y = dst_y;
}

}  // namespace

palette::palette(const uint8_t* pData, size_t iDataLength, bool is8bit) {
  int stride;
  if (iDataLength == 256 * 3) {
    stride = 3;  // RGB
  } else if (iDataLength == 256 * 4) {
    stride = 4;  // RGBA
  } else {
    throw std::runtime_error(
        "Invalid palette data length. Must be 768 or 1024 bytes.");
  }

  for (int i = 0; i < color_count; ++i, pData += stride) {
    uint8_t iR =
        is8bit ? pData[0] : convert_6bit_to_8bit_colour_component(pData[0]);
    uint8_t iG =
        is8bit ? pData[1] : convert_6bit_to_8bit_colour_component(pData[1]);
    uint8_t iB =
        is8bit ? pData[2] : convert_6bit_to_8bit_colour_component(pData[2]);
    uint8_t iA = stride == 4 ? pData[3] : 0xFF;
    uint32_t iColour = pack_argb(iA, iR, iG, iB);
    // Remap magenta to transparent
    if (iColour == pack_argb(0xFF, 0xFF, 0x00, 0xFF))
      iColour = pack_argb(0x00, 0x00, 0x00, 0x00);
    set_argb(i, iColour);
  }
}

bool palette::set_entry(int iEntry, uint8_t iR, uint8_t iG, uint8_t iB) {
  if (iEntry < 0 || iEntry >= color_count) return false;
  uint32_t iColour = pack_argb(0xFF, iR, iG, iB);
  // Remap magenta to transparent
  if (iColour == pack_argb(0xFF, 0xFF, 0x00, 0xFF))
    iColour = pack_argb(0x00, 0x00, 0x00, 0x00);
  set_argb(iEntry, iColour);
  return true;
}

const std::array<argb_colour, palette::color_count>& palette::get_argb_data()
    const {
  return colour_index_to_argb_map;
}

void full_colour_renderer::decode_image(const uint8_t* pImg,
                                        const palette* pPalette,
                                        uint32_t iSpriteFlags) {
  if (width <= 0) {
    throw std::logic_error("width cannot be <= 0 when decoding an image");
  }
  if (height <= 0) {
    throw std::logic_error("height cannot be <= 0 when decoding an image");
  }

  iSpriteFlags &= thdf_alt32_mask;

  const auto& pColours = pPalette->get_argb_data();
  for (;;) {
    uint8_t iType = *pImg++;
    size_t iLength = iType & 63;
    switch (iType >> 6) {
      case 0:  // Fixed fully opaque 32bpp pixels
        while (iLength > 0) {
          uint32_t iColour;
          if (iSpriteFlags == thdf_alt32_blue_red_swap)
            iColour = makeSwapRedBlue(0xFF, pImg[0], pImg[1], pImg[2]);
          else if (iSpriteFlags == thdf_alt32_grey_scale)
            iColour = makeGreyScale(0xFF, pImg[0], pImg[1], pImg[2]);
          else
            iColour = palette::pack_argb(0xFF, pImg[0], pImg[1], pImg[2]);
          push_pixel(iColour);
          pImg += 3;
          iLength--;
        }
        break;

      case 1:  // Fixed partially transparent 32bpp pixels
      {
        uint8_t iOpacity = *pImg++;
        while (iLength > 0) {
          uint32_t iColour;
          if (iSpriteFlags == thdf_alt32_blue_red_swap)
            iColour = makeSwapRedBlue(0xFF, pImg[0], pImg[1], pImg[2]);
          else if (iSpriteFlags == thdf_alt32_grey_scale)
            iColour = makeGreyScale(iOpacity, pImg[0], pImg[1], pImg[2]);
          else
            iColour = palette::pack_argb(iOpacity, pImg[0], pImg[1], pImg[2]);

          push_pixel(iColour);
          pImg += 3;
          iLength--;
        }
        break;
      }

      case 2:  // Fixed fully transparent pixels
      {
        static const uint32_t iTransparent = palette::pack_argb(0, 0, 0, 0);

        while (iLength > 0) {
          push_pixel(iTransparent);
          iLength--;
        }
        break;
      }

      case 3:  // Recolour layer
      {
        uint8_t iTable = *pImg++;
        pImg++;  // Skip reading the opacity for now.
        if (iTable == 0xFF) {
          // Legacy sprite data. Use the palette to recolour the
          // layer. Note that the iOpacity is ignored here.
          while (iLength > 0) {
            push_pixel(pColours[*pImg++]);
            iLength--;
          }
        } else {
          // TODO: Add proper recolour layers, where RGB comes from
          // table 'iTable' at index *pImg (iLength times), and
          // opacity comes from the byte after the iTable byte.
          //
          // For now just draw black pixels, so it won't go unnoticed.
          while (iLength > 0) {
            uint32_t iColour = palette::pack_argb(0xFF, 0, 0, 0);
            push_pixel(iColour);
            iLength--;
          }
        }
        break;
      }
    }

    if (y >= height) break;
  }
  if (y != height || x != 0) {
    throw std::logic_error("Image data does not match given dimensions");
  }
}

full_colour_storing::full_colour_storing(uint32_t* pDest, int iWidth,
                                         int iHeight)
    : full_colour_renderer(iWidth, iHeight) {
  destination = pDest;
}

void full_colour_storing::store_argb(uint32_t pixel) { *destination++ = pixel; }

wx_storing::wx_storing(uint8_t* pRGBData, uint8_t* pAData, int iWidth,
                       int iHeight)
    : full_colour_renderer(iWidth, iHeight) {
  rgb_data = pRGBData;
  alpha_data = pAData;
}

void wx_storing::store_argb(uint32_t pixel) {
  rgb_data[0] = palette::get_red(pixel);
  rgb_data[1] = palette::get_green(pixel);
  rgb_data[2] = palette::get_blue(pixel);
  rgb_data += 3;

  *alpha_data++ = palette::get_alpha(pixel);
}

namespace {

/**
 * Test whether the loaded full colour sprite loads correctly.
 * @param pData Data of the sprite.
 * @param iDataLength Length of the sprite data.
 * @param iWidth Width of the sprite.
 * @param iHeight Height of the sprite.
 * @return Whether the sprite loads correctly (at the end of the sprite, all
 * data is used).
 */
bool testSprite(const uint8_t* pData, size_t iDataLength, int iWidth,
                int iHeight) {
  if (iWidth <= 0 || iHeight <= 0) return true;

  size_t iCount = iWidth * iHeight;
  while (iCount > 0) {
    if (iDataLength < 1) return false;
    iDataLength--;
    uint8_t iType = *pData++;

    size_t iLength = iType & 63;
    switch (iType >> 6) {
      case 0:  // Fixed fully opaque 32bpp pixels
        if (iCount < iLength || iDataLength < iLength * 3) return false;
        iCount -= iLength;
        iDataLength -= iLength * 3;
        pData += iLength * 3;
        break;

      case 1:  // Fixed partially transparent 32bpp pixels
        if (iDataLength < 1) return false;
        iDataLength--;
        pData++;  // Opacity byte.

        if (iCount < iLength || iDataLength < iLength * 3) return false;
        iCount -= iLength;
        iDataLength -= iLength * 3;
        pData += iLength * 3;
        break;

      case 2:  // Fixed fully transparent pixels
        if (iCount < iLength) return false;
        iCount -= iLength;
        break;

      case 3:  // Recolour layer
        if (iDataLength < 2) return false;
        iDataLength -= 2;
        pData += 2;  // Table number, opacity byte.

        if (iCount < iLength || iDataLength < iLength) return false;
        iCount -= iLength;
        iDataLength -= iLength;
        pData += iLength;
        break;
    }
  }
  return iDataLength == 0;
}

}  // namespace

namespace {

/**
 * Get the colour data of pixel \a iPixelNumber (\a iWidth * y + x)
 * @param pImg 32bpp image data.
 * @param iWidth Width of the image.
 * @param iHeight Height of the image.
 * @param pPalette Palette of the image, or \c nullptr.
 * @param iPixelNumber Number of the pixel to retrieve.
 */
uint32_t get32BppPixel(const uint8_t* pImg, int iWidth, int iHeight,
                       const ::palette* pPalette, size_t iPixelNumber) {
  if (iWidth <= 0 || iHeight <= 0 ||
      iPixelNumber >= static_cast<size_t>(iWidth) * iHeight) {
    return palette::pack_argb(0, 0, 0, 0);
  }

  for (;;) {
    uint8_t iType = *pImg++;
    size_t iLength = iType & 63;
    switch (iType >> 6) {
      case 0:  // Fixed fully opaque 32bpp pixels
        if (iPixelNumber >= iLength) {
          pImg += 3 * iLength;
          iPixelNumber -= iLength;
          break;
        }

        while (iLength > 0) {
          if (iPixelNumber == 0)
            return palette::pack_argb(0xFF, pImg[0], pImg[1], pImg[2]);

          iPixelNumber--;
          pImg += 3;
          iLength--;
        }
        break;

      case 1:  // Fixed partially transparent 32bpp pixels
      {
        uint8_t iOpacity = *pImg++;
        if (iPixelNumber >= iLength) {
          pImg += 3 * iLength;
          iPixelNumber -= iLength;
          break;
        }

        while (iLength > 0) {
          if (iPixelNumber == 0)
            return palette::pack_argb(iOpacity, pImg[0], pImg[1], pImg[2]);

          iPixelNumber--;
          pImg += 3;
          iLength--;
        }
        break;
      }

      case 2:  // Fixed fully transparent pixels
      {
        if (iPixelNumber >= iLength) {
          iPixelNumber -= iLength;
          break;
        }

        return palette::pack_argb(0, 0, 0, 0);
      }

      case 3:  // Recolour layer
      {
        uint8_t iTable = *pImg++;
        pImg++;  // Skip reading the opacity for now.
        if (iPixelNumber >= iLength) {
          pImg += iLength;
          iPixelNumber -= iLength;
          break;
        }

        if (iTable == 0xFF && pPalette != nullptr) {
          // Legacy sprite data. Use the palette to recolour the
          // layer. Note that the iOpacity is ignored here.
          return pPalette->get_argb_data()[pImg[iPixelNumber]];
        } else {
          // TODO: Add proper recolour layers, where RGB comes from
          // table 'iTable' at index *pImg (iLength times), and
          // opacity comes from the byte after the iTable byte.
          //
          // For now just draw black pixels, so it won't go unnoticed.
          return palette::pack_argb(0xFF, 0, 0, 0);
        }
      }
    }
  }
}

}  // namespace

// ---------------------------------------------------------------------------
// Software renderer: everything is drawn straight into an RGB565 frame that
// the platform provides (th_soft_frame_begin / th_soft_frame_end). Legacy
// sprites and bitmaps stay 8bpp and are looked up in the palette while
// drawing; full colour images become an SDL_Texture: RGB565 plus alpha.
// ---------------------------------------------------------------------------

//! Bytes of image data held by the renderer (sprites, bitmaps, textures).
extern "C" size_t th_soft_image_bytes = 0;

struct SDL_Texture {
  int w;
  int h;
  uint16_t* rgb;
  uint8_t* a;
};

namespace {

// While a frame is recorded (drawing in bands), what the recorded operations
// point to must stay until they are played back: frees wait until then.
bool frame_recording = false;
std::vector<std::pair<void*, void (*)(void*)>> frees_after_frame;

template <typename T>
void free_array(T* p) {
  if (p == nullptr) return;
  if (frame_recording) {
    frees_after_frame.emplace_back(
        p, [](void* q) { delete[] static_cast<T*>(q); });
  } else {
    delete[] p;
  }
}

void destroy_texture_now(void* q) {
  SDL_Texture* texture = static_cast<SDL_Texture*>(q);
  delete[] texture->rgb;
  delete[] texture->a;
  delete texture;
}

}  // namespace

void SDL_DestroyTexture(SDL_Texture* texture) {
  if (!texture) return;
  th_soft_image_bytes -= static_cast<size_t>(texture->w) * texture->h * 3;
  if (frame_recording) {
    frees_after_frame.emplace_back(texture, destroy_texture_now);
  } else {
    destroy_texture_now(texture);
  }
}

namespace {

constexpr uint32_t no_colour_mod = 0xFFFFFF;

inline uint16_t blend565(uint16_t d, uint16_t s, unsigned a) {
  uint32_t a5 = (a + 4) >> 3;  // 0..32
  uint32_t x = (s | (static_cast<uint32_t>(s) << 16)) & 0x07E0F81Fu;
  uint32_t y = (d | (static_cast<uint32_t>(d) << 16)) & 0x07E0F81Fu;
  y = (y + (((x - y) * a5) >> 5)) & 0x07E0F81Fu;
  return static_cast<uint16_t>(y | (y >> 16));
}

inline uint16_t modulate565(uint16_t c, uint32_t mod) {
  uint32_t r = ((c >> 11) & 31) * ((mod >> 16) & 0xFF) / 255;
  uint32_t g = ((c >> 5) & 63) * ((mod >> 8) & 0xFF) / 255;
  uint32_t b = (c & 31) * (mod & 0xFF) / 255;
  return static_cast<uint16_t>((r << 11) | (g << 5) | b);
}

inline unsigned alpha_mod(uint32_t iFlags) {
  if (iFlags & thdf_alpha_50) return 0x80;
  if (iFlags & thdf_alpha_75) return 0x40;
  return 0xFF;
}

bool intersect(const SDL_Rect& a, const SDL_Rect& b, SDL_Rect* out) {
  int x0 = std::max(a.x, b.x);
  int y0 = std::max(a.y, b.y);
  int x1 = std::min(a.x + a.w, b.x + b.w);
  int y1 = std::min(a.y + a.h, b.y + b.h);
  if (x1 <= x0 || y1 <= y0) return false;
  *out = {x0, y0, x1 - x0, y1 - y0};
  return true;
}

//! Generic blit: pixel(u, v, &colour, &alpha) gives a source pixel of the
//! source rectangle (u, v relative to it). Handles scaling, flipping, the
//! alpha modifier and the colour modifier.
template <typename Pixel>
void blit(uint16_t* fb, int stride, const SDL_Rect& clip, const SDL_Rect& src,
          const SDL_Rect& dst, uint32_t iFlags, uint32_t mod, Pixel pixel) {
  SDL_Rect c;
  if (src.w <= 0 || src.h <= 0 || !intersect(dst, clip, &c)) return;
  const unsigned am = alpha_mod(iFlags);
  const bool flip_h = iFlags & thdf_flip_horizontal;
  const bool flip_v = iFlags & thdf_flip_vertical;
  const uint32_t ustep = (static_cast<uint32_t>(src.w) << 16) / dst.w;
  const uint32_t vstep = (static_cast<uint32_t>(src.h) << 16) / dst.h;
  for (int y = c.y; y < c.y + c.h; ++y) {
    int v = static_cast<int>((static_cast<uint32_t>(y - dst.y) * vstep) >> 16);
    if (v >= src.h) v = src.h - 1;
    if (flip_v) v = src.h - 1 - v;
    uint16_t* out = fb + y * stride;
    for (int x = c.x; x < c.x + c.w; ++x) {
      int u =
          static_cast<int>((static_cast<uint32_t>(x - dst.x) * ustep) >> 16);
      if (u >= src.w) u = src.w - 1;
      if (flip_h) u = src.w - 1 - u;
      uint16_t col;
      unsigned a;
      pixel(u, v, &col, &a);
      if (a == 0) continue;
      if (mod != no_colour_mod) col = modulate565(col, mod);
      if (am != 0xFF) a = (a * am + 127) / 255;
      out[x] = a >= 0xFF ? col : blend565(out[x], col, a);
    }
  }
}

}  // namespace

render_target::render_target(const render_target_creation_params& params)
    : width{params.width}, height{params.height} {
  update(params);
}

render_target::~render_target() = default;

bool render_target::update(const render_target_creation_params& params) {
  width = params.width;
  height = params.height;
  clip = {0, 0, width, height};
  return true;
}

bool render_target::set_scale_factor(double fScale, scaled_items eWhatToScale) {
  scale_bitmaps = false;
  global_scale_factor = 1.0;

  if (fScale <= 0.000) {
    return false;
  } else if (eWhatToScale == scaled_items::all) {
    global_scale_factor = fScale;
    return true;
  } else if (0.999 <= fScale && fScale <= 1.001) {
    return true;
  } else if (eWhatToScale == scaled_items::bitmaps) {
    scale_bitmaps = true;
    bitmap_scale_factor = fScale;
    return true;
  }
  return false;
}

void render_target::set_caption(const char* sCaption) {}

const char* render_target::get_renderer_details() const { return "software"; }

const char* render_target::get_last_error() { return "software renderer"; }

bool render_target::start_frame() {
  frame = pixels = th_soft_frame_begin(width, height, &stride);
  frame_pitch = stride;
  while (!clip_rects.empty()) clip_rects.pop();
  clip = {0, 0, width, height};
  if (!pixels) return true;
  band = th_soft_band_buffer(width, &band_rows);
  recording = band != nullptr && band_rows > 0;
  frame_recording = recording;
  if (recording) {
    ops.clear();
    recorded_points.clear();
    // Each band starts black, as the frame would.
  } else if (!th_soft_frame_clear()) {
    fill_black();
  }
  return true;
}

bool render_target::end_frame() {
  if (!pixels) return false;
  if (blue_filter_active) {
    blend_rect({0, 0, width, height},
               palette::pack_argb(128, 51, 51, 255));
  }
  if (recording) play_back();
  th_soft_frame_end();
  return true;
}

void render_target::record(const draw_op& op) {
  if (op.clip.w <= 0 || op.clip.h <= 0) return;
  ops.push_back(op);
}

// Plays the frame's operations back band by band in the band buffer, and copies
// each band into the frame. The operations draw exactly as they would have into
// the frame, in the same order: only rows outside the band are left out.
void render_target::play_back() {
  recording = false;
  const int bands = (height + band_rows - 1) / band_rows;
  if (static_cast<int>(band_ops.size()) < bands) band_ops.resize(bands);
  for (int b = 0; b < bands; ++b) band_ops[b].clear();
  for (uint32_t i = 0; i < ops.size(); ++i) {
    const SDL_Rect& c = ops[i].clip;
    int b0 = c.y / band_rows, b1 = (c.y + c.h - 1) / band_rows;
    for (int b = b0; b <= b1 && b < bands; ++b) band_ops[b].push_back(i);
  }
  band_count = bands;
  next_band.store(0);
  // The other core takes bands from the same counter. Bands are rows of their
  // own, so the order in which they are drawn does not matter.
  if (!helper) {
    render_target_creation_params p{};
    p.width = width;
    p.height = height;
    helper.reset(new (std::nothrow) render_target(p));
  }
  bool helped = false;
  if (helper) {
    helper->width = width;
    helper->height = height;
    helper->points_owner = this;
    helped = th_soft_band_worker_start(&render_target::play_bands_worker, this);
  }
  play_bands(*this, band, false);
  if (helped) th_soft_band_worker_wait();
  pixels = frame;
  stride = frame_pitch;
  clip = {0, 0, width, height};
  frame_recording = false;
  for (auto& f : frees_after_frame) f.second(f.first);
  frees_after_frame.clear();
}

void render_target::play_bands_worker(void* arg) {
  render_target* self = static_cast<render_target*>(arg);
  self->play_bands(*self->helper, th_soft_band_worker_buffer(), true);
}

void render_target::play_bands(render_target& painter, uint16_t* buf,
                               bool worker) {
  for (int b; buf != nullptr && (b = next_band.fetch_add(1)) < band_count;) {
    const int y0 = b * band_rows;
    const int rows = std::min(band_rows, height - y0);
    // The band as if it were the frame: row y is at pixels + y * stride.
    painter.stride = width;
    painter.pixels = buf - static_cast<ptrdiff_t>(y0) * width;
    std::memset(buf, 0, static_cast<size_t>(rows) * width * sizeof(uint16_t));
    const SDL_Rect band_rect = {0, y0, width, rows};
    for (uint32_t i : band_ops[b]) {
      if (intersect(ops[i].clip, band_rect, &painter.clip)) painter.play(ops[i]);
    }
    // The platform puts the band into the frame (perhaps with DMA, while the
    // next band is drawn in another buffer).
    buf = worker ? th_soft_band_worker_done(buf, y0, rows)
                 : th_soft_band_done(buf, y0, rows);
  }
}

void render_target::play(const draw_op& op) {
  switch (op.type) {
    case draw_op::kind::fill:
      fill_all(static_cast<uint16_t>(op.colour), clip.y, clip.y + clip.h);
      break;
    case draw_op::kind::rect:
      blend_rect(op.dst, op.colour);
      break;
    case draw_op::kind::indexed:
      draw_indexed_at(static_cast<const uint8_t*>(op.data), op.data_width,
                      op.lut, op.alpha, op.remap, op.src, op.dst, op.flags,
                      op.colour, op.row_bounds);
      break;
    case draw_op::kind::texture:
      draw_texture_at(static_cast<const SDL_Texture*>(op.data), op.src, op.dst,
                      op.flags);
      break;
    case draw_op::kind::points: {
      uint16_t col = static_cast<uint16_t>(op.colour);
      unsigned a = op.flags;
      for (uint32_t i = op.first; i < op.first + op.count; ++i) {
        const uint32_t pt = points_owner->recorded_points[i];
        int x = pt & 0xFFFF, y = pt >> 16;
        if (x < clip.x || y < clip.y || x >= clip.x + clip.w ||
            y >= clip.y + clip.h)
          continue;
        uint16_t* p = pixels + y * stride + x;
        *p = a >= 0xFF ? col : blend565(*p, col, a);
      }
      break;
    }
  }
}

bool render_target::fill_black() { return fill_colour(0); }

bool render_target::fill_colour(uint32_t colour) {
  if (!pixels) return false;
  uint16_t c = palette::to_rgb565(colour);
  if (recording) {
    draw_op op{};
    op.type = draw_op::kind::fill;
    op.clip = {0, 0, width, height};
    op.colour = c;
    record(op);
    return true;
  }
  fill_all(c, 0, height);
  return true;
}

// Rows y0 to y1 of the target in one colour, whatever the clip.
void render_target::fill_all(uint16_t c, int y0, int y1) {
  for (int y = y0; y < y1; ++y) {
    uint16_t* row = pixels + y * stride;
    if (c == 0) {
      std::memset(row, 0, width * sizeof(uint16_t));
    } else {
      std::fill(row, row + width, c);
    }
  }
}

void render_target::set_blue_filter_active(bool bActivate) {
  blue_filter_active = bActivate;
}

void render_target::set_window_grab(bool bActivate) {}

void render_target::blend_rect(const SDL_Rect& rc, uint32_t iColour) {
  SDL_Rect c;
  if (!pixels || !intersect(rc, clip, &c)) return;
  if (recording) {
    draw_op op{};
    op.type = draw_op::kind::rect;
    op.clip = c;
    op.dst = rc;
    op.colour = iColour;
    record(op);
    return;
  }
  uint16_t col = palette::to_rgb565(iColour);
  unsigned a = palette::get_alpha(iColour);
  if (a == 0) return;
  for (int y = c.y; y < c.y + c.h; ++y) {
    uint16_t* out = pixels + y * stride + c.x;
    if (a >= 0xFF) {
      std::fill(out, out + c.w, col);
    } else {
      for (int x = 0; x < c.w; ++x) out[x] = blend565(out[x], col, a);
    }
  }
}

bool render_target::fill_rect(uint32_t iColour, int iX, int iY, int iW,
                              int iH) {
  SDL_Rect rcDest = {iX, iY, iW, iH};
  getEnclosingScaleRect(&rcDest, draw_scale(), &rcDest);
  blend_rect(rcDest, iColour);
  return true;
}

render_target::scoped_clip::scoped_clip(render_target* pTarget,
                                        const clip_rect* pRect)
    : target(pTarget) {
  target->push_clip_rect(pRect);
}

render_target::scoped_clip::~scoped_clip() { target->pop_clip_rect(); }

void render_target::push_clip_rect(const clip_rect* pRect) {
  SDL_Rect r;
  getEnclosingScaleRect(pRect, draw_scale(), &r);
  SDL_Rect screen = {0, 0, width, height};
  const SDL_Rect& outer = clip_rects.empty() ? screen : clip_rects.top();
  if (!intersect(r, outer, &r)) r = {0, 0, 0, 0};
  clip_rects.push(r);
  clip = r;
}

void render_target::pop_clip_rect() {
  if (!clip_rects.empty()) clip_rects.pop();
  clip = clip_rects.empty() ? SDL_Rect{0, 0, width, height} : clip_rects.top();
}

int render_target::get_width() const {
  return static_cast<int>(std::ceil(width / draw_scale()));
}

int render_target::get_height() const {
  return static_cast<int>(std::ceil(height / draw_scale()));
}

void render_target::start_nonoverlapping_draws() {}

void render_target::finish_nonoverlapping_draws() {}

void render_target::set_cursor(cursor* pCursor) { game_cursor = pCursor; }

void render_target::set_cursor_position(int iX, int iY) {
  cursor_x = iX;
  cursor_y = iY;
}

bool render_target::take_screenshot(const char* file_path) const {
  if (!pixels) return false;
  FILE* f = std::fopen(file_path, "wb");
  if (!f) return false;
  // 24 bit BMP, bottom-up.
  const int row = (width * 3 + 3) & ~3;
  const uint32_t size = 54 + row * height;
  uint8_t hdr[54] = {'B', 'M'};
  auto put32 = [&](int at, uint32_t v) {
    for (int i = 0; i < 4; ++i) hdr[at + i] = (v >> (8 * i)) & 0xFF;
  };
  put32(2, size);
  put32(10, 54);
  put32(14, 40);
  put32(18, width);
  put32(22, height);
  hdr[26] = 1;
  hdr[28] = 24;
  put32(34, row * height);
  std::fwrite(hdr, 1, 54, f);
  std::vector<uint8_t> line(row, 0);
  for (int y = height - 1; y >= 0; --y) {
    const uint16_t* in = pixels + y * stride;
    for (int x = 0; x < width; ++x) {
      uint16_t c = in[x];
      line[x * 3 + 0] = static_cast<uint8_t>((c & 31) << 3);
      line[x * 3 + 1] = static_cast<uint8_t>(((c >> 5) & 63) << 2);
      line[x * 3 + 2] = static_cast<uint8_t>((c >> 11) << 3);
    }
    std::fwrite(line.data(), 1, row, f);
  }
  std::fclose(f);
  return true;
}

bool render_target::should_scale_bitmaps(double* pFactor) {
  if (!scale_bitmaps) return false;
  if (pFactor) *pFactor = bitmap_scale_factor;
  return true;
}

SDL_Texture* render_target::create_palettized_texture(
    int iWidth, int iHeight, const uint8_t* pPixels, const palette* pPalette,
    uint32_t iSpriteFlags) const {
  std::vector<uint32_t> argb(static_cast<size_t>(iWidth) * iHeight);
  full_colour_storing oRenderer(argb.data(), iWidth, iHeight);
  oRenderer.decode_image(pPixels, pPalette, iSpriteFlags);
  return create_texture(iWidth, iHeight, argb.data());
}

SDL_Texture* render_target::create_texture(int iWidth, int iHeight,
                                           const uint32_t* pPixels) const {
  size_t n = static_cast<size_t>(iWidth) * iHeight;
  SDL_Texture* t = new SDL_Texture{iWidth, iHeight, new uint16_t[n],
                                   new uint8_t[n]};
  th_soft_image_bytes += n * 3;
  for (size_t i = 0; i < n; ++i) {
    t->rgb[i] = palette::to_rgb565(pPixels[i]);
    t->a[i] = palette::get_alpha(pPixels[i]);
  }
  return t;
}

void render_target::draw(SDL_Texture* pTexture, const SDL_Rect* prcSrcRect,
                         const SDL_Rect* prcDstRect, int iFlags) {
  if (!pixels || !pTexture) return;
  SDL_Rect src =
      prcSrcRect ? *prcSrcRect : SDL_Rect{0, 0, pTexture->w, pTexture->h};
  SDL_Rect dst;
  getEnclosingScaleRect(prcDstRect, draw_scale(), &dst);
  if (recording) {
    draw_op op{};
    if (!intersect(dst, clip, &op.clip)) return;
    op.type = draw_op::kind::texture;
    op.src = src;
    op.dst = dst;
    op.flags = static_cast<uint32_t>(iFlags);
    op.data = pTexture;
    record(op);
    return;
  }
  draw_texture_at(pTexture, src, dst, static_cast<uint32_t>(iFlags));
}

void render_target::draw_texture_at(const SDL_Texture* pTexture,
                                    const SDL_Rect& src, const SDL_Rect& dst,
                                    uint32_t iFlags) {
  const uint16_t* rgb = pTexture->rgb;
  const uint8_t* a = pTexture->a;
  const int tw = pTexture->w;
  blit(pixels, stride, clip, src, dst, iFlags, no_colour_mod,
       [&](int u, int v, uint16_t* c, unsigned* al) {
         size_t i = static_cast<size_t>(src.y + v) * tw + src.x + u;
         *c = rgb[i];
         *al = a[i];
       });
}

namespace {

//! One row of 8 bpp pixels onto RGB565, left to right.
template <bool remap>
inline void draw_indexed_run(const uint8_t* in, uint16_t* out, int n,
                             const uint16_t* lut, const uint8_t* alpha,
                             const uint8_t* remap_table) {
  auto put = [&](int i) {
    uint8_t idx = in[i];
    if (remap && idx != 0xFF) idx = remap_table[idx];
    unsigned a = alpha[idx];
    if (a == 0xFF) {
      out[i] = lut[idx];
    } else if (a) {
      out[i] = blend565(out[i], lut[idx], a);
    }
  };
  int i = 0;
  while (i < n && (reinterpret_cast<uintptr_t>(in + i) & 3)) put(i++);
  for (; i + 4 <= n; i += 4) {
    if (*reinterpret_cast<const uint32_t*>(in + i) == 0xFFFFFFFFu) continue;
    put(i);
    put(i + 1);
    put(i + 2);
    put(i + 3);
  }
  while (i < n) put(i++);
}

}  // namespace

void render_target::draw_indexed(const uint8_t* pPixels, int iWidth,
                                 int iHeight, const uint16_t* pLut,
                                 const uint8_t* pAlpha, const uint8_t* pRemap,
                                 const SDL_Rect& rcSrc, const SDL_Rect& rcDst,
                                 uint32_t iFlags, uint32_t iColourMod,
                                 const uint16_t* pRowBounds) {
  if (!pixels || !pPixels) return;
  SDL_Rect dst;
  getEnclosingScaleRect(&rcDst, draw_scale(), &dst);
  if (recording) {
    draw_op op{};
    if (!intersect(dst, clip, &op.clip)) return;
    op.type = draw_op::kind::indexed;
    op.src = rcSrc;
    op.dst = dst;
    op.flags = iFlags;
    op.colour = iColourMod;
    op.data = pPixels;
    op.data_width = iWidth;
    op.lut = pLut;
    op.alpha = pAlpha;
    op.remap = pRemap;
    op.row_bounds = pRowBounds;
    record(op);
    return;
  }
  draw_indexed_at(pPixels, iWidth, pLut, pAlpha, pRemap, rcSrc, dst, iFlags,
                  iColourMod, pRowBounds);
}

void render_target::draw_indexed_at(const uint8_t* pPixels, int iWidth,
                                    const uint16_t* pLut,
                                    const uint8_t* pAlpha,
                                    const uint8_t* pRemap,
                                    const SDL_Rect& rcSrc, const SDL_Rect& dst,
                                    uint32_t iFlags, uint32_t iColourMod,
                                    const uint16_t* pRowBounds) {

  // Fast path: unscaled, not flipped upside down, opaque, no colour change.
  // Rows are drawn between their first and last visible pixel (pRowBounds),
  // and four transparent pixels (0xFF) at a time are skipped.
  if (dst.w == rcSrc.w && dst.h == rcSrc.h &&
      !(iFlags & (thdf_flip_vertical | thdf_alpha_50 | thdf_alpha_75)) &&
      iColourMod == no_colour_mod) {
    SDL_Rect c;
    if (!intersect(dst, clip, &c)) return;
    const bool flip = (iFlags & thdf_flip_horizontal) != 0;
    for (int y = c.y; y < c.y + c.h; ++y) {
      const int sy = rcSrc.y + y - dst.y;
      const uint8_t* row = pPixels + static_cast<size_t>(sy) * iWidth;
      int s0, s1;  // the source columns to draw
      if (!flip) {
        s0 = rcSrc.x + (c.x - dst.x);
      } else {
        s0 = rcSrc.x + rcSrc.w - (c.x - dst.x) - c.w;
      }
      s1 = s0 + c.w;
      if (pRowBounds) {
        s0 = std::max(s0, static_cast<int>(pRowBounds[2 * sy]));
        s1 = std::min(s1, static_cast<int>(pRowBounds[2 * sy + 1]));
        if (s0 >= s1) continue;
      }
      uint16_t* out_row = pixels + y * stride;
      if (!flip) {
        uint16_t* out = out_row + dst.x + (s0 - rcSrc.x);
        if (pRemap) {
          draw_indexed_run<true>(row + s0, out, s1 - s0, pLut, pAlpha, pRemap);
        } else {
          draw_indexed_run<false>(row + s0, out, s1 - s0, pLut, pAlpha, pRemap);
        }
      } else {
        // Source column sx lands on dst.x + rcSrc.x + rcSrc.w - 1 - sx.
        uint16_t* out = out_row + dst.x + rcSrc.x + rcSrc.w - 1 - s0;
        for (int sx = s0; sx < s1; ++sx, --out) {
          uint8_t idx = row[sx];
          if (pRemap && idx != 0xFF) idx = pRemap[idx];
          unsigned a = pAlpha[idx];
          if (a == 0xFF) {
            *out = pLut[idx];
          } else if (a) {
            *out = blend565(*out, pLut[idx], a);
          }
        }
      }
    }
    return;
  }

  blit(pixels, stride, clip, rcSrc, dst, iFlags, iColourMod,
       [&](int u, int v, uint16_t* c, unsigned* al) {
         uint8_t idx =
             pPixels[static_cast<size_t>(rcSrc.y + v) * iWidth + rcSrc.x + u];
         if (pRemap && idx != 0xFF) idx = pRemap[idx];
         *c = pLut[idx];
         *al = pAlpha[idx];
       });
}

void render_target::draw_line(line_sequence* pLine, int iX, int iY) {
  if (!pixels) return;
  uint16_t col =
      palette::to_rgb565(palette::pack_argb(0xFF, pLine->red, pLine->green,
                                            pLine->blue));
  unsigned a = pLine->alpha;
  double scale = draw_scale();
  // Recording: the points, and the rows they are on.
  const uint32_t first = static_cast<uint32_t>(recorded_points.size());
  int min_y = height, max_y = -1;
  auto plot = [&](int x, int y) {
    if (x < clip.x || y < clip.y || x >= clip.x + clip.w ||
        y >= clip.y + clip.h)
      return;
    if (recording) {
      recorded_points.push_back(static_cast<uint32_t>(y) << 16 |
                                static_cast<uint32_t>(x));
      min_y = std::min(min_y, y);
      max_y = std::max(max_y, y);
      return;
    }
    uint16_t* p = pixels + y * stride + x;
    *p = a >= 0xFF ? col : blend565(*p, col, a);
  };
  double lastX = pLine->line_elements[0].x;
  double lastY = pLine->line_elements[0].y;
  for (const line_sequence::line_element& op : pLine->line_elements) {
    if (op.type == line_sequence::line_command::line) {
      for (int i = 0; i < pLine->width; ++i) {
        int adjI = static_cast<int>(i - pLine->width / 2);
        int x0 = static_cast<int>((lastX + iX) * scale);
        int y0 = static_cast<int>((lastY + iY + adjI) * scale);
        int x1 = static_cast<int>((op.x + iX) * scale);
        int y1 = static_cast<int>((op.y + iY + adjI) * scale);
        int dx = std::abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
        int dy = -std::abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
        int err = dx + dy;
        for (;;) {
          plot(x0, y0);
          if (x0 == x1 && y0 == y1) break;
          int e2 = 2 * err;
          if (e2 >= dy) {
            err += dy;
            x0 += sx;
          }
          if (e2 <= dx) {
            err += dx;
            y0 += sy;
          }
        }
      }
    }
    lastX = op.x;
    lastY = op.y;
  }
  if (recording && max_y >= 0) {
    draw_op o{};
    o.type = draw_op::kind::points;
    o.clip = {clip.x, min_y, clip.w, max_y - min_y + 1};
    o.colour = col;
    o.flags = a;
    o.first = first;
    o.count = static_cast<uint32_t>(recorded_points.size()) - first;
    record(o);
  }
}

std::unique_ptr<render_target::scoped_buffer>
render_target::begin_intermediate_drawing(int iX, int iY, int iWidth,
                                          int iHeight) {
  return nullptr;
}

double render_target::draw_scale() const { return global_scale_factor; }

raw_bitmap::~raw_bitmap() {
  if (pixel_data) th_soft_image_bytes -= static_cast<size_t>(width) * height;
  free_array(pixel_data);
  SDL_DestroyTexture(texture);
}

void raw_bitmap::set_palette(const palette* pPalette) {
  bitmap_palette = pPalette;
}

void raw_bitmap::load_from_th_file(const uint8_t* pPixelData,
                                   size_t iPixelDataLength, int iWidth,
                                   render_target* pEventualCanvas,
                                   uint32_t spriteFlags) {
  if (pEventualCanvas == nullptr) {
    throw std::invalid_argument("pEventualCanvas cannot be null");
  }
  if (pixel_data) th_soft_image_bytes -= static_cast<size_t>(width) * height;
  free_array(pixel_data);
  pixel_data = new uint8_t[iPixelDataLength];
  th_soft_image_bytes += iPixelDataLength;
  std::memcpy(pixel_data, pPixelData, iPixelDataLength);
  width = iWidth;
  height = static_cast<int>(iPixelDataLength) / iWidth;
  target = pEventualCanvas;
}

void raw_bitmap::draw(render_target* pCanvas, int iX, int iY) {
  draw(pCanvas, iX, iY, 0, 0, width, height);
}

void raw_bitmap::draw(render_target* pCanvas, int iX, int iY, int iSrcX,
                      int iSrcY, int iWidth, int iHeight) {
  if (pixel_data == nullptr || bitmap_palette == nullptr) return;
  double fScaleFactor;
  if (!pCanvas->should_scale_bitmaps(&fScaleFactor)) fScaleFactor = 1;

  const SDL_Rect rcSrc = {iSrcX, iSrcY, iWidth, iHeight};
  const SDL_Rect rcDest = {iX, iY, static_cast<int>(iWidth * fScaleFactor),
                           static_cast<int>(iHeight * fScaleFactor)};
  pCanvas->draw_indexed(pixel_data, width, height,
                        bitmap_palette->rgb565.data(),
                        bitmap_palette->alpha.data(), nullptr, rcSrc, rcDest,
                        0);
}

sprite_sheet::~sprite_sheet() { _freeSprites(); }

void sprite_sheet::_freeSingleSprite(size_t iNumber) {
  if (iNumber >= sprite_count) return;
  sprite& s = sprites[iNumber];
  SDL_DestroyTexture(s.texture);
  s.texture = nullptr;
  SDL_DestroyTexture(s.alt_texture);
  s.alt_texture = nullptr;
  delete[] s.data;
  s.data = nullptr;
  if (s.indexed) th_soft_image_bytes -= static_cast<size_t>(s.width) * s.height;
  free_array(s.indexed);
  s.indexed = nullptr;
  if (s.row_bounds) th_soft_image_bytes -= static_cast<size_t>(s.height) * 4;
  free_array(s.row_bounds);
  s.row_bounds = nullptr;
}

void sprite_sheet::_freeSprites() {
  for (size_t i = 0; i < sprite_count; ++i) _freeSingleSprite(i);
  delete[] sprites;
  sprites = nullptr;
  sprite_count = 0;
}

void sprite_sheet::set_palette(const ::palette* pPalette) {
  palette = pPalette;
}

bool sprite_sheet::set_sprite_count(size_t iCount, render_target* pCanvas) {
  _freeSprites();
  if (pCanvas == nullptr) return false;
  target = pCanvas;

  sprite_count = iCount;
  sprites = new (std::nothrow) sprite[sprite_count];
  if (sprites == nullptr) {
    sprite_count = 0;
    return false;
  }
  for (size_t i = 0; i < sprite_count; i++) {
    sprite& spr = sprites[i];
    spr.texture = nullptr;
    spr.alt_texture = nullptr;
    spr.data = nullptr;
    spr.indexed = nullptr;
    spr.row_bounds = nullptr;
    spr.alt_palette_map = nullptr;
    spr.sprite_flags = thdf_alt32_plain;
    spr.width = 0;
    spr.height = 0;
  }
  return true;
}

//! Sprite structure in the table file.
struct th_sprite_properties {
  static constexpr size_t size = 6;

  explicit th_sprite_properties(const uint8_t* pData)
      : position{bytes_to_uint32_le(pData)},
        width{pData[4]},
        height{pData[5]} {}

  uint32_t position;
  uint8_t width;
  uint8_t height;
};

bool sprite_sheet::load_from_th_file(const uint8_t* pTableData,
                                     size_t iTableDataLength,
                                     const uint8_t* pChunkData,
                                     size_t iChunkDataLength,
                                     bool bComplexChunks,
                                     render_target* pCanvas) {
  _freeSprites();
  if (pCanvas == nullptr) return false;

  size_t iCount = iTableDataLength / th_sprite_properties::size;
  if (!set_sprite_count(iCount, pCanvas)) return false;

  std::vector<uint8_t> pData;
  for (size_t i = 0; i < sprite_count; ++i) {
    sprite* pSprite = sprites + i;
    const th_sprite_properties thSprite(pTableData +
                                        i * th_sprite_properties::size);
    pSprite->width = thSprite.width;
    pSprite->height = thSprite.height;
    if (pSprite->width == 0 || pSprite->height == 0) continue;

    size_t n = static_cast<size_t>(pSprite->width) * pSprite->height;
    pData.assign(n, 0);
    chunk_renderer oRenderer(pSprite->width, pSprite->height, pData.begin());
    int iDataLen = static_cast<int>(iChunkDataLength) -
                   static_cast<int>(thSprite.position);
    if (iDataLen < 0) iDataLen = 0;
    oRenderer.decode_chunks(pChunkData + thSprite.position, iDataLen,
                            bComplexChunks);
    pSprite->indexed = new uint8_t[n];
    th_soft_image_bytes += n;
    std::memcpy(pSprite->indexed, pData.data(), n);
    // Each row's first visible column and the one past its last (0xFF is
    // transparent), so drawing can skip the empty ends.
    pSprite->row_bounds = new uint16_t[2 * pSprite->height];
    th_soft_image_bytes += static_cast<size_t>(pSprite->height) * 4;
    for (int y = 0; y < pSprite->height; ++y) {
      const uint8_t* r = pData.data() + static_cast<size_t>(y) * pSprite->width;
      int lo = 0, hi = pSprite->width;
      while (lo < hi && r[lo] == 0xFF) ++lo;
      while (hi > lo && r[hi - 1] == 0xFF) --hi;
      pSprite->row_bounds[2 * y] = static_cast<uint16_t>(lo);
      pSprite->row_bounds[2 * y + 1] = static_cast<uint16_t>(hi);
    }
  }
  return true;
}

bool sprite_sheet::set_sprite_data(size_t iSprite, const uint8_t* pData,
                                   bool bTakeData, size_t iDataLength,
                                   int iWidth, int iHeight) {
  if (iSprite >= sprite_count) return false;

  if (!testSprite(pData, iDataLength, iWidth, iHeight)) {
    std::printf("Sprite number %zu has a bad encoding, skipping", iSprite);
    return false;
  }

  _freeSingleSprite(iSprite);
  sprite* pSprite = sprites + iSprite;
  if (bTakeData) {
    pSprite->data = pData;
  } else {
    uint8_t* pNewData = new (std::nothrow) uint8_t[iDataLength];
    if (pNewData == nullptr) return false;
    std::memcpy(pNewData, pData, iDataLength);
    pSprite->data = pNewData;
  }
  pSprite->width = iWidth;
  pSprite->height = iHeight;
  return true;
}

void sprite_sheet::set_sprite_alt_palette_map(size_t iSprite,
                                              const uint8_t* pMap,
                                              uint32_t iAlt32) {
  if (iSprite >= sprite_count) return;
  sprite* pSprite = sprites + iSprite;
  if (pSprite->alt_palette_map != pMap) {
    pSprite->alt_palette_map = pMap;
    pSprite->sprite_flags = iAlt32;
    SDL_DestroyTexture(pSprite->alt_texture);
    pSprite->alt_texture = nullptr;
  }
}

size_t sprite_sheet::get_sprite_count() const { return sprite_count; }

bool sprite_sheet::get_sprite_size(size_t iSprite, int* pWidth,
                                   int* pHeight) const {
  if (iSprite >= sprite_count) return false;
  if (pWidth != nullptr) *pWidth = sprites[iSprite].width;
  if (pHeight != nullptr) *pHeight = sprites[iSprite].height;
  return true;
}

void sprite_sheet::get_sprite_size_unchecked(size_t iSprite, int* pWidth,
                                             int* pHeight) const {
  *pWidth = sprites[iSprite].width;
  *pHeight = sprites[iSprite].height;
}

bool sprite_sheet::get_sprite_average_colour(size_t iSprite,
                                             argb_colour* pColour) const {
  if (iSprite >= sprite_count || palette == nullptr) return false;
  const sprite* pSprite = sprites + iSprite;
  if (pSprite->indexed == nullptr) return false;
  int iCountTotal = 0;
  int iUsageCounts[256] = {0};
  for (long i = 0; i < pSprite->width * pSprite->height; ++i) {
    uint8_t cPalIndex = pSprite->indexed[i];
    uint32_t iColour = palette->get_argb_data()[cPalIndex];
    if ((iColour >> 24) == 0) continue;
    const double gamma = 2.2;
    double linR = std::pow(palette::get_red(iColour) / 255.0, gamma);
    double linG = std::pow(palette::get_green(iColour) / 255.0, gamma);
    double linB = std::pow(palette::get_blue(iColour) / 255.0, gamma);
    double Y = 0.2126 * linR + 0.7152 * linG + 0.0722 * linB;
    double L = std::min(100.0, std::max(0.0, 116 * std::cbrt(Y) - 16));
    uint8_t cIntensity = static_cast<uint8_t>(L / 100 * 255.0);
    int iScore = 1 + std::max(0, 3 - ((255 - cIntensity) / 32)) +
                 std::max(0, 3 - (cIntensity / 32));
    iUsageCounts[cPalIndex] += iScore;
    iCountTotal += iScore;
  }
  if (iCountTotal == 0) return false;
  int iHighestCountIndex = 0;
  for (int i = 0; i < 256; ++i) {
    if (iUsageCounts[i] > iUsageCounts[iHighestCountIndex])
      iHighestCountIndex = i;
  }
  *pColour = palette->get_argb_data()[iHighestCountIndex];
  return true;
}

bool sprite_sheet::is_sprite_visible(size_t iSprite) const {
  if (iSprite >= sprite_count) return false;
  const sprite* pSprite = sprites + iSprite;
  size_t n = static_cast<size_t>(pSprite->width) * pSprite->height;
  if (pSprite->indexed) {
    if (palette == nullptr) return false;
    for (size_t i = 0; i < n; ++i) {
      if (palette->alpha[pSprite->indexed[i]] != 0) return true;
    }
    return false;
  }
  for (size_t i = 0; i < n; ++i) {
    if (palette::get_alpha(get32BppPixel(pSprite->data, pSprite->width,
                                         pSprite->height, palette, i)) != 0)
      return true;
  }
  return false;
}

void sprite_sheet::draw_sprite(render_target* pCanvas, size_t iSprite, int iX,
                               int iY, uint32_t iFlags, size_t effect_ticks,
                               animation_effect effect, int scale_factor) {
  if (iSprite >= sprite_count || pCanvas == nullptr || pCanvas != target)
    return;
  sprite& spr = sprites[iSprite];
  if (spr.width == 0 || spr.height == 0) return;

  SDL_Texture* pTexture = nullptr;
  if (spr.indexed) {
    if (palette == nullptr) return;
  } else {
    if (spr.data == nullptr) return;
    pTexture = spr.texture;
    if (!pTexture) {
      uint32_t iSprFlags =
          (spr.sprite_flags & ~thdf_alt32_mask) | thdf_alt32_plain;
      pTexture = spr.texture = target->create_palettized_texture(
          spr.width, spr.height, spr.data, palette, iSprFlags);
    }
    if (iFlags & thdf_alt_palette) {
      pTexture = spr.alt_texture ? spr.alt_texture : _makeAltBitmap(&spr);
      if (!pTexture) return;
    }
  }

  uint32_t colour_mod = no_colour_mod;
  if (effect == animation_effect::glowing) {
    int currentVariation = static_cast<int>(
        sin(static_cast<double>(effect_ticks % 15) / 15.0 * 2 * pi) * 50);
    colour_mod = static_cast<uint32_t>(205 + currentVariation) << 8;
  }

  const uint8_t* remap =
      (iFlags & thdf_alt_palette) ? spr.alt_palette_map : nullptr;
  auto emit = [&](const SDL_Rect& rcSrc, const SDL_Rect& rcDest) {
    if (spr.indexed) {
      pCanvas->draw_indexed(spr.indexed, spr.width, spr.height,
                            palette->rgb565.data(), palette->alpha.data(),
                            remap, rcSrc, rcDest, iFlags, colour_mod,
                            spr.row_bounds);
    } else if (colour_mod == no_colour_mod) {
      pCanvas->draw(pTexture, &rcSrc, &rcDest, iFlags);
    } else {
      // A tinted full colour sprite: rare, draw it untinted.
      pCanvas->draw(pTexture, &rcSrc, &rcDest, iFlags);
    }
  };

  if (effect == animation_effect::jelly &&
      effect_ticks % jelly_effect_period < jelly_effect_duration) {
    int jelly_tick = static_cast<int>(effect_ticks % jelly_effect_period);
    int y1 = 0;
    int x_offset = 0;
    int scale =
        std::min(jelly_tick, std::min(jelly_effect_duration - jelly_tick, 2));
    for (int y2 = 0; y2 <= spr.height; y2++) {
      int offset = static_cast<int>(
          sin((y2 / 16.0 + static_cast<double>(effect_ticks % 50) / 50) * 2 *
              pi) *
          scale);
      if (x_offset != offset || y2 == spr.height) {
        if (y2 > y1) {
          SDL_Rect rcSrc = {0, y1, spr.width, y2 - y1};
          SDL_Rect rcDest = {iX + x_offset, iY + y1, spr.width * scale_factor,
                             (y2 - y1) * scale_factor};
          emit(rcSrc, rcDest);
        }
        y1 = y2;
        x_offset = offset;
      }
    }
  } else {
    SDL_Rect rcSrc = {0, 0, spr.width, spr.height};
    SDL_Rect rcDest = {iX, iY, spr.width * scale_factor,
                       spr.height * scale_factor};
    emit(rcSrc, rcDest);
  }
}

void sprite_sheet::wx_draw_sprite(size_t iSprite, uint8_t* pRGBData,
                                  uint8_t* pAData) {
  if (iSprite >= sprite_count || pRGBData == nullptr || pAData == nullptr)
    return;
  sprite* pSprite = sprites + iSprite;
  if (pSprite->indexed) {
    if (palette == nullptr) return;
    size_t n = static_cast<size_t>(pSprite->width) * pSprite->height;
    for (size_t i = 0; i < n; ++i) {
      argb_colour c = palette->get_argb_data()[pSprite->indexed[i]];
      pRGBData[i * 3 + 0] = palette::get_red(c);
      pRGBData[i * 3 + 1] = palette::get_green(c);
      pRGBData[i * 3 + 2] = palette::get_blue(c);
      pAData[i] = palette::get_alpha(c);
    }
    return;
  }
  wx_storing oRenderer(pRGBData, pAData, pSprite->width, pSprite->height);
  oRenderer.decode_image(pSprite->data, palette, pSprite->sprite_flags);
}

SDL_Texture* sprite_sheet::_makeAltBitmap(sprite* pSprite) {
  if (!pSprite->alt_palette_map) {
    uint32_t iSprFlags =
        (pSprite->sprite_flags & ~thdf_alt32_mask) | thdf_alt32_plain;
    pSprite->alt_texture = target->create_palettized_texture(
        pSprite->width, pSprite->height, pSprite->data, palette, iSprFlags);
  } else if (!palette) {
    pSprite->alt_texture = target->create_palettized_texture(
        pSprite->width, pSprite->height, pSprite->data, palette,
        pSprite->sprite_flags);
  } else {
    const auto& argb_data = palette->get_argb_data();
    ::palette oPalette;
    for (int iColour = 0; iColour < 255; iColour++) {
      oPalette.set_argb(iColour, argb_data[pSprite->alt_palette_map[iColour]]);
    }
    oPalette.set_argb(255, argb_data[255]);
    pSprite->alt_texture = target->create_palettized_texture(
        pSprite->width, pSprite->height, pSprite->data, &oPalette,
        pSprite->sprite_flags);
  }
  return pSprite->alt_texture;
}

bool sprite_sheet::hit_test_sprite(size_t iSprite, int iX, int iY,
                                   uint32_t iFlags) const {
  if (iX < 0 || iY < 0 || iSprite >= sprite_count) return false;
  const sprite& spr = sprites[iSprite];
  int iWidth = spr.width;
  int iHeight = spr.height;
  if (iX >= iWidth || iY >= iHeight) return false;
  if (iFlags & thdf_flip_horizontal) iX = iWidth - iX - 1;
  if (iFlags & thdf_flip_vertical) iY = iHeight - iY - 1;

  if (spr.indexed) {
    uint8_t idx = spr.indexed[iY * iWidth + iX];
    return palette ? palette->alpha[idx] != 0 : idx != 0xFF;
  }
  uint32_t iCol =
      get32BppPixel(spr.data, iWidth, iHeight, palette, iY * iWidth + iX);
  return palette::get_alpha(iCol) != 0;
}

namespace {
const cursor* cursor_in_use = nullptr;
}  // namespace

cursor::~cursor() {
  if (cursor_in_use == this) {
    th_soft_cursor_set(nullptr, nullptr, 0, 0, 0, 0);
    cursor_in_use = nullptr;
  }
}

bool cursor::create_from_sprite(sprite_sheet* pSheet, size_t iSprite,
                                int iHotspotX, int iHotspotY) {
  if (pSheet == nullptr || iSprite >= pSheet->sprite_count ||
      pSheet->palette == nullptr) {
    return false;
  }
  const sprite_sheet::sprite& spr = pSheet->sprites[iSprite];
  if (spr.indexed == nullptr || spr.width <= 0 || spr.height <= 0) {
    return false;
  }
  // The platform must be able to draw it; else Lua draws the sprite.
  if (!th_soft_cursor_supported()) return false;
  size_t n = static_cast<size_t>(spr.width) * spr.height;
  pixels.resize(n);
  alpha.resize(n);
  for (size_t i = 0; i < n; ++i) {
    uint8_t idx = spr.indexed[i];
    pixels[i] = pSheet->palette->rgb565[idx];
    alpha[i] = pSheet->palette->alpha[idx];
  }
  width = spr.width;
  height = spr.height;
  hotspot_x = iHotspotX;
  hotspot_y = iHotspotY;
  sheet = pSheet;
  sprite_index = iSprite;
  return true;
}

void cursor::use(render_target* pTarget) {
  cursor_in_use = this;
  th_soft_cursor_set(pixels.data(), alpha.data(), width, height, hotspot_x,
                     hotspot_y);
}

bool cursor::set_position(render_target* pTarget, int iX, int iY) {
  // The pointer has moved (not: move it). The platform already draws it
  // where the mouse is, so no new frame is needed.
  return false;
}

void cursor::draw(render_target* pCanvas, int iX, int iY) {
  if (sheet != nullptr) {
    sheet->draw_sprite(pCanvas, sprite_index, iX - hotspot_x, iY - hotspot_y,
                       0);
  }
}


line_sequence::line_sequence() { move_to(0.0, 0.0); }

void line_sequence::move_to(double fX, double fY) {
  line_elements.emplace_back(line_command::move, fX, fY);
}

void line_sequence::line_to(double fX, double fY) {
  line_elements.emplace_back(line_command::line, fX, fY);
}

void line_sequence::set_width(double pLineWidth) { width = pLineWidth; }

void line_sequence::set_colour(uint8_t iR, uint8_t iG, uint8_t iB, uint8_t iA) {
  red = iR;
  green = iG;
  blue = iB;
  alpha = iA;
}

void line_sequence::draw(render_target* pCanvas, int iX, int iY) {
  pCanvas->draw_line(this, iX, iY);
}

void line_sequence::persist(lua_persist_writer* pWriter) const {
  pWriter->write_uint(static_cast<uint32_t>(red));
  pWriter->write_uint(static_cast<uint32_t>(green));
  pWriter->write_uint(static_cast<uint32_t>(blue));
  pWriter->write_uint(static_cast<uint32_t>(alpha));
  pWriter->write_float<double>(width);

  uint32_t numOps = static_cast<uint32_t>(line_elements.size());
  pWriter->write_uint(numOps);

  for (const line_element& op : line_elements) {
    pWriter->write_uint(static_cast<uint32_t>(op.type));
    pWriter->write_float<double>(op.x);
    pWriter->write_float<double>(op.y);
  }
}

void line_sequence::depersist(lua_persist_reader* pReader) {
  pReader->read_uint(red);
  pReader->read_uint(green);
  pReader->read_uint(blue);
  pReader->read_uint(alpha);
  pReader->read_float(width);

  uint32_t numOps = 0;
  pReader->read_uint(numOps);

  for (uint32_t i = 0; i < numOps; i++) {
    // Initialize to invalid in case the read fails.
    uint32_t type_val = std::numeric_limits<uint32_t>::max();
    double fX = std::nan("");
    double fY = std::nan("");
    pReader->read_uint(type_val);
    pReader->read_float(fX);
    pReader->read_float(fY);

    if (std::isnan(fX) || std::isnan(fY)) {
      return;
    }

    if (type_val == static_cast<uint32_t>(line_command::move)) {
      move_to(fX, fY);
    } else if (type_val == static_cast<uint32_t>(line_command::line)) {
      line_to(fX, fY);
    }
  }
}

#ifndef CORSIX_TH_NO_FREETYPE

bool freetype_font::is_monochrome() const { return false; }

void freetype_font::free_texture(cached_text* pCacheEntry) const {
  if (pCacheEntry->texture != nullptr) {
    SDL_DestroyTexture(pCacheEntry->texture);
    pCacheEntry->texture = nullptr;
  }
}

void freetype_font::make_texture(const render_target* pEventualCanvas,
                                 cached_text* pCacheEntry) const {
  std::vector<argb_colour> pPixels(pCacheEntry->width * pCacheEntry->height, 0);
  auto outIter = pPixels.begin();

  if (shadow_opts.enabled) {
    // When drawing a shadow we need to draw the text twice, first the shadow
    // then the text itself. The top left corner of the text area is fixed so
    // when the shadow is above or to the left of the text we need to offset the
    // text itself down or right, otherwise we offset the shadow text.
    copy_pixel_data(pCacheEntry, shadow_opts.color,
                    std::max(shadow_opts.offset_x, 0),
                    std::max(shadow_opts.offset_y, 0), outIter);
    outIter = pPixels.begin();
    copy_pixel_data(pCacheEntry, font_color, std::max(-shadow_opts.offset_x, 0),
                    std::max(-shadow_opts.offset_y, 0), outIter);
  } else {
    copy_pixel_data(pCacheEntry, font_color, 0, 0, outIter);
  }

  pCacheEntry->texture = pEventualCanvas->create_texture(
      pCacheEntry->width, pCacheEntry->height, pPixels.data());
}

void freetype_font::copy_pixel_data(
    const cached_text* cacheEntry, const argb_colour color, const int offsetX,
    const int offsetY, std::vector<argb_colour>::iterator outIter) {
  const uint32_t colorBase = color & 0xFFFFFF;
  const uint32_t alphaBase = (color >> 24) & 0xFF;

  const uint8_t* inData = cacheEntry->data;

  for (int iY = 0; iY < cacheEntry->height; ++iY) {
    for (int iX = 0; iX < cacheEntry->width; ++iX) {
      if (const int inIndex =
              (iY - offsetY) * cacheEntry->width + (iX - offsetX);
          inIndex >= 0 && inIndex < cacheEntry->width * cacheEntry->height &&
          inData[inIndex]) {
        *outIter = (inData[inIndex] * alphaBase / 255) << 24 | colorBase;
      }
      ++outIter;
    }
  }
}

void freetype_font::draw_texture(render_target* pCanvas,
                                 cached_text* pCacheEntry, int iX,
                                 int iY) const {
  if (pCacheEntry->texture == nullptr) return;

  SDL_Rect rcDest = {iX, iY, pCacheEntry->width, pCacheEntry->height};
  pCanvas->draw(pCacheEntry->texture, nullptr, &rcDest, 0);
}

#endif  // CORSIX_TH_NO_FREETYPE
