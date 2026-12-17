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

Image vncmcp::scaleImage(const Image& src, int width, int height)
{
  if ((width <= 0) || (height <= 0))
    return Image();

  if (src.empty() || (width == src.width) || (height == src.height))
    return src;

  Image dst(width, height);

  for (int y = 0; y < height; y++) {
    int sy = (int)(((int64_t)y * src.height) / height);
    if (sy >= src.height) sy = src.height - 1;
    const uint8_t* srow = src.at(0, sy);
    uint8_t* drow = dst.at(0, y);

    for (int x = 0; x < width; x++) {
      int sx = (int)(((int64_t)x * src.width) / width);
      if (sx >= src.width) sx = src.width - 1;
      const uint8_t* s = srow + (size_t)sx * 3;
      uint8_t* d = drow + (size_t)x * 3;
      d[0] = s[0];
      d[1] = s[1];
      d[2] = s[2];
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
