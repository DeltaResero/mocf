// src/utils/shared_string.h
// SPDX-License-Identifier: GPL-3.0-or-later
//
// mocf - Music on Console Framebuffer
//
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.

#ifndef SHARED_STRING_H
#define SHARED_STRING_H

#include <atomic>
#include <compare>
#include <concepts>
#include <cstdint>
#include <cstring>
#include <new>
#include <string>
#include <string_view>
#include <utility>

/* Text that never changes.  Copies share it, also between threads, and take
 * just a pointer each. */
class SharedString
{
public:
  SharedString() noexcept = default;
  SharedString(std::string_view text)
  {
    if (text.empty()) return;

    block_ = new (::operator new(sizeof(Block) + text.size() + 1))
        Block{1, static_cast<uint32_t>(text.size())};
    memcpy(block_->text(), text.data(), text.size());
    block_->text()[text.size()] = '\0';
  }
  SharedString(const char *text)
    : SharedString(text ? std::string_view(text) : std::string_view())
  {
  }
  SharedString(const std::string &text) : SharedString(std::string_view(text)) {}
  SharedString(const SharedString &src) noexcept : block_(src.block_)
  {
    if (block_) block_->refs.fetch_add(1, std::memory_order_relaxed);
  }
  SharedString(SharedString &&src) noexcept
    : block_(std::exchange(src.block_, nullptr))
  {
  }
  SharedString &operator=(SharedString src) noexcept
  {
    std::swap(block_, src.block_);
    return *this;
  }
  ~SharedString()
  {
    if (block_ && block_->refs.fetch_sub(1, std::memory_order_acq_rel) == 1)
    {
      block_->~Block();
      ::operator delete(block_);
    }
  }

  const char *c_str() const noexcept { return block_ ? block_->text() : ""; }
  size_t size() const noexcept { return block_ ? block_->size : 0; }
  bool empty() const noexcept { return !block_; }
  std::string str() const { return std::string(c_str(), size()); }
  operator std::string_view() const noexcept { return {c_str(), size()}; }

  bool operator==(const SharedString &other) const noexcept
  {
    return block_ == other.block_ || *this == std::string_view(other);
  }
  std::strong_ordering operator<=>(const SharedString &other) const noexcept
  {
    return *this <=> std::string_view(other);
  }
  /* The same with any other kind of string, without copying it. */
  template <std::convertible_to<std::string_view> T>
  bool operator==(const T &other) const noexcept
  {
    return std::string_view(*this) == std::string_view(other);
  }
  template <std::convertible_to<std::string_view> T>
  std::strong_ordering operator<=>(const T &other) const noexcept
  {
    return std::string_view(*this) <=> std::string_view(other);
  }

private:
  struct Block
  {
    std::atomic<uint32_t> refs;
    uint32_t size;
    char *text() { return reinterpret_cast<char *>(this + 1); }
  };

  Block *block_ = nullptr;
};

#endif

// EOF
