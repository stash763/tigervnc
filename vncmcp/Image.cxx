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

#ifdef HAVE_CONFIG_H
#include <config.h>
#endif

#include <algorithm>
#include <cmath>
#include <cstring>
#include <setjmp.h>
#include <stdexcept>
#include <stdlib.h>

extern "C" {
#include <png.h>
#include <jpeglib.h>
}

#include <core/string.h>

#include "Image.h"

using namespace vncmcp;

/* ------------------------------------------------------------------ *
 * PNG                                                                *
 * ------------------------------------------------------------------ */

namespace {

struct MemSink {
  std::string* out;
};

void pngWriteToMemory(png_structp png, png_bytep data, png_size_t length)
{
  MemSink* sink = (MemSink*)png_get_io_ptr(png);
  sink->out->append((const char*)data, length);
}

void pngFlushToMemory(png_structp)
{
  // Nothing to do, we are appending to a string
}

struct PngError {
  jmp_buf jump;
  std::string message;
};

void pngError(png_structp png, png_const_charp message)
{
  PngError* err = (PngError*)png_get_error_ptr(png);
  err->message = message;
  longjmp(err->jump, 1);
}

void pngWarning(png_structp, png_const_charp)
{
  // Anything worth reporting will show up as an error as well
}

std::string encodePng(const Image& image)
{
  std::string out;

  if (image.empty())
    throw std::runtime_error("Cannot encode an empty image");

  PngError err;

  png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING,
                                           &err, pngError, pngWarning);
  if (png == nullptr)
    throw std::runtime_error("Failed to create PNG write structure");

  if (setjmp(err.jump)) {
    png_destroy_write_struct(&png, nullptr);
    throw std::runtime_error(err.message.empty() ?
                             "PNG encoding failed" : err.message);
  }

  png_infop info = png_create_info_struct(png);
  if (info == nullptr) {
    png_destroy_write_struct(&png, nullptr);
    throw std::runtime_error("Failed to create PNG info structure");
  }

  MemSink sink = { &out };
  png_set_write_fn(png, &sink, pngWriteToMemory, pngFlushToMemory);

  png_set_IHDR(png, info, image.width, image.height, 8,
               PNG_COLOR_TYPE_RGB, PNG_INTERLACE_NONE,
               PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
  png_write_info(png, info);

  std::vector<png_bytep> rows(image.height);
  for (int y = 0; y < image.height; y++)
    rows[y] = (png_bytep)&image.pixels[(size_t)y * image.width * 3];

  png_write_image(png, &rows[0]);
  png_write_end(png, info);

  png_destroy_write_struct(&png, &info);

  return out;
}

/* ------------------------------------------------------------------ *
 * JPEG                                                               *
 * ------------------------------------------------------------------ */

struct JpegError {
  struct jpeg_error_mgr pub;
  jmp_buf jump;
  std::string message;
};

void jpegError(j_common_ptr cinfo)
{
  JpegError* err = (JpegError*)cinfo->err;
  char buffer[JMSG_LENGTH_MAX];
  (*cinfo->err->format_message)(cinfo, buffer);
  err->message = buffer;
  longjmp(err->jump, 1);
}

std::string encodeJpeg(const Image& image, int quality)
{
  if (image.empty())
    throw std::runtime_error("Cannot encode an empty image");

  struct jpeg_compress_struct cinfo;
  JpegError err;

  cinfo.err = jpeg_std_error(&err.pub);
  err.pub.error_exit = jpegError;

  jpeg_create_compress(&cinfo);

  if (setjmp(err.jump)) {
    jpeg_destroy_compress(&cinfo);
    throw std::runtime_error(err.message.empty() ?
                             "JPEG encoding failed" : err.message);
  }

  unsigned char* outbuf = nullptr;
  unsigned long outsize = 0;

  jpeg_mem_dest(&cinfo, &outbuf, &outsize);

  cinfo.image_width = image.width;
  cinfo.image_height = image.height;
  cinfo.input_components = 3;
  cinfo.in_color_space = JCS_RGB;

  jpeg_set_defaults(&cinfo);
  jpeg_set_quality(&cinfo, quality, TRUE);

  jpeg_start_compress(&cinfo, TRUE);

  while (cinfo.next_scanline < cinfo.image_height) {
    JSAMPROW row = (JSAMPROW)&image.pixels[(size_t)cinfo.next_scanline *
                                           image.width * 3];
    jpeg_write_scanlines(&cinfo, &row, 1);
  }

  jpeg_finish_compress(&cinfo);
  jpeg_destroy_compress(&cinfo);

  std::string out((const char*)outbuf, outsize);
  free(outbuf);

  return out;
}

bool decodePng(const unsigned char* data, size_t length, Image* out,
               std::string* error)
{
  png_image image;
  memset(&image, 0, sizeof(image));
  image.version = PNG_IMAGE_VERSION;

  if (!png_image_begin_read_from_memory(&image, data, length)) {
    if (error)
      *error = core::format("Failed to read PNG: %s", image.message);
    return false;
  }

  if ((image.width > 16384) || (image.height > 16384)) {
    png_image_finish_read(&image, nullptr, nullptr, 0, nullptr);
    if (error)
      *error = core::format("Unsupported PNG dimensions %ux%u",
                            (unsigned)image.width, (unsigned)image.height);
    return false;
  }

  image.format = PNG_FORMAT_RGB;

  out->reset(image.width, image.height);

  if (!png_image_finish_read(&image, nullptr, &out->pixels[0],
                             (png_int_32)(image.width * 3), nullptr)) {
    if (error)
      *error = core::format("Failed to decode PNG: %s", image.message);
    out->reset(0, 0);
    return false;
  }

  return true;
}

bool decodeJpeg(const unsigned char* data, size_t length, Image* out,
                std::string* error)
{
  struct jpeg_decompress_struct cinfo;
  JpegError err;

  cinfo.err = jpeg_std_error(&err.pub);
  err.pub.error_exit = jpegError;

  jpeg_create_decompress(&cinfo);

  if (setjmp(err.jump)) {
    jpeg_destroy_decompress(&cinfo);
    if (error)
      *error = err.message.empty() ? "JPEG decoding failed" : err.message;
    return false;
  }

  // Cast away the const for libjpeg versions that have not caught up with the
  // upstream signature; the data is never written to.
  jpeg_mem_src(&cinfo, (unsigned char*)data, (unsigned long)length);

  if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
    jpeg_destroy_decompress(&cinfo);
    if (error)
      *error = "Not a JPEG image";
    return false;
  }

  cinfo.out_color_space = JCS_RGB;
  jpeg_start_decompress(&cinfo);

  if ((cinfo.output_width > 16384) || (cinfo.output_height > 16384)) {
    jpeg_destroy_decompress(&cinfo);
    if (error)
      *error = "JPEG image is too large";
    return false;
  }

  out->reset(cinfo.output_width, cinfo.output_height);

  while (cinfo.output_scanline < cinfo.output_height) {
    JSAMPROW row = (JSAMPROW)&out->pixels[(size_t)cinfo.output_scanline *
                                          out->width * 3];
    jpeg_read_scanlines(&cinfo, &row, 1);
  }

  jpeg_finish_decompress(&cinfo);
  jpeg_destroy_decompress(&cinfo);

  return true;
}

}

/* ------------------------------------------------------------------ *
 * Public interface                                                   *
 * ------------------------------------------------------------------ */

std::string vncmcp::encodeImage(const Image& image, ImageFormat format,
                                int quality)
{
  if (format == ImageFormatJPEG) {
    int q = quality;
    if (q < 1) q = 80;
    if (q > 100) q = 100;
    return encodeJpeg(image, q);
  }

  return encodePng(image);
}

bool vncmcp::decodeImage(const void* data, size_t length, Image* out,
                         std::string* error)
{
  const unsigned char* bytes = (const unsigned char*)data;

  if (length < 8) {
    if (error)
      *error = "Image data is too short";
    return false;
  }

  static const unsigned char pngMagic[] = { 0x89, 'P', 'N', 'G',
                                            0x0d, 0x0a, 0x1a, 0x0a };
  if (memcmp(bytes, pngMagic, sizeof(pngMagic)) == 0)
    return decodePng(bytes, length, out, error);

  if ((bytes[0] == 0xff) && (bytes[1] == 0xd8) && (bytes[2] == 0xff))
    return decodeJpeg(bytes, length, out, error);

  if (error)
    *error = "Unsupported image format, expected PNG or JPEG";

  return false;
}

bool vncmcp::decodeImage(const std::string& data, Image* out,
                         std::string* error)
{
  return decodeImage(data.data(), data.size(), out, error);
}

Image vncmcp::cropImage(const Image& src, int x, int y, int width, int height)
{
  if (src.empty())
    return Image();

  // Partly off the edge is normal while scrolling, and the part that is not
  // there is simply not copied.
  if (x < 0) {
    width += x;
    x = 0;
  }
  if (y < 0) {
    height += y;
    y = 0;
  }

  if ((width <= 0) || (height <= 0))
    return Image();

  if ((x >= src.width) || (y >= src.height))
    return Image();

  width = std::min(width, src.width - x);
  height = std::min(height, src.height - y);

  Image dst(width, height);

  for (int row = 0; row < height; row++)
    memcpy(dst.at(0, row), src.at(x, y + row), (size_t)width * 3);

  return dst;
}

namespace {

// Where each sample along one axis of a resized image comes from: a run of
// source samples and how much of each, in 16.16 fixed point, with a reciprocal
// to divide by when the arithmetic is done.
//
// A destination sample covers the source area that maps onto it, and is the
// average of that area. That one rule does all the work. Shrinking averages more
// than one source sample, which is the honest answer for a screen: text keeps
// its darkness and a one pixel line survives being halved, where choosing one
// source sample per destination sample throws away most of the rows of the
// desktop and leaves small fonts unreadable. Enlarging averages less than one,
// so it replicates the sample it lands in and blends the two at a boundary,
// which is why doubling a 640 x 480 desktop comes out as that desktop, only
// bigger, and not as a soft version of it.
class FilterAxis {
public:
  FilterAxis(int srcSize, int dstSize)
    : dstSize_(dstSize), stride_(1)
  {
    const double step = (double)srcSize / (double)dstSize;

    // The widest run any destination sample can cover, plus one for the
    // rounding at its ends.
    stride_ = std::max(2, (int)std::ceil(step) + 1);

    first_.resize((size_t)dstSize);
    count_.resize((size_t)dstSize);
    recip_.resize((size_t)dstSize);
    weights_.assign((size_t)dstSize * stride_, 0);

    for (int i = 0; i < dstSize; i++) {
      const double lo = i * step;
      const double hi = (i + 1) * step;

      int first = clampIndex((int)std::floor(lo), srcSize);
      int last = clampIndex((int)std::ceil(hi) - 1, srcSize);

      uint32_t total = 0;

      for (int j = first; j <= last; j++) {
        double overlap = std::min(hi, (double)(j + 1)) - std::max(lo, (double)j);
        if (overlap <= 0.0)
          continue;

        uint32_t w = (uint32_t)(overlap * 65536.0 + 0.5);
        if (w == 0)
          continue;

        weights_[(size_t)i * stride_ + (size_t)(j - first)] = w;
        total += w;
      }

      // Rounding at the edge of a large downscale could in principle leave a
      // destination sample with nothing to average, and dividing by zero is no
      // way to answer a screenshot request.
      if (total == 0) {
        first = clampIndex((int)(i * step), srcSize);
        weights_[(size_t)i * stride_] = 65536;
        total = 65536;
        last = first;
      }

      first_[i] = first;
      count_[i] = last - first + 1;

      // 32 bits of fraction, which is some way beyond what an eight bit colour
      // can show, and turns the division at the end of a row into a multiply.
      recip_[i] = ((1ULL << 32) + (uint64_t)total / 2) / (uint64_t)total;
    }
  }

  int dstSize() const { return dstSize_; }
  int first(int i) const { return first_[i]; }
  int count(int i) const { return count_[i]; }
  uint64_t reciprocal(int i) const { return recip_[i]; }

  uint32_t weight(int i, int n) const
  {
    return weights_[(size_t)i * stride_ + (size_t)n];
  }

private:
  static int clampIndex(int i, int size)
  {
    if (i < 0)
      return 0;
    if (i > size - 1)
      return size - 1;

    return i;
  }

  int dstSize_;
  int stride_;

  std::vector<int> first_;
  std::vector<int> count_;
  std::vector<uint64_t> recip_;
  std::vector<uint32_t> weights_;
};

// Filters one source row horizontally into a row of the destination width.
void filterRow(const uint8_t* srow, const FilterAxis& axis, uint8_t* out)
{
  for (int x = 0; x < axis.dstSize(); x++) {
    const int first = axis.first(x);
    const uint64_t recip = axis.reciprocal(x);

    uint64_t acc[3] = { 0, 0, 0 };

    for (int n = 0, n_count = axis.count(x); n < n_count; n++) {
      const uint8_t* s = srow + (size_t)(first + n) * 3;
      const uint32_t w = axis.weight(x, n);

      acc[0] += (uint64_t)s[0] * w;
      acc[1] += (uint64_t)s[1] * w;
      acc[2] += (uint64_t)s[2] * w;
    }

    uint8_t* d = out + (size_t)x * 3;

    d[0] = (uint8_t)((acc[0] * recip + (1ULL << 31)) >> 32);
    d[1] = (uint8_t)((acc[1] * recip + (1ULL << 31)) >> 32);
    d[2] = (uint8_t)((acc[2] * recip + (1ULL << 31)) >> 32);
  }
}

}

Image vncmcp::scaleImage(const Image& src, int width, int height)
{
  if ((width <= 0) || (height <= 0))
    return Image();

  if (src.empty())
    return Image();

  if ((width == src.width) && (height == src.height))
    return src;

  const FilterAxis xAxis(src.width, width);
  const FilterAxis yAxis(src.height, height);

  Image dst(width, height);

  // Each output row is the weighted sum of the source rows it covers, and each
  // of those is filtered horizontally on the way in. The row buffer is reused,
  // because enlarging makes consecutive output rows cover the same source row.
  std::vector<uint8_t> row((size_t)width * 3, 0);
  std::vector<uint64_t> column((size_t)width * 3, 0);

  for (int y = 0; y < height; y++) {
    const int firstRow = yAxis.first(y);
    const uint64_t recip = yAxis.reciprocal(y);
    int cachedRow = -1;

    for (int n = 0, rows = yAxis.count(y); n < rows; n++) {
      const uint32_t wy = yAxis.weight(y, n);
      if (wy == 0)
        continue;

      const int sy = firstRow + n;

      if (sy != cachedRow) {
        filterRow(src.at(0, sy), xAxis, &row[0]);
        cachedRow = sy;
      }

      for (size_t i = 0; i < row.size(); i++)
        column[i] += (uint64_t)row[i] * wy;
    }

    uint8_t* drow = dst.at(0, y);

    for (size_t i = 0; i < row.size(); i++) {
      drow[i] = (uint8_t)((column[i] * recip + (1ULL << 31)) >> 32);
      column[i] = 0;
    }
  }

  return dst;
}

namespace {

inline bool pixelClose(const uint8_t* a, const uint8_t* b, int tolerance)
{
  return (abs((int)a[0] - (int)b[0]) <= tolerance) &&
         (abs((int)a[1] - (int)b[1]) <= tolerance) &&
         (abs((int)a[2] - (int)b[2]) <= tolerance);
}

// Cheap rejection test: the four corners and the centre of the template are
// enough to rule out essentially every wrong position on a desktop image.
inline bool screenIn(const Image& hay, const Image& needle,
                     int x, int y, int tolerance)
{
  const int nx = needle.width - 1;
  const int ny = needle.height - 1;

  if (!pixelClose(hay.at(x, y), needle.at(0, 0), tolerance))
    return false;
  if (!pixelClose(hay.at(x + nx, y), needle.at(nx, 0), tolerance))
    return false;
  if (!pixelClose(hay.at(x, y + ny), needle.at(0, ny), tolerance))
    return false;
  if (!pixelClose(hay.at(x + nx, y + ny), needle.at(nx, ny), tolerance))
    return false;
  if (!pixelClose(hay.at(x + nx / 2, y + ny / 2),
                  needle.at(nx / 2, ny / 2), tolerance))
    return false;

  return true;
}

// Fraction of the template that matches at this position, bailing out as soon
// as it becomes clear the threshold cannot be reached.
double matchScore(const Image& hay, const Image& needle,
                  int x, int y, int tolerance, double threshold)
{
  int area = needle.width * needle.height;
  int bad = 0;
  int budget = (int)(area * (1.0 - threshold));

  for (int row = 0; row < needle.height; row++) {
    const uint8_t* h = hay.at(x, y + row);
    const uint8_t* n = needle.at(0, row);

    for (int col = 0; col < needle.width; col++) {
      if (!pixelClose(h, n, tolerance)) {
        if (++bad > budget)
          return (double)(area - bad) / area;
      }
      h += 3;
      n += 3;
    }
  }

  return (double)(area - bad) / area;
}

bool overlaps(const Match& a, const Match& b, const Image& needle)
{
  return (a.x < b.x + needle.width) && (b.x < a.x + needle.width) &&
         (a.y < b.y + needle.height) && (b.y < a.y + needle.height);
}

}

std::vector<Match> vncmcp::findTemplate(const Image& haystack,
                                        const Image& needle,
                                        int tolerance, double threshold,
                                        int maxResults)
{
  std::vector<Match> matches;

  if (haystack.empty() || needle.empty())
    return matches;
  if ((needle.width > haystack.width) || (needle.height > haystack.height))
    return matches;
  if (threshold <= 0.0)
    threshold = 1.0;

  int maxX = haystack.width - needle.width;
  int maxY = haystack.height - needle.height;

  // An all one colour template matches everywhere and would take forever.
  // Stop after this many full verifications and report what we found.
  const int maxVerifications = 250000;
  int verifications = 0;

  for (int y = 0; y <= maxY; y++) {
    for (int x = 0; x <= maxX; x++) {
      if (!screenIn(haystack, needle, x, y, tolerance))
        continue;

      if (++verifications > maxVerifications)
        return matches;

      double score = matchScore(haystack, needle, x, y, tolerance, threshold);
      if (score < threshold)
        continue;

      Match m = { x, y, score };

      // Suppress overlapping hits, keeping the better scoring ones first.
      bool suppressed = false;
      for (size_t i = 0; i < matches.size(); i++) {
        if (overlaps(matches[i], m, needle) && (matches[i].score >= score)) {
          suppressed = true;
          break;
        }
      }
      if (suppressed)
        continue;

      matches.erase(std::remove_if(matches.begin(), matches.end(),
                                   [&](const Match& other) {
                                     return overlaps(other, m, needle) &&
                                            (score > other.score);
                                   }),
                    matches.end());

      matches.push_back(m);

      if ((maxResults > 0) && ((int)matches.size() >= maxResults))
        return matches;
    }
  }

  return matches;
}

DiffResult vncmcp::compareImages(const Image& a, const Image& b, int tolerance)
{
  DiffResult res = { 0, 0, 0, 0, 0 };

  int w = std::min(a.width, b.width);
  int h = std::min(a.height, b.height);

  if ((w <= 0) || (h <= 0))
    return res;

  int minX = w, minY = h, maxX = -1, maxY = -1;

  for (int y = 0; y < h; y++) {
    const uint8_t* pa = a.at(0, y);
    const uint8_t* pb = b.at(0, y);

    for (int x = 0; x < w; x++) {
      if (pixelClose(pa, pb, tolerance)) {
        pa += 3;
        pb += 3;
        continue;
      }

      res.changedPixels++;
      if (x < minX) minX = x;
      if (x > maxX) maxX = x;
      if (y < minY) minY = y;
      if (y > maxY) maxY = y;

      pa += 3;
      pb += 3;
    }
  }

  // A size change is itself a difference worth reporting as a full change
  if ((a.width != b.width) || (a.height != b.height)) {
    if (res.changedPixels == 0)
      res.changedPixels = 1;
    if (minX > maxX) { minX = 0; minY = 0; maxX = w - 1; maxY = h - 1; }
  }

  if (maxX >= minX) {
    res.x = minX;
    res.y = minY;
    res.width = maxX - minX + 1;
    res.height = maxY - minY + 1;
  }

  return res;
}
