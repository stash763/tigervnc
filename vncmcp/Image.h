/* Copyright (C) 2025 TigerVNC contributors
 *
 *  This is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 *
 *  This software is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with this software; if not, write to the Free Software
 *  Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA  02111-1307,
 *  USA.
 */

#ifndef VNCMCP_IMAGE_H
#define VNCMCP_IMAGE_H

#include <stdint.h>

#include <string>
#include <vector>

namespace vncmcp {

// A plain 24 bit RGB image. This is the currency the whole server trades in:
// framebuffers are converted to it once per snapshot and everything from the
// PNG encoder to the template matcher works on it directly.
struct Image {
  Image() : width(0), height(0) {}
  Image(int w, int h) : width(w), height(h), pixels((size_t)w * h * 3) {}

  void reset(int w, int h) {
    width = w;
    height = h;
    pixels.resize((size_t)w * h * 3);
  }

  bool empty() const { return (width <= 0) || (height <= 0); }

  const uint8_t* at(int x, int y) const {
    return &pixels[((size_t)y * width + x) * 3];
  }
  uint8_t* at(int x, int y) {
    return &pixels[((size_t)y * width + x) * 3];
  }

  int width;
  int height;
  std::vector<uint8_t> pixels;
};

enum ImageFormat {
  ImageFormatPNG,
  ImageFormatJPEG
};

// Encodes an image. JPEG is lossy and much smaller, which matters because
// screenshots dominate the token usage of a test session.
std::string encodeImage(const Image& image, ImageFormat format,
                        int quality = -1);

// Decodes a PNG or JPEG from memory. The format is sniffed from the data.
bool decodeImage(const void* data, size_t length, Image* out,
                 std::string* error);
bool decodeImage(const std::string& data, Image* out, std::string* error);

// Copies out a rectangle of an image. Anything outside |src| is left out rather
// than padded, and a rectangle that does not overlap the image at all comes back
// empty. Used to scale only the part of a desktop a viewer can see.
Image cropImage(const Image& src, int x, int y, int width, int height);

// Resizes an image, area averaged when shrinking and interpolated when
// enlarging, used by the monitor window and by scaled screenshots.
//
// Nothing here needs an image library: dropping whole rows and columns, which
// is what nearest neighbour does, loses the stems of small text and makes a
// remote desktop unreadable, and that is the one thing a screenshot has to be.
Image scaleImage(const Image& src, int width, int height);

// Result of a template search.
struct Match {
  // Top left corner of the matching area
  int x;
  int y;
  // Fraction of pixels that matched within the requested tolerance
  double score;
};

// Finds every occurrence of |needle| inside |haystack|.
//
// Matching is a plain exhaustive search, but each candidate position is first
// screened using a handful of sampled rows so that the common case of a
// missing template costs very little. |tolerance| is the maximum per channel
// difference that still counts as a match, and |threshold| is the fraction of
// pixels that have to match for the position to be reported.
std::vector<Match> findTemplate(const Image& haystack, const Image& needle,
                                int tolerance, double threshold,
                                int maxResults);

// Number of pixels where the two images differ by more than |tolerance|,
// along with the bounding box of the differences.
struct DiffResult {
  int changedPixels;
  bool empty() const { return changedPixels == 0; }
  int x;
  int y;
  int width;
  int height;
};

DiffResult compareImages(const Image& a, const Image& b, int tolerance);

}

#endif
