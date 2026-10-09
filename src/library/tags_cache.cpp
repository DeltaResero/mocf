// src/library/tags_cache.cpp
// SPDX-License-Identifier: GPL-3.0-or-later
//
// mocf - Music on Console Framebuffer
// Copyright (C) 2005, 2006 Damian Pietras <daper@daper.net>
//
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <algorithm>
#include <array>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>
#include <dirent.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <zlib.h>

#define DEBUG

#include "core/common.h"
#include "core/server.h"
#include "library/playlist.h"

#include "audio/decoder.h"
#include "library/files.h"
#include "library/tags_cache.h"
#include "core/log.h"
#include "audio/audio.h"

/* The cache is one file made of compressed pieces, of which only the needed
 * one is read.  The path of a folder tells which piece its songs are in.
 *
 * The file starts with CACHE_FORMAT and a table of the places of the pieces.
 * A piece holds folders, the one saved last at the end.  A folder is its path
 * and its songs, a song is its name and what put_info() writes. */

/* The name of the file in the cache directory. */
#define CACHE_FILE "tags"

/* Change it whenever the format changes, a new file is then started. */
static constexpr std::string_view CACHE_FORMAT = "mocftag2";

static constexpr int PIECES = 256;
static constexpr size_t PLACE_SIZE = 8;
static constexpr size_t HEADER_SIZE = CACHE_FORMAT.size() + PIECES * PLACE_SIZE;

/* Compressed size of a piece, which keeps the file at about 5 MiB. */
static constexpr size_t MAX_PACKED = 5 * 1024 * 1024 / PIECES;

/* zlib can't make anything smaller than this part of its size. */
static constexpr size_t MAX_RATIO = 1032;

/* How many songs, and for how long, can wait to be saved. */
static constexpr int MAX_UNSAVED = 500;
static constexpr std::chrono::seconds MAX_UNSAVED_TIME{30};

/* When there is nothing to do for this long, the cache is saved. */
static constexpr std::chrono::seconds IDLE_TIME{1};

/* About how many songs are looked for on the disk in each run. */
static constexpr int TIDY_SONGS = 200;

/* What tells that a file is still the same. */
struct file_stamp
{
  int64_t mod_time = -1;
  int64_t size = -1;

  bool operator==(const file_stamp &) const = default;
};

struct song_info
{
  file_stamp stamp;
  struct file_tags tags;
};

/* Songs by file name. */
using song_map = std::map<std::string, song_info, std::less<>>;

/* A song in the piece in memory. */
struct cached_song
{
  std::string_view name;
  std::string_view folder;
  std::string_view info;
};

enum request_state
{
  REQUEST_NEW,     /* not looked for in the cache yet */
  REQUEST_MISSING, /* not in the cache */
  REQUEST_DONE
};

struct tag_request
{
  SharedString file;
  int tags_sel;
  int piece;
  request_state state;
};

struct tags_cache
{
  std::string path; /* empty if nothing is cached */

  /* Shared with the reader thread: */
  std::deque<tag_request> queue; /* only the reader removes from it */
  size_t new_requests = 0;       /* how many are in the REQUEST_NEW state */
  bool stop_reader_thread = false;
  std::condition_variable request_cond; /* a new request, or stop */
  std::mutex mutex;

  /* Used only by the reader thread: */
  int loaded = -1; /* the piece in memory, -1 if none */
  std::string piece;
  std::vector<cached_song> songs; /* what is in it, sorted */
  std::map<std::pair<int, std::string>, song_map> unsaved; /* by folder */
  int unsaved_songs = 0;
  std::chrono::steady_clock::time_point unsaved_since;
  bool tidied = false;

  std::thread reader_thread;
};

static file_stamp get_stamp(const char *file)
{
  struct stat st;

  if (stat(file, &st) == -1)
  {
    return {};
  }

  return {static_cast<int64_t>(st.st_mtime), static_cast<int64_t>(st.st_size)};
}

/* Split a path into the folder and the name. */
static std::pair<std::string_view, std::string_view> split_path(
    std::string_view file)
{
  const size_t slash = file.rfind('/');

  if (slash == std::string_view::npos)
  {
    return {{}, file};
  }

  return {file.substr(0, slash), file.substr(slash + 1)};
}

static int piece_of(std::string_view folder)
{
  return crc32(0, reinterpret_cast<const Bytef *>(folder.data()),
               folder.size()) % PIECES;
}

/* Numbers take only as many bytes as they need, 7 bits in each. */
static void put_number(std::string &out, uint64_t n)
{
  for (; n > 127; n >>= 7)
  {
    out += static_cast<char>((n & 127) | 128);
  }
  out += static_cast<char>(n);
}

static void put_text(std::string &out, std::string_view text)
{
  put_number(out, text.size());
  out += text;
}

/* Takes out what the above put in.  In a damaged one it skips to the end. */
struct piece_reader
{
  std::string_view left;

  uint64_t number()
  {
    uint64_t n = 0;

    for (int shift = 0; !left.empty() && shift < 64; shift += 7)
    {
      const auto byte = static_cast<unsigned char>(left.front());

      left.remove_prefix(1);
      n |= static_cast<uint64_t>(byte & 127) << shift;
      if (byte < 128) return n;
    }

    left.remove_prefix(left.size());
    return 0;
  }

  std::string_view text()
  {
    const std::string_view result =
        left.substr(0, std::min<uint64_t>(number(), left.size()));

    left.remove_prefix(result.size());
    return result;
  }
};

/* Unknown numbers in the tags are -1, so these are saved one higher. */
static void put_tag(std::string &out, int n)
{
  put_number(out, static_cast<uint32_t>(n) + 1);
}

static int get_tag(piece_reader &in)
{
  return static_cast<int>(static_cast<uint32_t>(in.number()) - 1);
}

static void put_info(std::string &out, const song_info &song)
{
  std::string info;

  put_number(info, song.stamp.mod_time);
  put_number(info, song.stamp.size);
  put_tag(info, song.tags.track);
  put_tag(info, song.tags.year);
  put_tag(info, song.tags.time);
  put_number(info, song.tags.filled);
  put_text(info, song.tags.title);
  put_text(info, song.tags.artist);
  put_text(info, song.tags.album);
  put_text(out, info);
}

static song_info get_info(std::string_view info)
{
  piece_reader in{info};
  song_info song;

  song.stamp.mod_time = in.number();
  song.stamp.size = in.number();
  song.tags.track = get_tag(in);
  song.tags.year = get_tag(in);
  song.tags.time = get_tag(in);
  song.tags.filled = in.number();
  song.tags.title = in.text();
  song.tags.artist = in.text();
  song.tags.album = in.text();
  return song;
}

/* The numbers around the pieces are the same on any kind of machine. */
static void put_u32(std::string &out, uint32_t n)
{
  for (int shift = 24; shift >= 0; shift -= 8)
  {
    out += static_cast<char>(n >> shift);
  }
}

static uint32_t get_u32(std::string_view in)
{
  uint32_t n = 0;

  for (size_t i = 0; i < 4; i++)
  {
    n = n << 8 | static_cast<unsigned char>(in[i]);
  }
  return n;
}

/* Compress a piece.  Returns nothing if there is nothing in it. */
static std::string pack(const std::string &piece)
{
  std::string packed;

  if (piece.empty()) return packed;

  uLongf size = compressBound(piece.size());
  put_u32(packed, piece.size());
  packed.resize(4 + size);
  if (compress(reinterpret_cast<Bytef *>(packed.data() + 4), &size,
               reinterpret_cast<const Bytef *>(piece.data()),
               piece.size()) != Z_OK)
  {
    return {};
  }

  packed.resize(4 + size);
  return packed;
}

/* Returns nothing if it is damaged, zlib has a checksum for that. */
static std::string unpack(const std::string &packed)
{
  std::string piece;

  if (packed.size() < 4) return piece;

  uLongf size = get_u32(packed);
  if (size / MAX_RATIO > packed.size()) return piece;

  piece.resize(size);
  if (uncompress(reinterpret_cast<Bytef *>(piece.data()), &size,
                 reinterpret_cast<const Bytef *>(packed.data() + 4),
                 packed.size() - 4) != Z_OK || size != piece.size())
  {
    logit("Damaged piece in the tags cache");
    piece.clear();
  }

  return piece;
}

/* Where a piece is in the file.  The length is zero if there is none. */
struct place
{
  uint32_t offset = 0;
  uint32_t length = 0;
};

using place_table = std::array<place, PIECES>;

/* The open cache file, locked against other running copies of mocf. */
class CacheFile
{
public:
  CacheFile(const std::string &path, bool write)
    : fd_(open(path.c_str(), write ? O_RDWR | O_CREAT | O_CLOEXEC
                                   : O_RDONLY | O_CLOEXEC, 0600))
  {
    if (fd_ == -1) return;

    while (flock(fd_, write ? LOCK_EX : LOCK_SH) == -1 && errno == EINTR) {}
    if (!read_table() && write) start_new();
    on_disk_ = table_;
  }
  ~CacheFile()
  {
    if (fd_ == -1) return;

    if (changed_) fdatasync(fd_);
    close(fd_);
  }
  CacheFile(const CacheFile &) = delete;
  CacheFile &operator=(const CacheFile &) = delete;

  std::string read_piece(int number) const
  {
    std::string packed(table_[number].length, '\0');

    if (packed.empty() || !read(packed, table_[number].offset)) return {};
    return unpack(packed);
  }

  /* The old one stays in place until the new one is on the disk, so nothing
   * is lost if the power goes. */
  bool write_piece(int number, const std::string &packed)
  {
    place where;
    std::string entry;

    if (!packed.empty())
    {
      where = {find_space(packed.size()), static_cast<uint32_t>(packed.size())};
      if (!write(packed, where.offset) || fdatasync(fd_) == -1) return false;
      on_disk_ = table_;
    }

    put_u32(entry, where.offset);
    put_u32(entry, where.length);
    if (!write(entry, CACHE_FORMAT.size() + number * PLACE_SIZE)) return false;

    table_[number] = where;
    changed_ = true;
    return true;
  }

private:
  bool read(std::string &data, off_t offset) const
  {
    return pread(fd_, data.data(), data.size(), offset) ==
           static_cast<ssize_t>(data.size());
  }

  bool write(const std::string &data, off_t offset) const
  {
    return pwrite(fd_, data.data(), data.size(), offset) ==
           static_cast<ssize_t>(data.size());
  }

  bool read_table()
  {
    std::string header(HEADER_SIZE, '\0');
    struct stat st;

    if (!read(header, 0) || !header.starts_with(CACHE_FORMAT) ||
        fstat(fd_, &st) == -1)
    {
      return false;
    }

    std::string_view entry = header;
    entry.remove_prefix(CACHE_FORMAT.size());
    for (place &p : table_)
    {
      p = {get_u32(entry), get_u32(entry.substr(4))};
      entry.remove_prefix(PLACE_SIZE);

      /* Forget the ones which can't be right. */
      if (p.offset < HEADER_SIZE ||
          static_cast<off_t>(p.offset) + p.length > st.st_size)
      {
        p = {};
      }
    }

    return true;
  }

  void start_new()
  {
    std::string header(CACHE_FORMAT);

    header.resize(HEADER_SIZE);
    if (ftruncate(fd_, 0) == -1 || !write(header, 0))
    {
      log_errno("Can't start a new tags cache", errno);
    }
  }

  /* The first gap this fits in, or the end of the file.  What the table on
   * the disk still points to is not free yet. */
  uint32_t find_space(size_t length) const
  {
    std::vector<place> used(table_.begin(), table_.end());
    uint32_t offset = HEADER_SIZE;

    used.insert(used.end(), on_disk_.begin(), on_disk_.end());
    std::sort(used.begin(), used.end(), [](const place &a, const place &b)
              { return a.offset < b.offset; });
    for (const place &p : used)
    {
      if (p.length == 0) continue;
      if (p.offset >= offset + length) break;
      offset = std::max(offset, p.offset + p.length);
    }

    return offset;
  }

  int fd_;
  place_table table_;
  place_table on_disk_; /* the one the disk has for sure */
  bool changed_ = false;
};

/* Drop the folders saved the longest ago to get down to this size.  The last
 * one always stays. */
static bool drop_oldest(std::string &piece, size_t size)
{
  piece_reader in{piece};
  size_t drop = 0;

  while (piece.size() - drop > size)
  {
    in.text();
    in.text();
    if (in.left.empty()) break;
    drop = piece.size() - in.left.size();
  }

  piece.erase(0, drop);
  return drop != 0;
}

static void save_piece(CacheFile &file, int number, std::string piece)
{
  std::string packed = pack(piece);

  while (packed.size() > MAX_PACKED &&
         drop_oldest(piece, piece.size() * MAX_PACKED / packed.size()))
  {
    packed = pack(piece);
  }

  if (!file.write_piece(number, packed))
  {
    log_errno("Can't save the tags cache", errno);
  }
}

/* Tell if a file or folder was removed.  It wasn't if there is only an empty
 * folder left on the way to it: that is where a drive can be plugged in. */
static bool is_gone(std::string path)
{
  if (path.empty() || path[0] != '/' || access(path.c_str(), F_OK) == 0 ||
      (errno != ENOENT && errno != ENOTDIR))
  {
    return false;
  }

  do
  {
    path.resize(path.rfind('/'));
    if (path.empty()) return true;
  } while (access(path.c_str(), F_OK) == -1);

  DIR *dir = opendir(path.c_str());
  if (!dir) return false;

  int entries = 0;
  while (entries < 3 && readdir(dir)) entries++;
  closedir(dir);

  return entries > 2; /* more than "." and ".." */
}

/* Add new songs to a piece and move their folder to its end. */
static void add_songs(std::string &piece, std::string_view folder,
                      song_map &added)
{
  std::string result;
  std::string songs;
  piece_reader in{piece};

  while (!in.left.empty())
  {
    const std::string_view name = in.text();
    const std::string_view content = in.text();

    if (name != folder)
    {
      put_text(result, name);
      put_text(result, content);
      continue;
    }

    for (piece_reader old{content}; !old.left.empty();)
    {
      const std::string_view song = old.text();
      const std::string_view info = old.text();
      const auto found = added.find(song);

      if (found == added.end())
      {
        put_text(songs, song);
        put_text(songs, info);
        continue;
      }

      /* This time only some of the tags could have been read. */
      song_info before = get_info(info);
      if (before.stamp == found->second.stamp)
      {
        tags_update(&found->second.tags, &before.tags, 1);
      }
    }
  }

  for (const auto &[name, info] : added)
  {
    put_text(songs, name);
    put_info(songs, info);
  }

  put_text(result, folder);
  put_text(result, songs);
  piece = std::move(result);
}

/* Bring a piece into memory, unless it is there. */
static void load_piece(struct tags_cache *c, int number)
{
  if (c->loaded == number) return;

  c->songs.clear();
  c->piece = CacheFile(c->path, false).read_piece(number);
  c->loaded = number;

  for (piece_reader in{c->piece}; !in.left.empty();)
  {
    const std::string_view folder = in.text();

    for (piece_reader songs{in.text()}; !songs.left.empty();)
    {
      const std::string_view name = songs.text();
      c->songs.push_back({name, folder, songs.text()});
    }
  }

  std::sort(c->songs.begin(), c->songs.end(),
            [](const cached_song &a, const cached_song &b)
            {
              return std::tie(a.name, a.folder) < std::tie(b.name, b.folder);
            });
}

static void unload_piece(struct tags_cache *c)
{
  c->loaded = -1;
  c->songs = {};
  c->piece = {};
}

/* Get the tags of a file which are waiting to be saved. */
static std::unique_ptr<file_tags> find_unsaved(struct tags_cache *c,
                                               const SharedString &file,
                                               const file_stamp &stamp)
{
  const auto [folder, name] = split_path(file);
  const auto songs = c->unsaved.find({piece_of(folder), std::string(folder)});

  if (songs == c->unsaved.end()) return nullptr;

  const auto song = songs->second.find(name);
  if (song == songs->second.end() || song->second.stamp != stamp)
  {
    return nullptr;
  }

  return std::make_unique<file_tags>(song->second.tags);
}

/* Get what is known about a file, unless it has changed since. */
static std::unique_ptr<file_tags> find_tags(struct tags_cache *c,
                                            const SharedString &file)
{
  const auto [folder, name] = split_path(file);
  const file_stamp stamp = get_stamp(file.c_str());

  if (auto tags = find_unsaved(c, file, stamp)) return tags;

  load_piece(c, piece_of(folder));

  const auto song = std::lower_bound(
      c->songs.begin(), c->songs.end(), std::tie(name, folder),
      [](const cached_song &a, const auto &b)
      { return std::tie(a.name, a.folder) < b; });
  if (song == c->songs.end() || song->name != name || song->folder != folder)
  {
    return nullptr;
  }

  song_info info = get_info(song->info);
  return info.stamp == stamp
             ? std::make_unique<file_tags>(std::move(info.tags))
             : nullptr;
}

/* Save the songs read since the last time. */
static void save_unsaved(struct tags_cache *c)
{
  if (c->unsaved.empty()) return;

  debug("Saving %d songs to the tags cache", c->unsaved_songs);

  CacheFile file(c->path, true);

  for (auto it = c->unsaved.begin(); it != c->unsaved.end();)
  {
    const int number = it->first.first;
    std::string piece = file.read_piece(number);

    for (; it != c->unsaved.end() && it->first.first == number; ++it)
    {
      add_songs(piece, it->first.second, it->second);
    }

    save_piece(file, number, std::move(piece));
  }

  c->unsaved.clear();
  c->unsaved_songs = 0;
  unload_piece(c);
}

/* Remember the tags of a file. */
static void add_tags(struct tags_cache *c, const SharedString &file,
                     const file_stamp &stamp, const struct file_tags &tags)
{
  const auto [folder, name] = split_path(file);

  if (c->unsaved.empty())
  {
    c->unsaved_since = std::chrono::steady_clock::now();
  }

  c->unsaved[{piece_of(folder), std::string(folder)}].insert_or_assign(
      std::string(name), song_info{stamp, tags});
  c->unsaved_songs++;

  if (c->unsaved_songs >= MAX_UNSAVED ||
      std::chrono::steady_clock::now() - c->unsaved_since > MAX_UNSAVED_TIME)
  {
    save_unsaved(c);
  }
}

/* Remove songs and folders which are no longer there from a part of the cache,
 * a different one each time. */
static void tidy(struct tags_cache *c)
{
  const int first = time(nullptr) % PIECES;
  CacheFile file(c->path, true);
  int checked = 0;

  for (int i = 0; i < PIECES && checked < TIDY_SONGS; i++)
  {
    const int number = (first + i) % PIECES;
    const std::string piece = file.read_piece(number);
    std::string kept;

    for (piece_reader in{piece}; !in.left.empty();)
    {
      const std::string folder(in.text());
      std::string songs;

      for (piece_reader old{in.text()}; !old.left.empty(); checked++)
      {
        const std::string_view name = old.text();
        const std::string_view info = old.text();

        if (is_gone(folder + '/' + std::string(name))) continue;
        put_text(songs, name);
        put_text(songs, info);
      }

      if (songs.empty()) continue;
      put_text(kept, folder);
      put_text(kept, songs);
    }

    if (kept != piece) save_piece(file, number, std::move(kept));
  }

  unload_piece(c);
}

/* Read time tags for a file into tags structure (or create it if nullptr). */
static std::unique_ptr<file_tags> read_missing_tags(
    const char *file, std::unique_ptr<file_tags> tags, int tags_sel)
{
  if (!tags)
  {
    tags = std::make_unique<file_tags>();
  }

  if (tags_sel & TAGS_TIME)
  {
    int time;

    /* Try to get it from the server's playlist first. */
    time = audio_get_ftime(file);

    if (time != -1)
    {
      tags->time = time;
      tags->filled |= TAGS_TIME;
      tags_sel &= ~TAGS_TIME;

      /* This time was measured by playback, not read by the extension's
       * decoder, so nothing has verified the extension yet. A misnamed
       * file that was played would otherwise slip into the cache here
       * unflagged and shed its mismatch mark on the next run. Check the
       * content directly (a single small read). */
      if (tags->real_format.empty())
      {
        const char *real_fmt = nullptr;
        AudioPlugin *by_content = get_decoder_by_content(file, &real_fmt);

        if (by_content && real_fmt && by_content != get_decoder(file))
        {
          tags->real_format = real_fmt;
          logit("Extension mismatch: %s is really %s (time from server)",
                file, real_fmt);
        }
      }
    }
  }

  tags = read_file_tags(file, std::move(tags), tags_sel);

  return tags;
}

/* Read the tags of a file and answer the request for them. */
static void read_and_respond(struct tags_cache *c, const SharedString &file,
                             int tags_sel)
{
  std::unique_ptr<file_tags> tags;
  const file_stamp stamp = get_stamp(file.c_str());
  const time_t read_time = time(nullptr);

  debug("Getting tags for %s", file.c_str());

  /* It was just read if this was asked for twice. */
  if (!c->path.empty())
  {
    tags = find_unsaved(c, file, stamp);
  }

  if (!tags || (tags->filled & tags_sel) != tags_sel)
  {
    tags = read_missing_tags(file.c_str(), std::move(tags), tags_sel);

    /* A file whose real format differs from its extension, or which no
     * decoder can read at all, is not added to the cache: neither flag is
     * saved, so it would be lost on the next run. Re-detecting costs a single
     * header read (plus one failed open for unreadable files) and only ever
     * happens for such files.
     *
     * Nor is a file modified in this very second: it may still be being
     * written, and a later change could leave the same modification time. */
    if (!c->path.empty() && tags->real_format.empty() && !tags->unreadable &&
        stamp.mod_time != read_time)
    {
      add_tags(c, file, stamp, *tags);
    }
  }

  tags_response(file, std::move(tags));
}

/* Answer all the requests for songs in one piece which can be answered from
 * the cache, so that it has to be read only once. */
static void respond_from_piece(struct tags_cache *c, int number,
                               std::unique_lock<std::mutex> &lock)
{
  for (size_t i = 0; i < c->queue.size() && !c->stop_reader_thread; i++)
  {
    if (c->queue[i].piece != number || c->queue[i].state != REQUEST_NEW)
    {
      continue;
    }

    const SharedString file = c->queue[i].file;
    const int tags_sel = c->queue[i].tags_sel;

    lock.unlock();
    auto tags = find_tags(c, file);
    const bool found = tags && (tags->filled & tags_sel) == tags_sel;
    if (found) tags_response(file, std::move(tags));
    lock.lock();

    c->queue[i].state = found ? REQUEST_DONE : REQUEST_MISSING;
    c->new_requests--;
  }
}

static void reader_thread(struct tags_cache *c)
{
  logit("Tags reader thread started");

  std::unique_lock<std::mutex> lock(c->mutex);
  const auto wake_up = [c]
  { return c->stop_reader_thread || !c->queue.empty(); };

  while (!c->stop_reader_thread)
  {
    if (c->queue.empty())
    {
      const bool idle_work = !c->path.empty() &&
          (c->loaded != -1 || !c->unsaved.empty() || !c->tidied);

      if (!idle_work)
      {
        c->request_cond.wait(lock, wake_up);
      }
      else if (!c->request_cond.wait_for(lock, IDLE_TIME, wake_up))
      {
        lock.unlock();
        save_unsaved(c);
        if (!c->tidied) tidy(c);
        c->tidied = true;
        unload_piece(c);
        lock.lock();
      }
      continue;
    }

    /* What is known comes first, reading the rest takes much longer. */
    if (c->new_requests)
    {
      const auto request = std::find_if(c->queue.begin(), c->queue.end(),
          [](const tag_request &r) { return r.state == REQUEST_NEW; });
      respond_from_piece(c, request->piece, lock);
      continue;
    }

    const tag_request request = std::move(c->queue.front());
    c->queue.pop_front();

    if (request.state != REQUEST_DONE)
    {
      lock.unlock();
      read_and_respond(c, request.file, request.tags_sel);
      lock.lock();
    }
  }

  lock.unlock();
  save_unsaved(c);

  logit("Exiting tags reader thread");
}

/* Prepare the cache in this folder, or remove it if it is not wanted. */
static void open_cache(struct tags_cache *c, const char *cache_dir,
                       bool enabled)
{
  const std::string dir = std::string(cache_dir) + "/";

  /* Left by versions which used Berkeley DB. */
  unlink((dir + "tags.db").c_str());
  unlink((dir + "mocf_version_tag").c_str());

  if (!enabled)
  {
    unlink((dir + CACHE_FILE).c_str());
    return;
  }

  if (mkdir(cache_dir, 0700) == -1 && errno != EEXIST)
  {
    error_errno("Failed to create directory for tags cache", errno);
    return;
  }

  c->path = dir + CACHE_FILE;
}

struct tags_cache *tags_cache_new(const char *cache_dir, bool enabled)
{
  assert(cache_dir != nullptr);

  struct tags_cache *result = new tags_cache;

  open_cache(result, cache_dir, enabled);
  result->reader_thread = std::thread(reader_thread, result);

  return result;
}

void tags_cache_free(struct tags_cache *c)
{
  assert(c != nullptr);

  {
    std::lock_guard<std::mutex> lock(c->mutex);
    c->stop_reader_thread = true;
    c->request_cond.notify_one();
  }

  if (c->reader_thread.joinable()) c->reader_thread.join();

  delete c;
}

void tags_cache_add_request(struct tags_cache *c, const SharedString &file,
                            int tags_sel)
{
  assert(c != nullptr);
  assert(!file.empty());

  debug("Request for tags for '%s'", file.c_str());

  const int number = piece_of(split_path(file).first);
  const bool look = !c->path.empty();

  std::lock_guard<std::mutex> lock(c->mutex);
  c->queue.push_back(
      {file, tags_sel, number, look ? REQUEST_NEW : REQUEST_MISSING});
  if (look) c->new_requests++;
  c->request_cond.notify_one();
}

/* Read tags for a file right now, without the cache. */
std::unique_ptr<struct file_tags> tags_read_now(const char *file, int tags_sel)
{
  assert(file != nullptr);

  debug("Immediate tags read for %s", file);

  return read_missing_tags(file, nullptr, tags_sel);
}

// EOF
