// src/audio/ape_tags.cpp
// SPDX-License-Identifier: GPL-3.0-or-later
//
// mocf - Music on Console Framebuffer
//
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.

/* Reader for APEv2 and ID3v1 tags, for formats without tags of their own. */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <strings.h>
#include <sys/types.h>

#define DEBUG

#include "core/common.h"
#include "core/log.h"
#include "audio/ape_tags.h"
#include "audio/decoder.h"
#include "library/playlist.h"

#define ID3V1_SIZE 128
#define APE_FOOTER_SIZE 32
#define APE_MAX_KEY 255

/* Longer values are not text that could be shown. */
#define APE_MAX_VALUE 4096

static uint32_t read_le32(const unsigned char *p)
{
  return p[0] | p[1] << 8 | p[2] << 16 | static_cast<uint32_t>(p[3]) << 24;
}

static int parse_track(const std::string &value)
{
  const long track = strtol(value.c_str(), nullptr, 10);
  return track > 0 && track <= 99999 ? static_cast<int>(track) : -1;
}

static void set_field(struct file_tags *info, const char *key,
                      std::string value)
{
  /* Several values are separated by zeros. */
  for (size_t pos = 0; (pos = value.find('\0', pos)) != std::string::npos;)
  {
    value.replace(pos, 1, pos + 1 < value.size() ? ", " : "");
  }

  value.erase(value.find_last_not_of(' ') + 1);

  if (!strcasecmp(key, "Title")) info->title = std::move(value);
  else if (!strcasecmp(key, "Artist")) info->artist = std::move(value);
  else if (!strcasecmp(key, "Album")) info->album = std::move(value);
  else if (!strcasecmp(key, "Track")) info->track = parse_track(value);
  else if (!strcasecmp(key, "Year")) info->year = parse_year(value).value_or(-1);
}

/* Read the APE tag which ends at the given position.  Pictures are skipped
 * and not read into memory. */
static void read_ape(FILE *f, off_t end, struct file_tags *info)
{
  unsigned char footer[APE_FOOTER_SIZE];

  if (end < APE_FOOTER_SIZE || fseeko(f, end - APE_FOOTER_SIZE, SEEK_SET) ||
      fread(footer, sizeof(footer), 1, f) != 1 ||
      memcmp(footer, "APETAGEX", 8))
  {
    return;
  }

  const off_t size = read_le32(footer + 12);
  uint32_t items = read_le32(footer + 16);

  if (size < APE_FOOTER_SIZE || size > end || fseeko(f, end - size, SEEK_SET))
  {
    return;
  }

  off_t left = size - APE_FOOTER_SIZE;

  while (items--)
  {
    unsigned char head[8];
    char key[APE_MAX_KEY + 1];
    size_t len = 0;
    int c;

    if (left < static_cast<off_t>(sizeof(head)) ||
        fread(head, sizeof(head), 1, f) != 1)
    {
      return;
    }

    while ((c = fgetc(f)) > 0 && len < APE_MAX_KEY)
    {
      key[len++] = static_cast<char>(c);
    }
    key[len] = '\0';

    const off_t value_len = read_le32(head);
    left -= sizeof(head) + len + 1;

    if (c != 0 || value_len > left)
    {
      return;
    }
    left -= value_len;

    /* Bits 1 and 2 say what the value is, with zero for text. */
    if ((read_le32(head + 4) & 6) || value_len > APE_MAX_VALUE)
    {
      if (fseeko(f, value_len, SEEK_CUR)) return;
      continue;
    }

    std::string value(value_len, '\0');
    if (fread(value.data(), 1, value.size(), f) != value.size())
    {
      return;
    }
    set_field(info, key, std::move(value));
  }
}

/* Convert a field of an ID3v1 tag from ISO 8859-1 to UTF-8. */
static std::string id3v1_field(const unsigned char *field, size_t size)
{
  std::string result;

  for (size_t i = 0; i < size && field[i]; i++)
  {
    if (field[i] < 0x80)
    {
      result += static_cast<char>(field[i]);
    }
    else
    {
      result += static_cast<char>(0xc0 | field[i] >> 6);
      result += static_cast<char>(0x80 | (field[i] & 0x3f));
    }
  }

  result.erase(result.find_last_not_of(' ') + 1);
  return result;
}

void read_ape_tags(const char *file_name, struct file_tags *info)
{
  std::unique_ptr<FILE, int (*)(FILE *)> f(fopen(file_name, "rb"), &fclose);
  unsigned char id3[ID3V1_SIZE];

  if (!f)
  {
    log_errno("Can't open file to read its tags", errno);
    return;
  }

  if (fseeko(f.get(), 0, SEEK_END)) return;
  off_t end = ftello(f.get());

  const bool have_id3 = end >= ID3V1_SIZE &&
                        !fseeko(f.get(), end - ID3V1_SIZE, SEEK_SET) &&
                        fread(id3, sizeof(id3), 1, f.get()) == 1 &&
                        !memcmp(id3, "TAG", 3);
  if (have_id3) end -= ID3V1_SIZE;

  read_ape(f.get(), end, info);

  if (have_id3)
  {
    if (info->title.empty()) info->title = id3v1_field(id3 + 3, 30);
    if (info->artist.empty()) info->artist = id3v1_field(id3 + 33, 30);
    if (info->album.empty()) info->album = id3v1_field(id3 + 63, 30);
    if (info->year == -1)
      info->year = parse_year(id3v1_field(id3 + 93, 4)).value_or(-1);
    if (info->track == -1 && !id3[125] && id3[126]) info->track = id3[126];
  }
}

// EOF
