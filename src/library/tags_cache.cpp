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

#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <optional>
#include <memory>
#include <mutex>
#include <condition_variable>
#include <thread>
#include <string>
#include <deque>
#include <vector>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#ifdef HAVE_DB_H
#ifndef HAVE_U_INT
typedef unsigned char u_char;
typedef unsigned short u_short;
typedef unsigned int u_int;
typedef unsigned long int u_long;
#endif
#include <db.h>
#define STRERROR_FN bdb_strerror
#endif

#define DEBUG

#include "core/common.h"
#include "core/server.h"
#include "library/playlist.h"

#include "audio/decoder.h"
#include "library/files.h"
#include "library/tags_cache.h"
#include "core/log.h"
#include "audio/audio.h"

#ifdef HAVE_DB_H
#define DB_ONLY
#else
#define DB_ONLY ATTR_UNUSED
#endif

/* The name of the tags database in the cache directory. */
#define TAGS_DB "tags.db"

/* The name of the version tag file in the cache directory. */
#define MOC_VERSION_TAG "mocf_version_tag"

/* The maximum length of the version tag (including trailing nullptr). */
#define VERSION_TAG_MAX 64

/* Number used to create cache version tag to detect incompatibilities
 * between cache version stored on the disk and MOC/BerkeleyDB environment.
 *
 * If you modify the DB structure, increase this number.  You can also
 * temporarily set it to zero to disable cache activity during structural
 * changes which require multiple commits.
 */
#define CACHE_DB_FORMAT_VERSION 6

/* How frequently to flush the tags database to disk.  A value of zero
 * disables flushing. */
#define DB_SYNC_COUNT 5

/* Element of a requests queue. */
struct TagRequest {
    std::string file;
    int tags_sel;
};

struct tags_cache
{
  /* BerkeleyDB's stuff for storing cache. */
#ifdef HAVE_DB_H
  DB_ENV *db_env;
  DB *db;
  u_int32_t locker;
#endif

  int max_items; /* maximum number of items in the cache. */
  int nitems;    /* items in the cache, or -1 when not yet known. Only
                    ever an upper bound, because updating an existing key
                    inflates it and the next scan puts it right. */
  std::deque<TagRequest> queue; /* pending tag requests */
  int stop_reader_thread;      /* request for stopping read thread (if
                non-zero) */
  std::condition_variable request_cond; /* condition for signalizing new
          requests */
  std::mutex mutex;       /* mutex for all above data (except db because
                it's thread-safe) */
  std::thread reader_thread;     /* tid of the reading thread */
};

struct cache_record
{
  time_t mod_time; /* last modification time of the file */
  time_t atime;    /* Time of last access. */
  std::unique_ptr<file_tags> tags;
};

/* BerkleyDB-provided error code to description function wrapper. */
#ifdef HAVE_DB_H
static inline std::string bdb_strerror(int errnum)
{
  if (errnum > 0)
  {
    return xstrerror(errnum);
  }

  return db_strerror(errnum);
}
#endif


/* Serialize a cache entry for storage.  Takes the tags by reference rather
 * than a struct cache_record, since the caller (tags_cache_add) does not
 * own the file_tags it is asked to store and must not be tempted into
 * routing it through an owning pointer just to call this function. */
#ifdef HAVE_DB_H
static std::vector<char> cache_record_serialize(time_t mod_time, time_t atime,
                                                const struct file_tags &tags)
{
  size_t artist_len;
  size_t album_len;
  size_t title_len;
  size_t len;

  artist_len = tags.artist.size();
  album_len  = tags.album.size();
  title_len  = tags.title.size();

  len = sizeof(mod_time) + sizeof(atime) +
        sizeof(size_t) * 3 /* lengths of title, artist, time. */
        + artist_len + album_len + title_len + sizeof(tags.track)
        + sizeof(tags.year) + sizeof(tags.time);

  std::vector<char> buf(len);
  char *p = buf.data();

  memcpy(p, &mod_time, sizeof(mod_time));
  p += sizeof(mod_time);

  memcpy(p, &atime, sizeof(atime));
  p += sizeof(atime);

  memcpy(p, &artist_len, sizeof(artist_len));
  p += sizeof(artist_len);
  if (artist_len)
  {
    std::memcpy(p, tags.artist.c_str(), artist_len);
    p += artist_len;
  }

  memcpy(p, &album_len, sizeof(album_len));
  p += sizeof(album_len);
  if (album_len)
  {
    std::memcpy(p, tags.album.c_str(), album_len);
    p += album_len;
  }

  memcpy(p, &title_len, sizeof(title_len));
  p += sizeof(title_len);
  if (title_len)
  {
    std::memcpy(p, tags.title.c_str(), title_len);
    p += title_len;
  }

  memcpy(p, &tags.track, sizeof(tags.track));
  p += sizeof(tags.track);

  memcpy(p, &tags.year, sizeof(tags.year));
  p += sizeof(tags.year);

  memcpy(p, &tags.time, sizeof(tags.time));
  p += sizeof(tags.time);

  return buf;
}
#endif

#ifdef HAVE_DB_H
static int cache_record_deserialize(struct cache_record *rec,
                                    const char *serialized, size_t size,
                                    int skip_tags)
{
  const char *p = serialized;
  size_t bytes_left = size;
  size_t str_len;

  assert(rec != nullptr);
  assert(serialized != nullptr);

  if (!skip_tags)
  {
    rec->tags = std::make_unique<file_tags>();
  }
  else
  {
    rec->tags.reset();
  }

#define extract_num(var)                                                       \
  do                                                                           \
  {                                                                            \
    if (bytes_left < sizeof(var))                                              \
      goto err;                                                                \
    memcpy(&var, p, sizeof(var));                                              \
    bytes_left -= sizeof(var);                                                 \
    p += sizeof(var);                                                          \
  } while (0)

#define extract_str(var)                                                       \
  do                                                                           \
  {                                                                            \
    if (bytes_left < sizeof(str_len))                                          \
      goto err;                                                                \
    memcpy(&str_len, p, sizeof(str_len));                                      \
    p += sizeof(str_len);                                                      \
    if (bytes_left < str_len)                                                  \
      goto err;                                                                \
    (var).assign(p, str_len);                                                  \
    p += str_len;                                                              \
  } while (0)

  extract_num(rec->mod_time);
  extract_num(rec->atime);

  if (!skip_tags)
  {
    extract_str(rec->tags->artist);
    extract_str(rec->tags->album);
    extract_str(rec->tags->title);
    extract_num(rec->tags->track);
    extract_num(rec->tags->year);
    extract_num(rec->tags->time);

    if (!rec->tags->title.empty())
    {
      rec->tags->filled |= TAGS_COMMENTS;
    }
    else
    {
      rec->tags->artist.clear();
      rec->tags->album.clear();
    }

    if (rec->tags->time >= 0)
    {
      rec->tags->filled |= TAGS_TIME;
    }
  }

  return 1;

err:
  logit("Cache record deserialization error at %tdB", p - serialized);
  rec->tags.reset();
  return 0;
}
#endif

/* Berkeley DB's DB_DBT_MALLOC flag tells the library to allocate the DBT's
 * data buffer with malloc(); the caller owns it and must free() it. This
 * guard does that on scope exit (including exceptions from fatal(), which
 * throws), instead of relying on an explicit free() at the end of the
 * function reliably being reached. */
#ifdef HAVE_DB_H
class DbtGuard
{
public:
  explicit DbtGuard(DBT &dbt) : dbt_(dbt) {}
  ~DbtGuard()
  {
    if (dbt_.data) free(dbt_.data);
  }
  DbtGuard(const DbtGuard &) = delete;
  DbtGuard &operator=(const DbtGuard &) = delete;

private:
  DBT &dbt_;
};
#endif

/* A held record lock has the same hazard as the DBT above, with a worse
 * consequence.  If fatal() throws past an explicit lock_put(), the locker
 * keeps the lock for the life of the process, and Berkeley DB then wedges
 * on shutdown building a report of the locks still held. */
#ifdef HAVE_DB_H
class DbLockGuard
{
public:
  DbLockGuard(DB_ENV *env, DB_LOCK &lock) : env_(env), lock_(lock) {}
  ~DbLockGuard()
  {
    /* Must not throw: this can run while an exception is already on its way
     * out, where throwing again would terminate the process. */
    if (env_) (void)env_->lock_put(env_, &lock_);
  }

  /* Release on the normal path, where the caller can still report failure. */
  int release()
  {
    DB_ENV *env = env_;
    env_ = nullptr;
    return env->lock_put(env, &lock_);
  }

  DbLockGuard(const DbLockGuard &) = delete;
  DbLockGuard &operator=(const DbLockGuard &) = delete;

private:
  DB_ENV *env_;
  DB_LOCK &lock_;
};
#endif

/* A cursor holds read locks of its own, so leaving one open on the way out
 * of a function reaches the same shutdown wedge as a leaked record lock. */
#ifdef HAVE_DB_H
class DbCursorGuard
{
public:
  explicit DbCursorGuard(DBC *cur) : cur_(cur) {}
  ~DbCursorGuard() { close(); }
  void close()
  {
    if (!cur_) return;
#if DB_VERSION_MAJOR == 4 && DB_VERSION_MINOR < 6
    (void)cur_->c_close(cur_);
#else
    (void)cur_->close(cur_);
#endif
    cur_ = nullptr;
  }
  DbCursorGuard(const DbCursorGuard &) = delete;
  DbCursorGuard &operator=(const DbCursorGuard &) = delete;

private:
  DBC *cur_;
};
#endif

/* This function ensures that a DB function takes place while holding a
 * database record lock.  It also provides an initialised database thang
 * for the key and record.
 *
 * fn must accept (struct tags_cache *, const char *file, int tags_sel,
 * int notify, DBT *key, DBT *record) and must not acquire or release DB
 * locks itself.  It is a template rather than a void*-returning function
 * pointer so that each caller's return type -- an owning
 * std::unique_ptr<file_tags> for locked_read_add, a plain bool for
 * locked_add_request -- comes back typed, instead of being multiplexed
 * through void* (which previously relied on nullptr/(void*)1 as an ad hoc
 * boolean and a raw ownership-transferring pointer sharing one type). */
#ifdef HAVE_DB_H
template <typename Fn>
static auto with_db_lock(Fn fn, struct tags_cache *c, const char *file,
                         int tags_sel, int notify)
{
  int rc;
  DB_LOCK lock;
  DBT key, record;

  assert(c->db_env != nullptr);

  memset(&key, 0, sizeof(key));
  key.data = const_cast<char *>(file);
  key.size = strlen(file);

  memset(&record, 0, sizeof(record));
  record.flags = DB_DBT_MALLOC;
  DbtGuard record_guard(record);

  rc = c->db_env->lock_get(c->db_env, c->locker, 0, &key, DB_LOCK_WRITE, &lock);
  if (rc)
  {
    fatal("Can't get DB lock: %s", db_strerror(rc));
  }
  DbLockGuard lock_guard(c->db_env, lock);

  auto result = fn(c, file, tags_sel, notify, &key, &record);

  rc = lock_guard.release();
  if (rc)
  {
    fatal("Can't release DB lock: %s", db_strerror(rc));
  }

  return result;
}
#endif

#ifdef HAVE_DB_H
static void tags_cache_remove_rec(struct tags_cache *c, const char *fname)
{
  DBT key;
  int ret;

  assert(fname != nullptr);

  debug("Removing %s from the cache...", fname);

  memset(&key, 0, sizeof(key));
  key.data = const_cast<char *>(fname);
  key.size = strlen(fname);

  ret = c->db->del(c->db, nullptr, &key, 0);
  if (ret)
  {
    logit("Can't remove item for %s from the cache: %s", fname,
          db_strerror(ret));
  }
}
#endif

/* Remove the one element of the cache based on it's access time. */
#ifdef HAVE_DB_H
static void tags_cache_gc(struct tags_cache *c)
{
  /* Called on every add, so do nothing at all while the cache is known
   * to be under the limit. Only once it reaches the limit is the walk
   * below worth paying for, and that walk re-establishes the count. */
  if (c->nitems >= 0 && c->nitems < c->max_items)
  {
    return;
  }

  DBC *cur;
  DBT key;
  DBT serialized_cache_rec;
  int ret;
  std::optional<std::string> last_referenced;
  time_t last_referenced_atime = time(nullptr) + 1;
  int nitems = 0;

  c->db->cursor(c->db, nullptr, &cur, 0);
  DbCursorGuard cur_guard(cur);

  memset(&key, 0, sizeof(key));
  memset(&serialized_cache_rec, 0, sizeof(serialized_cache_rec));

  key.flags = DB_DBT_MALLOC;
  serialized_cache_rec.flags = DB_DBT_MALLOC;

  while (true)
  {
    struct cache_record rec;

#if DB_VERSION_MAJOR == 4 && DB_VERSION_MINOR < 6
    ret = cur->c_get(cur, &key, &serialized_cache_rec, DB_NEXT);
#else
    ret = cur->get(cur, &key, &serialized_cache_rec, DB_NEXT);
#endif

    if (ret != 0)
    {
      break;
    }

    DbtGuard key_guard(key);
    DbtGuard rec_guard(serialized_cache_rec);

    if (cache_record_deserialize(&rec, static_cast<const char *>(serialized_cache_rec.data),
                                 serialized_cache_rec.size, 1) &&
        rec.atime < last_referenced_atime)
    {
      last_referenced_atime = rec.atime;
      last_referenced = std::string(static_cast<const char *>(key.data),
                                    key.size);
    }

    // TODO: remove objects with serialization error.

    nitems++;
  }

  if (ret != DB_NOTFOUND)
  {
    log_errno("Searching for element to remove failed (cursor)", ret);
  }

  debug("Elements in cache: %d (limit %d)", nitems, c->max_items);

  c->nitems = nitems;

  /* The removal could wait forever for a lock that the cursor holds. */
  cur_guard.close();

  if (last_referenced)
  {
    if (nitems >= c->max_items)
    {
      tags_cache_remove_rec(c, last_referenced->c_str());
      c->nitems--;
    }
  }
  else
  {
    debug("Cache empty");
  }
}
#endif

/* Synchronize cache every DB_SYNC_COUNT updates. */
#ifdef HAVE_DB_H
static void tags_cache_sync(struct tags_cache *c)
{
  static int sync_count = 0;

  if (DB_SYNC_COUNT == 0)
  {
    return;
  }

  sync_count += 1;
  if (sync_count >= DB_SYNC_COUNT)
  {
    sync_count = 0;
    c->db->sync(c->db, 0);
  }
}
#endif

/* Add this tags object for the file to the cache. */
#ifdef HAVE_DB_H
static void tags_cache_add(struct tags_cache *c, const char *file, DBT *key,
                           struct file_tags *tags)
{
  DBT data;
  int ret;

  assert(tags != nullptr);

  debug("Adding/updating cache object");

  time_t mod_time = get_mtime(file);
  time_t atime = time(nullptr);

  std::vector<char> serialized_cache_rec =
      cache_record_serialize(mod_time, atime, *tags);

  memset(&data, 0, sizeof(data));
  data.data = serialized_cache_rec.data();
  data.size = serialized_cache_rec.size();

  tags_cache_gc(c);

  ret = c->db->put(c->db, nullptr, key, &data, 0);
  if (ret)
  {
    error_errno("DB put error", ret);
  }
  else if (c->nitems >= 0)
  {
    c->nitems++;
  }

  tags_cache_sync(c);
}
#endif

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

/* Read the selected tags for this file and add it to the cache. */
#ifdef HAVE_DB_H
static std::unique_ptr<file_tags> locked_read_add(struct tags_cache *c,
                                                   const char *file,
                                                   const int tags_sel,
                                                   const int notify, DBT *key,
                                                   DBT *serialized_cache_rec)
{
  int ret;
  std::unique_ptr<file_tags> tags;

  assert(c->db != nullptr);

  ret = c->db->get(c->db, nullptr, key, serialized_cache_rec, 0);
  if (ret && ret != DB_NOTFOUND)
  {
    log_errno("Cache DB get error", ret);
  }

  /* If this entry is already present in the cache, we have 3 options:
   * we must read different tags (TAGS_*) or the tags are outdated
   * or this is a synchronous (non-notify) read */
  if (ret == 0)
  {
    struct cache_record rec;

    if (cache_record_deserialize(&rec, static_cast<const char *>(serialized_cache_rec->data),
                                 serialized_cache_rec->size, 0))
    {
      time_t curr_mtime = get_mtime(file);

      if (rec.mod_time != curr_mtime)
      {
        debug("Tags in the cache are outdated");
        rec.tags.reset(); /* remove them and reread tags */
      }
      else if ((rec.tags->filled & tags_sel) == tags_sel && !notify)
      {
        debug("Tags are in the cache.");
        return std::move(rec.tags);
      }
      else
      {
        debug("Tags in the cache are not what we want");
        tags = std::move(rec.tags); /* read additional tags */
      }
    }
  }

  tags = read_missing_tags(file, std::move(tags), tags_sel);

  /* A file whose real format differs from its extension, or which no
   * decoder can read at all, is not written to the cache: neither flag is
   * part of the serialized record, so caching would drop it on the next
   * run. Re-detecting costs a single header read (plus one failed open
   * for unreadable files) and only ever happens for such files. */
  if (tags->real_format.empty() && !tags->unreadable)
  {
    tags_cache_add(c, file, key, tags.get());
  }

  return tags;
}
#endif

/* Read the selected tags for this file and add it to the cache.
 * If notify is true, the server is notified using tags_response().
 * If notify is false, a copy of file_tags is returned. */
static struct file_tags *tags_cache_read_add(struct tags_cache *c DB_ONLY,
                                             const char *file, int tags_sel,
                                             int notify)
{
  std::unique_ptr<file_tags> tags;

  assert(file != nullptr);

  debug("Getting tags for %s", file);

#ifdef HAVE_DB_H
  if (c->max_items)
  {
    tags = with_db_lock(locked_read_add, c, file, tags_sel, notify);
  }
  else
#endif
    tags = read_missing_tags(file, nullptr, tags_sel);

  if (notify)
  {
    tags_response(file, tags.get());
    return nullptr;
  }

  /* TODO: Remove the oldest items from the cache if we exceeded the maximum
   * cache size */

  return tags.release();
}

static void reader_thread(struct tags_cache *c)
{
  logit("Tags reader thread started");

  std::unique_lock<std::mutex> lock(c->mutex);

  while (!c->stop_reader_thread)
  {
    std::string request_file;
    int tags_sel = 0;

    if (c->queue.empty())
    {
      debug("Queue empty, waiting");
      c->request_cond.wait(lock);
      continue;
    }

    request_file = c->queue.front().file;
    tags_sel = c->queue.front().tags_sel;
    c->queue.pop_front();
    lock.unlock();

    if (!request_file.empty())
      tags_cache_read_add(c, request_file.c_str(), tags_sel, 1);

    lock.lock();
  }

  logit("Exiting tags reader thread");
}

struct tags_cache *tags_cache_new(size_t max_size)
{
  struct tags_cache *result;

  result = new tags_cache;

#ifdef HAVE_DB_H
  result->db_env = nullptr;
  result->db = nullptr;
#endif


  result->nitems = -1;

#if CACHE_DB_FORMAT_VERSION
  result->max_items = max_size;
#else
  result->max_items = 0;
#endif
  result->stop_reader_thread = 0;

  result->reader_thread = std::thread(reader_thread, result);

  return result;
}

void tags_cache_free(struct tags_cache *c)
{
  assert(c != nullptr);

  {
    std::lock_guard<std::mutex> lock(c->mutex);
    c->stop_reader_thread = 1;
    c->request_cond.notify_one();
  }

  /* Wait for the reader thread to actually exit before touching db/db_env/
   * locker below. It may be mid-request right now; closing the environment
   * or freeing the locker out from under it corrupts BDB's internal state
   * (BDB2060: "Freeing locker with locks held") and crashes. */
  if (c->reader_thread.joinable()) c->reader_thread.join();

#ifdef HAVE_DB_H
  if (c->db)
  {
#ifndef NDEBUG
    c->db->set_errcall(c->db, nullptr);
    c->db->set_msgcall(c->db, nullptr);
    c->db->set_paniccall(c->db, nullptr);
#endif
    c->db->close(c->db, 0);
    c->db = nullptr;
  }
#endif

#ifdef HAVE_DB_H
  if (c->db_env)
  {
    c->db_env->lock_id_free(c->db_env, c->locker);
#ifndef NDEBUG
    c->db_env->set_errcall(c->db_env, nullptr);
    c->db_env->set_msgcall(c->db_env, nullptr);
    c->db_env->set_paniccall(c->db_env, nullptr);
#endif
    c->db_env->close(c->db_env, 0);
    c->db_env = nullptr;
  }
#endif

  c->queue.clear();

  delete c;
}

#ifdef HAVE_DB_H
static bool locked_add_request(struct tags_cache *c, const char *file,
                               int tags_sel, int notify, DBT *key,
                               DBT *serialized_cache_rec)
{
  int db_ret;
  struct cache_record rec;

  assert(c->db);

  db_ret = c->db->get(c->db, nullptr, key, serialized_cache_rec, 0);

  if (db_ret == DB_NOTFOUND)
  {
    return false;
  }

  if (db_ret)
  {
    error_errno("Cache DB search error", db_ret);
    return false;
  }

  if (cache_record_deserialize(&rec, static_cast<const char *>(serialized_cache_rec->data),
                               serialized_cache_rec->size, 0))
  {
    if (rec.mod_time == get_mtime(file) &&
        (rec.tags->filled & tags_sel) == tags_sel)
    {
      tags_response(file, rec.tags.get());
      debug("Tags are present in the cache");
      return true;
    }

    debug("Found outdated or incomplete tags in the cache");
  }

  return false;
}
#endif

void tags_cache_add_request(struct tags_cache *c, const char *file,
                            int tags_sel)
{
  bool found = false;

  assert(c != nullptr);
  assert(file != nullptr);

  debug("Request for tags for '%s'", file);

#ifdef HAVE_DB_H
  if (c->max_items)
  {
    found = with_db_lock(locked_add_request, c, file, tags_sel, 1);
  }
#endif

  if (!found)
  {
    std::lock_guard<std::mutex> lock(c->mutex);
    c->queue.push_back({file, tags_sel});
    c->request_cond.notify_one();
  }
}

void tags_cache_clear_queue(struct tags_cache *c)
{
  assert(c != nullptr);

  std::lock_guard<std::mutex> lock(c->mutex);
  c->queue.clear();
  debug("Cleared tags request queue");
}

/* Remove all pending requests from the queue up to the request associated
 * with the given file. */
void tags_cache_clear_up_to(struct tags_cache *c, const char *file)
{
  assert(c != nullptr);
  assert(file != nullptr);

  std::lock_guard<std::mutex> lock(c->mutex);
  debug("Removing requests up to file %s", file);
  while (!c->queue.empty())
  {
    std::string f = c->queue.front().file;
    c->queue.pop_front();
    if (f == file) break;
  }
}

#if defined(HAVE_DB_H) && !defined(NDEBUG)
static void db_err_cb(const DB_ENV *unused ATTR_UNUSED, const char *errpfx,
                      const char *msg)
{
  assert(msg);

  if (errpfx && errpfx[0])
  {
    logit("BDB said: %s: %s", errpfx, msg);
  }
  else
  {
    logit("BDB said: %s", msg);
  }
}
#endif

#if defined(HAVE_DB_H) && !defined(NDEBUG)
static void db_msg_cb(const DB_ENV *unused ATTR_UNUSED, const char *msg_pfx,
                      const char *msg)
{
  assert(msg);

  if (msg_pfx && msg_pfx[0])
  {
    logit("BDB said: %s: %s", msg_pfx, msg);
  }
  else
  {
    logit("BDB said: %s", msg);
  }
}
#endif

#if defined(HAVE_DB_H) && !defined(NDEBUG)
static void db_panic_cb(DB_ENV *unused ATTR_UNUSED, int errval)
{
  log_errno("BDB said", errval);
}
#endif

/* Purge content of a directory. */
#ifdef HAVE_DB_H
static int purge_directory(const char *dir_path)
{
  DIR *dir;
  struct dirent *d;

  logit("Purging %s...", dir_path);

  dir = opendir(dir_path);
  if (!dir)
  {
    std::string err = xstrerror(errno);
    logit("Can't open directory %s: %s", dir_path, err.c_str());
    return 0;
  }

  while ((d = readdir(dir)))
  {
    struct stat st;

    if (!strcmp(d->d_name, ".") || !strcmp(d->d_name, ".."))
    {
      continue;
    }

    std::string fpath = std::string(dir_path) + "/" + d->d_name;

    if (stat(fpath.c_str(), &st) < 0)
    {
      std::string err = xstrerror(errno);
      logit("Can't stat %s: %s", fpath.c_str(), err.c_str());
      closedir(dir);
      return 0;
    }

    if (S_ISDIR(st.st_mode))
    {
      if (!purge_directory(fpath.c_str()))
      {
        closedir(dir);
        return 0;
      }

      logit("Removing directory %s...", fpath.c_str());
      if (rmdir(fpath.c_str()) < 0)
      {
        std::string err = xstrerror(errno);
        logit("Can't remove %s: %s", fpath.c_str(), err.c_str());
        closedir(dir);
        return 0;
      }
    }
    else
    {
      logit("Removing file %s...", fpath.c_str());

      if (unlink(fpath.c_str()) < 0)
      {
        std::string err = xstrerror(errno);
        logit("Can't remove %s: %s", fpath.c_str(), err.c_str());
        closedir(dir);
        return 0;
      }
    }
  }

  closedir(dir);
  return 1;
}
#endif

/* Create a MOC/db version string.
 *
 * @param buf Output buffer (at least VERSION_TAG_MAX chars long)
 */
#ifdef HAVE_DB_H
static const char *create_version_tag(char *buf)
{
  int db_major;
  int db_minor;

  db_version(&db_major, &db_minor, nullptr);

#ifdef PACKAGE_REVISION
  snprintf(buf, VERSION_TAG_MAX, "%d %d %d r%s", CACHE_DB_FORMAT_VERSION,
           db_major, db_minor, PACKAGE_REVISION);
#else
  snprintf(buf, VERSION_TAG_MAX, "%d %d %d", CACHE_DB_FORMAT_VERSION, db_major,
           db_minor);
#endif

  return buf;
}
#endif

/* Check version of the cache directory.  If it was created
 * using format not handled by this version of MOC, return 0. */
#ifdef HAVE_DB_H
static int cache_version_matches(const char *cache_dir)
{
  char disk_version_tag[VERSION_TAG_MAX];
  ssize_t rres;
  FILE *f;
  int compare_result = 0;

  std::string fname =
      std::string(cache_dir) + "/" + MOC_VERSION_TAG;

  f = fopen(fname.c_str(), "r");
  if (!f)
  {
    logit("No %s in cache directory", MOC_VERSION_TAG);
    return 0;
  }

  rres = fread(disk_version_tag, 1, sizeof(disk_version_tag) - 1, f);
  if (rres == sizeof(disk_version_tag) - 1)
  {
    logit("On-disk version tag too long");
  }
  else
  {
    char *ptr, cur_version_tag[VERSION_TAG_MAX];

    disk_version_tag[rres] = '\0';
    ptr = strrchr(disk_version_tag, '\n');
    if (ptr)
    {
      *ptr = '\0';
    }
    ptr = strrchr(disk_version_tag, ' ');
    if (ptr && ptr[1] == 'r')
    {
      *ptr = '\0';
    }

    create_version_tag(cur_version_tag);
    ptr = strrchr(cur_version_tag, '\n');
    if (ptr)
    {
      *ptr = '\0';
    }
    ptr = strrchr(cur_version_tag, ' ');
    if (ptr && ptr[1] == 'r')
    {
      *ptr = '\0';
    }

    compare_result = !strcmp(disk_version_tag, cur_version_tag);
  }

  fclose(f);

  return compare_result;
}
#endif

#ifdef HAVE_DB_H
static void write_cache_version(const char *cache_dir)
{
  char cur_version_tag[VERSION_TAG_MAX];
  FILE *f;
  int rc;

  std::string fname = std::string(cache_dir) + "/" + MOC_VERSION_TAG;

  f = fopen(fname.c_str(), "w");
  if (!f)
  {
    log_errno("Error opening cache", errno);
    return;
  }

  create_version_tag(cur_version_tag);
  rc = fwrite(cur_version_tag, strlen(cur_version_tag), 1, f);
  if (rc != 1)
  {
    logit("Error writing cache version tag: %d", rc);
  }

  fclose(f);
}
#endif

/* Make sure that the cache directory exists and clear it if necessary. */
#ifdef HAVE_DB_H
static int prepare_cache_dir(const char *cache_dir)
{
  if (mkdir(cache_dir, 0700) == 0)
  {
    write_cache_version(cache_dir);
    return 1;
  }

  if (errno != EEXIST)
  {
    error_errno("Failed to create directory for tags cache", errno);
    return 0;
  }

  if (!cache_version_matches(cache_dir))
  {
    logit("Tags cache directory is the wrong version, purging....");

    if (!purge_directory(cache_dir))
    {
      return 0;
    }
    write_cache_version(cache_dir);
  }

  return 1;
}
#endif

void tags_cache_load(struct tags_cache *c DB_ONLY,
                     const char *cache_dir DB_ONLY)
{
  assert(c != nullptr);
  assert(cache_dir != nullptr);

#ifdef HAVE_DB_H
  int ret;

  if (!c->max_items)
  {
    return;
  }

  if (!prepare_cache_dir(cache_dir))
  {
    error("Can't prepare cache directory!");
    goto err;
  }

  ret = db_env_create(&c->db_env, 0);
  if (ret)
  {
    error_errno("Can't create DB environment", ret);
    goto err;
  }

#ifndef NDEBUG
  c->db_env->set_errcall(c->db_env, db_err_cb);
  c->db_env->set_msgcall(c->db_env, db_msg_cb);
  ret = c->db_env->set_paniccall(c->db_env, db_panic_cb);
  if (ret)
  {
    logit("Could not set DB panic callback");
  }
#endif

  ret = c->db_env->open(
      c->db_env, cache_dir,
      DB_CREATE | DB_PRIVATE | DB_INIT_MPOOL | DB_THREAD | DB_INIT_LOCK, 0);
  if (ret)
  {
    error("Can't open DB environment (%s): %s", cache_dir, db_strerror(ret));
    goto err;
  }

  ret = c->db_env->lock_id(c->db_env, &c->locker);
  if (ret)
  {
    error_errno("Failed to get DB locker", ret);
    goto err;
  }

  ret = db_create(&c->db, c->db_env, 0);
  if (ret)
  {
    error_errno("Failed to create cache db", ret);
    goto err;
  }

#ifndef NDEBUG
  c->db->set_errcall(c->db, db_err_cb);
  c->db->set_msgcall(c->db, db_msg_cb);
  ret = c->db->set_paniccall(c->db, db_panic_cb);
  if (ret)
  {
    logit("Could not set DB panic callback");
  }
#endif

  ret = c->db->open(c->db, nullptr, TAGS_DB, nullptr, DB_BTREE, DB_CREATE | DB_THREAD,
                    0);
  if (ret)
  {
    error_errno("Failed to open (or create) tags cache db", ret);
    goto err;
  }

  return;

err:
  if (c->db)
  {
#ifndef NDEBUG
    c->db->set_errcall(c->db, nullptr);
    c->db->set_msgcall(c->db, nullptr);
    c->db->set_paniccall(c->db, nullptr);
#endif
    c->db->close(c->db, 0);
    c->db = nullptr;
  }
  if (c->db_env)
  {
#ifndef NDEBUG
    c->db_env->set_errcall(c->db_env, nullptr);
    c->db_env->set_msgcall(c->db_env, nullptr);
    c->db_env->set_paniccall(c->db_env, nullptr);
#endif
    c->db_env->close(c->db_env, 0);
    c->db_env = nullptr;
  }
  c->max_items = 0;
  error("Failed to initialise tags cache: caching disabled");
#endif
}

/* Immediately read tags for a file bypassing the request queue. */
struct file_tags *tags_cache_get_immediate(struct tags_cache *c,
                                           const char *file, int tags_sel)
{
  struct file_tags *tags;

  assert(c != nullptr);
  assert(file != nullptr);

  debug("Immediate tags read for %s", file);

  tags = tags_cache_read_add(c, file, tags_sel, 0);

  return tags;
}

// EOF
