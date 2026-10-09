// src/library/tags_cache.h
// SPDX-License-Identifier: GPL-3.0-or-later
//
// mocf - Music on Console Framebuffer
//
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.

#ifndef TAGS_CACHE_H
#define TAGS_CACHE_H

#include <memory>

#include "utils/shared_string.h"

  struct file_tags;
  struct tags_cache;

  /* Administrative functions: */
  struct tags_cache *tags_cache_new(const char *cache_dir, bool enabled);
  void tags_cache_free(struct tags_cache *c);

  /* Deleter for owning a struct tags_cache via std::unique_ptr. */
  struct tags_cache_deleter
  {
    void operator()(struct tags_cache *c) const noexcept { tags_cache_free(c); }
  };
  using unique_tags_cache = std::unique_ptr<struct tags_cache, tags_cache_deleter>;

  /* Answered with tags_response(), not always in the order of requests. */
  void tags_cache_add_request(struct tags_cache *c, const SharedString &file,
                              int tags_sel);

  std::unique_ptr<struct file_tags> tags_read_now(const char *file,
                                                  int tags_sel);


#endif

// EOF
