// src/library/playlist.cpp
// SPDX-License-Identifier: GPL-3.0-or-later
//
// mocf - Music on Console Framebuffer
// Author of title building code: Florian Kriener <me@leflo.de>
// Contributors:
// - Florian Kriener <me@leflo.de> - title building code
// - Kamil Tarkowski <kamilt@interia.pl> - plist_prev()
// Copyright (C) 2004,2005 Damian Pietras <daper@daper.net>
//
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string>
#include <utility>
#include <vector>
#include <algorithm>

#define DEBUG

#include "core/common.h"
#include "library/playlist.h"
#include "core/log.h"
#include "core/options.h"
#include "library/files.h"

#include "utils/utf8.h"

/* Initial size of the table */
#define INIT_SIZE 64

/* copy or move missing tags from src to dst */
void tags_update(struct file_tags *dst, struct file_tags *src, int move)
{
  assert(dst && src);

  if (!(dst->filled & TAGS_COMMENTS) && (src->filled & TAGS_COMMENTS))
  {
    assert(dst->title.empty() && dst->artist.empty() && dst->album.empty());

    dst->track = src->track;
    dst->year = src->year;

    if (move)
    {
      dst->title = std::move(src->title);
      dst->artist = std::move(src->artist);
      dst->album = std::move(src->album);
      src->filled &= ~TAGS_COMMENTS;
    }
    else
    {
      dst->title = src->title;
      dst->artist = src->artist;
      dst->album = src->album;
    }
    dst->filled |= TAGS_COMMENTS;
  }
  if (!(dst->filled & TAGS_TIME) && (src->filled & TAGS_TIME))
  {
    dst->time = src->time;
    dst->filled |= TAGS_TIME;
  }
  if (dst->real_format.empty() && !src->real_format.empty())
  {
    dst->real_format = src->real_format;
  }
  if (src->unreadable)
  {
    dst->unreadable = true;
  }
}


/* Return 1 if an item has 'deleted' flag. */
int plist_deleted(const struct plist *plist, const int num)
{
  assert(in_range(num, plist->items.size()));

  return plist->items[num].deleted;
}

plist::plist()
{
  items.reserve(INIT_SIZE);
}

/* Create a new playlist item with empty fields. */
/* Add a file to the list. Return the index of the item. */
int plist_add(struct plist *plist, const char *file_name)
{
  assert(plist != nullptr);

  int new_idx = static_cast<int>(plist->items.size());

  plist->items.emplace_back();
  plist_item &item = plist->items.back();

  item.file      = file_name ? file_name : "";
  item.type      = file_name ? file_type(file_name) : F_OTHER;
  item.deleted   = 0;
  item.tags      = nullptr;
  item.mtime     = file_name ? get_mtime(file_name) : static_cast<time_t>(-1);
  item.queue_pos = 0;

  if (file_name)
  {
    plist->search_tree[file_name] = new_idx;
  }

  plist->not_deleted++;

  return new_idx;
}

/* Copy all fields of item src to dst. */
void plist_item_copy(struct plist_item *dst, const struct plist_item *src)
{
  dst->file       = src->file;
  dst->type       = src->type;
  dst->title_file = src->title_file;
  dst->title_tags = src->title_tags;
  dst->mtime      = src->mtime;
  dst->queue_pos  = src->queue_pos;

  if (src->tags)
  {
    dst->tags = std::make_unique<file_tags>(*src->tags);
  }
  else
  {
    dst->tags.reset();
  }

  dst->deleted = src->deleted;
}

/* Get the pointer to the element on the playlist.
 * If the item number is not valid, return nullptr.
 * Returned memory is malloced.
 */
std::string plist_get_file(const struct plist *plist, int i)
{
  assert(i >= 0);
  assert(plist != nullptr);

  if (i < static_cast<int>(plist->items.size()))
  {
    return plist->items[i].file;
  }

  return {};
}

/* Get the number of the next item on the list (skipping deleted items).
 * If num == -1, get the first item.
 * Return -1 if there are no items left.
 */
int plist_next(struct plist *plist, int num)
{
  int i = num + 1;

  assert(plist != nullptr);
  assert(num >= -1);

  while (i < static_cast<int>(plist->items.size()) && plist->items[i].deleted)
  {
    i++;
  }

  return i < static_cast<int>(plist->items.size()) ? i : -1;
}

/* Get the number of the previous item on the list (skipping deleted items).
 * If num == -1, get the first item.
 * Return -1 if it is the beginning of the playlist.
 */
int plist_prev(struct plist *plist, int num)
{
  int i = num - 1;

  assert(plist != nullptr);
  assert(num >= -1);

  while (i >= 0 && plist->items[i].deleted)
  {
    i--;
  }

  return i >= 0 ? i : -1;
}

/* Clear the list. */
void plist_clear(struct plist *plist)
{
  assert(plist != nullptr);

  plist->items.clear();
  plist->not_deleted = 0;
  plist->search_tree.clear();
  plist->total_time = 0;
  plist->items_with_time = 0;
}

/* Order two files by folder, album, track number and name. */
static bool track_less(const plist_item &a, const plist_item &b)
{
  static const file_tags no_tags{};
  const file_tags &tags_a = a.tags ? *a.tags : no_tags;
  const file_tags &tags_b = b.tags ? *b.tags : no_tags;
  const std::string dir_a = a.file.substr(0, a.file.rfind('/'));
  const std::string dir_b = b.file.substr(0, b.file.rfind('/'));

  if (dir_a != dir_b)
  {
    return compare_paths(dir_a, dir_b) < 0;
  }

  /* Files without an album or a track number go after those with one. */
  if (tags_a.album != tags_b.album)
  {
    return tags_b.album.empty() ||
           (!tags_a.album.empty() &&
            compare_names(tags_a.album, tags_b.album) < 0);
  }

  if (tags_a.track != tags_b.track)
  {
    return tags_b.track == -1 ||
           (tags_a.track != -1 && tags_a.track < tags_b.track);
  }

  return compare_paths(a.file, b.file) < 0;
}

/* Put the playlist in the given order. */
void plist_sort(struct plist *plist, const enum sort_order order)
{
  std::erase_if(plist->items,
                [](const plist_item &item) { return item.deleted; });
  std::sort(plist->items.begin(), plist->items.end(),
            [order](const plist_item &a, const plist_item &b)
            {
              if (order == SORT_TRACK)
              {
                return track_less(a, b);
              }
              if (order == SORT_DATE && a.mtime != b.mtime)
              {
                return a.mtime > b.mtime;
              }
              return compare_paths(a.file, b.file) < 0;
            });

  plist->not_deleted = static_cast<int>(plist->items.size());
  plist->search_tree.clear();
  plist->total_time = 0;
  plist->items_with_time = 0;

  for (int i = 0; i < plist->not_deleted; i++)
  {
    plist->search_tree[plist->items[i].file] = i;

    if (plist->items[i].tags && plist->items[i].tags->time != -1)
    {
      plist->total_time += plist->items[i].tags->time;
      plist->items_with_time++;
    }
  }
}

/* Find an item in the list.  Return the index or -1 if not found. */
int plist_find_fname(struct plist *plist, const char *file)
{
  assert(plist != nullptr);
  assert(file != nullptr);

  auto it = plist->search_tree.find(file);

  if (it == plist->search_tree.end())
  {
    return -1;
  }

  return !plist_deleted(plist, it->second) ? it->second : -1;
}

/* Find an item in the list; also find deleted items.  If there is more than
 * one item for this file, return the non-deleted one or, if all are deleted,
 * return the last of them.  Return the index or -1 if not found. */
int plist_find_del_fname(const struct plist *plist, const char *file)
{
  int i;
  int item = -1;

  assert(plist != nullptr);

  for (i = 0; i < static_cast<int>(plist->items.size()); i++)
  {
    if (!plist->items[i].file.empty() && plist->items[i].file == file)
    {
      if (item == -1 || plist_deleted(plist, item))
      {
        item = i;
      }
    }
  }

  return item;
}

/* Returns the next filename that is a dead entry, or nullptr if there are none
 * left.
 *
 * It will set the index on success.
 */
const char *plist_get_next_dead_entry(const struct plist *plist,
                                      int *last_index)
{
  int i;

  assert(last_index != nullptr);
  assert(plist != nullptr);

  for (i = *last_index; i < static_cast<int>(plist->items.size()); i++)
  {
    if (!plist->items[i].file.empty() && !plist_deleted(plist, i) &&
        !can_read_file(plist->items[i].file.c_str()))
    {
      *last_index = i + 1;
      return plist->items[i].file.c_str();
    }
  }

  return nullptr;
}

/* Thrown on a malformed FormatString and caught in build_title_with_format,
 * which unwinds the nested parse loops without ending the program. */
struct BadTitleFormat
{
};

static std::optional<std::string> title_expn_subs(char fmt,
                                                   const struct file_tags *tags)
{
  switch (fmt)
  {
    case 'n':
      if (!tags || tags->track == -1)
      {
        break;
      }
      return std::to_string(tags->track);
    case 'y':
      if (!tags || tags->year == -1)
      {
        break;
      }
      return std::to_string(tags->year);
    case 'a':
      return (tags && !tags->artist.empty())
                 ? std::optional<std::string>(tags->artist)
                 : std::nullopt;
    case 'A':
      return (tags && !tags->album.empty())
                 ? std::optional<std::string>(tags->album)
                 : std::nullopt;
    case 't':
      return (tags && !tags->title.empty())
                 ? std::optional<std::string>(tags->title)
                 : std::nullopt;
    default:
      throw BadTitleFormat();
  }

  return std::nullopt;
}

static inline void check_zero(const char *x)
{
  if (*x == '\0')
  {
    throw BadTitleFormat();
  }
}

/* Generate a title from fmt, truncated to at most max_len characters.
 * The cap mirrors the previous fixed-size char[512] staging buffer;
 * it exists to bound title length on memory-constrained targets. */
static std::string do_title_expn(size_t max_len, const char *fmt,
                                  const struct file_tags *tags)
{
  std::string dest;
  std::optional<std::string> h;
  short escape = 0;

  while (dest.size() < max_len && *fmt)
  {
    if (*fmt == '%' && !escape)
    {
      check_zero(++fmt);

      /* do ternary expansion
       * format: %(x:true:false)
       */
      if (*fmt == '(')
      {
        char separator;
        std::string expr;

        check_zero(++fmt);
        h = title_expn_subs(*fmt, tags);

        check_zero(++fmt);
        separator = *fmt;

        check_zero(++fmt);

        if (h)
        { /* true */

          /* copy the expression */
          while (escape || *fmt != separator)
          {
            expr += *fmt;
            if (*fmt == '\\')
            {
              escape = 1;
            }
            else
            {
              escape = 0;
            }
            check_zero(++fmt);
          }

          /* eat the rest */
          while (escape || *fmt != ')')
          {
            if (escape)
            {
              escape = 0;
            }
            else if (*fmt == '\\')
            {
              escape = 1;
            }
            check_zero(++fmt);
          }
        }
        else
        { /* false */

          /* eat the truth :-) */
          while (escape || *fmt != separator)
          {
            if (escape)
            {
              escape = 0;
            }
            else if (*fmt == '\\')
            {
              escape = 1;
            }
            check_zero(++fmt);
          }

          check_zero(++fmt);

          /* copy the expression */
          while (escape || *fmt != ')')
          {
            expr += *fmt;
            if (*fmt == '\\')
            {
              escape = 1;
            }
            else
            {
              escape = 0;
            }
            check_zero(++fmt);
          }
        }

        dest += do_title_expn(max_len - dest.size(), expr.c_str(), tags);
      }
      else
      {
        h = title_expn_subs(*fmt, tags);

        if (h)
        {
          size_t room = max_len - dest.size();
          dest.append(*h, 0, room);
        }
      }
    }
    else if (*fmt == '\\' && !escape)
    {
      escape = 1;
    }
    else
    {
      dest += *fmt;
      escape = 0;
    }
    fmt++;
  }

  return dest;
}

/* Build file title from struct file_tags. */
std::string build_title_with_format(const struct file_tags *tags, const char *fmt)
{
  /* Cap matches the previous char title[512] buffer (511 usable chars;
   * std::string needs no extra slot for a terminator). */
  constexpr size_t kMaxTitleLen = 511;

  try
  {
    return do_title_expn(kMaxTitleLen, fmt, tags);
  }
  catch (const BadTitleFormat &)
  {
    /* Warn once, FormatString cannot change while running. */
    static std::atomic<bool> warned{false};

    if (!warned.exchange(true))
    {
      error("Malformed FormatString, falling back to the plain title.");
    }

    return tags ? tags->title : std::string();
  }
}

/* Build file title from struct file_tags. */
std::string build_title(const struct file_tags *tags)
{
  return build_title_with_format(tags, options_get_str("FormatString"));
}

/* Copy the item to the playlist. Return the index of the added item. */
int plist_add_from_item(struct plist *plist, const struct plist_item *item)
{
  int pos = plist_add(plist, item->file.c_str());

  plist_item_copy(&plist->items[pos], item);

  if (item->tags && item->tags->time != -1)
  {
    plist->total_time += item->tags->time;
    plist->items_with_time++;
  }

  return pos;
}

void plist_delete(struct plist *plist, const int num)
{
  assert(plist != nullptr);
  assert(!plist->items[num].deleted);
  assert(plist->not_deleted > 0);

  if (num < static_cast<int>(plist->items.size()))
  {
    /* Free every field except the file, it is needed in deleted items. */
    std::string file = std::move(plist->items[num].file);

    if (plist->items[num].tags && plist->items[num].tags->time != -1)
    {
      plist->total_time -= plist->items[num].tags->time;
      plist->items_with_time--;
    }

    plist->items[num].file = std::move(file);

    plist->items[num].deleted = 1;

    plist->not_deleted--;
  }
}

/* Count non-deleted items. */
int plist_count(const struct plist *plist)
{
  assert(plist != nullptr);

  return plist->not_deleted;
}

/* Set tags title of an item. */
void plist_set_title_tags(struct plist *plist, const int num, const char *title)
{
  assert(in_range(num, plist->items.size()));

  plist->items[num].title_tags = title ? title : "";
}

/* Set file title of an item. */
void plist_set_title_file(struct plist *plist, const int num, const char *title)
{
  assert(in_range(num, plist->items.size()));

  plist->items[num].title_file = title ? title : "";
}

/* Set file for an item. */
void plist_set_file(struct plist *plist, const int num, const char *file)
{
  assert(in_range(num, plist->items.size()));
  assert(file != nullptr);

  if (!plist->items[num].file.empty())
  {
    plist->search_tree.erase(plist->items[num].file);
  }

  plist->items[num].file = file;
  plist->items[num].type = file_type(file);
  plist->items[num].mtime = get_mtime(file);
  plist->search_tree[file] = num;
}

/* Add the content of playlist b to a by copying items. */
void plist_cat(struct plist *a, struct plist *b)
{
  int i;

  assert(a != nullptr);
  assert(b != nullptr);

  for (i = 0; i < static_cast<int>(b->items.size()); i++)
  {
    if (plist_deleted(b, i))
    {
      continue;
    }

    assert(!b->items[i].file.empty());

    if (plist_find_fname(a, b->items[i].file.c_str()) == -1)
    {
      plist_add_from_item(a, &b->items[i]);
    }
  }
}

/* Set the time tags field for the item. */
void plist_set_item_time(struct plist *plist, const int num, const int time)
{
  int old_time;

  assert(plist != nullptr);
  assert(in_range(num, plist->items.size()));

  if (!plist->items[num].tags)
  {
    plist->items[num].tags = std::make_unique<file_tags>();
    old_time = -1;
  }
  else if (plist->items[num].tags->time != -1)
  {
    old_time = plist->items[num].tags->time;
  }
  else
  {
    old_time = -1;
  }

  if (old_time != -1)
  {
    plist->total_time -= old_time;
    plist->items_with_time--;
  }

  if (time != -1)
  {
    plist->total_time += time;
    plist->items_with_time++;
  }

  plist->items[num].tags->time = time;
  plist->items[num].tags->filled |= TAGS_TIME;
}

int get_item_time(const struct plist *plist, const int i)
{
  assert(plist != nullptr);

  if (plist->items[i].tags)
  {
    return plist->items[i].tags->time;
  }

  return -1;
}

/* Return the total time of all files on the playlist having the time tag.
 * If the time information is missing for any file, all_files is set to 0,
 * otherwise 1.
 * Returned value is that counted by plist_count_time(), so may be not
 * up-to-date. */
int plist_total_time(const struct plist *plist, int *all_files)
{
  *all_files = plist->not_deleted == plist->items_with_time;

  return plist->total_time;
}

/* Swap two items on the playlist. */
static void plist_swap(struct plist *plist, const int a, const int b)
{
  assert(plist != nullptr);
  assert(in_range(a, plist->items.size()));
  assert(in_range(b, plist->items.size()));

  if (a != b)
  {
    std::swap(plist->items[a], plist->items[b]);
  }
}

/* Shuffle the playlist. */
void plist_shuffle(struct plist *plist)
{
  int i;

  for (i = static_cast<int>(plist->items.size()) - 1; i > 0; i -= 1)
  {
    plist_swap(plist, i, rand() % (i + 1));
  }

  plist->search_tree.clear();

  for (i = 0; i < static_cast<int>(plist->items.size()); i++)
  {
    plist->search_tree[plist->items[i].file] = i;
  }
}

/* Swap the first item on the playlist with the item with file fname. */
void plist_swap_first_fname(struct plist *plist, const char *fname)
{
  int i;

  assert(plist != nullptr);
  assert(fname != nullptr);

  i = plist_find_fname(plist, fname);

  if (i != -1 && i != 0)
  {
    plist->search_tree.erase(fname);
    plist->search_tree.erase(plist->items[0].file);
    plist_swap(plist, 0, i);
    plist->search_tree[plist->items[0].file] = 0;
    plist->search_tree[plist->items[i].file] = i;
  }
}

/* Return the index of the last non-deleted item from the playlist.
 * Return -1 if there are no items. */
int plist_last(const struct plist *plist)
{
  int i;

  i = static_cast<int>(plist->items.size()) - 1;

  while (i > 0 && plist_deleted(plist, i))
  {
    i--;
  }

  return i;
}

enum file_type plist_file_type(const struct plist *plist, const int num)
{
  assert(plist != nullptr);
  assert(num < static_cast<int>(plist->items.size()));

  return plist->items[num].type;
}

/* Remove items from playlist 'a' that are also present on playlist 'b'. */
void plist_remove_common_items(struct plist *a, struct plist *b)
{
  int i;

  assert(a != nullptr);
  assert(b != nullptr);

  for (i = 0; i < static_cast<int>(a->items.size()); i += 1)
  {
    if (plist_deleted(a, i))
    {
      continue;
    }

    assert(!a->items[i].file.empty());

    if (plist_find_fname(b, a->items[i].file.c_str()) != -1)
    {
      plist_delete(a, i);
    }
  }
}

void plist_discard_tags(struct plist *plist)
{
  int i;

  assert(plist != nullptr);

  for (i = 0; i < static_cast<int>(plist->items.size()); i++)
  {
    if (!plist_deleted(plist, i) && plist->items[i].tags)
    {
      plist->items[i].tags.reset();
    }
  }

  plist->items_with_time = 0;
  plist->total_time = 0;
}

void plist_set_tags(struct plist *plist, const int num,
                    const struct file_tags *tags)
{
  int old_time;

  assert(plist != nullptr);
  assert(in_range(num, plist->items.size()));
  assert(tags != nullptr);

  if (plist->items[num].tags && plist->items[num].tags->time != -1)
  {
    old_time = plist->items[num].tags->time;
  }
  else
  {
    old_time = -1;
  }

  plist->items[num].tags = std::make_unique<file_tags>(*tags);

  if (old_time != -1)
  {
    plist->total_time -= old_time;
    plist->items_with_time--;
  }

  if (tags->time != -1)
  {
    plist->total_time += tags->time;
    plist->items_with_time++;
  }
}

std::unique_ptr<struct file_tags> plist_get_tags(const struct plist *plist,
                                                 const int num)
{
  assert(plist != nullptr);
  assert(in_range(num, plist->items.size()));

  if (plist->items[num].tags)
  {
    return std::make_unique<file_tags>(*plist->items[num].tags);
  }

  return nullptr;
}

/* Swap two files on the playlist. */
void plist_swap_files(struct plist *plist, const char *file1, const char *file2)
{
  auto it1 = plist->search_tree.find(file1);
  auto it2 = plist->search_tree.find(file2);

  if (it1 != plist->search_tree.end() && it2 != plist->search_tree.end())
  {
    plist_swap(plist, it1->second, it2->second);

    int t = it1->second;
    it1->second = it2->second;
    it2->second = t;
  }
}

/* Return the position of a file in the list, starting with 1. */
int plist_get_position(const struct plist *plist, int num)
{
  int i, pos = 1;

  assert(in_range(num, plist->items.size()));

  for (i = 0; i < num; i++)
  {
    if (!plist->items[i].deleted)
    {
      pos++;
    }
  }

  return pos;
}

// EOF
