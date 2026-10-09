// src/ui/curses/interface_elements.cpp
// SPDX-License-Identifier: GPL-3.0-or-later
//
// mocf - Music on Console Framebuffer
// Other authors:
// - Kamil Tarkowski <kamilt@interia.pl> - sec_to_min_plist()
// Copyright (C) 2004 - 2006 Damian Pietras <daper@daper.net>
//
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <cassert>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <cwchar>
#include <cwctype>
#include <unistd.h>
#include <algorithm>
#include <deque>
#include <optional>
#include <string>
#include <vector>

#include "core/common.h"
#include "ui/curses/menu.h"
#include "ui/themes.h"
#include "core/options.h"
#include "ui/curses/interface_elements.h"
#include "core/log.h"
#include "library/files.h"
#include "audio/decoder.h"
#include "ui/input/keys.h"
#include "library/playlist.h"
#include "core/protocol.h"
#include "ui/curses/interface.h"
#include "utils/utf8.h"

#ifndef PACKAGE_REVISION
#define STARTUP_MESSAGE                                                        \
  "Welcome to " PACKAGE_NAME " (version " PACKAGE_VERSION ")!"
#else
#define STARTUP_MESSAGE                                                        \
  "Welcome to " PACKAGE_NAME " (version " PACKAGE_VERSION                      \
  ", revision " PACKAGE_REVISION ")!"
#endif
#define HISTORY_SIZE 50

static const int MIXER_BAR_RIGHT_SPACE = 17;

/* Size of the status message buffer, which also fixes the width of the status
 * field on the info window's first row. */
#define STATUS_MSG_SIZE 26

/* First column the mixer bar may use, just past the status field and the frame
 * character closing it. The two share a row and the status field wins. */
#define MIXER_BAR_LEFT_LIMIT (5 + STATUS_MSG_SIZE + 2)

/* Width of the playlist time field, which info_win_draw_files_time() right
 * aligns at COLS - PLIST_TIME_WIDTH. */
#define PLIST_TIME_WIDTH 12

/* TODO: removing/adding a char to the entry may increase width of the text
 * by more than one column. */

/* Type of the side menu. */
enum side_menu_type
{
  MENU_DIR,      /* list of files in a directory */
  MENU_PLAYLIST, /* a playlist of files */
  MENU_THEMES,   /* list of available themes */
  MENU_TREE      /* tree of directories */
};

struct side_menu
{
  enum side_menu_type type;
  int visible; /* is it visible (are the other fields initialized) ? */
  WINDOW *win; /* window for the menu */
  std::string title; /* title of the window */

  /* Position and size of the menu in the window. */
  int posx;
  int posy;
  int width;
  int height;

  int total_time;         /* total time of the files on the playlist */
  int total_time_for_all; /* is the total file counted for all files? */

  struct
  {
    struct
    {
      unique_menu main; /* visible menu */
      unique_menu copy; /* copy of the menu when we display
                            matching items while searching */
    } list;
  } menu;
};

/* State of the side menu that can be read/restored.  It remembers the state
 * (position of the view, which file is selected, etc) of the menu. */
struct side_menu_state
{
  struct menu_state menu_state;
};

/* When used instead of the size parameter it means: fill to the end of the
 * window. */
#define LAYOUT_SIZE_FILL (-1)

struct window_params
{
  int x, y;
  int width, height;
};

struct main_win_layout
{
  struct window_params menus[3];
};

static struct main_win
{
  WINDOW *win;
  std::string curr_file; /* currently played file. */

  int in_help;           /* are we displaying help screen? */
  int too_small;         /* is the terminal window too small to display mocf? */
  int help_screen_top;   /* first visible line of the help screen. */

  struct side_menu menus[3];
  std::vector<std::string> *layout_fmt;
  int selected_menu; /* which menu is currently selected by the user */
} main_win;

/* Bar for displaying mixer state or progress. */
/* Size of a bar's title buffer, which limits how wide a bar may be. */
#define BAR_TITLE_SIZE 512

/* bar_init() and bar_resize() need more than 5 columns to draw into. */
#define BAR_MIN_WIDTH 6

struct bar
{
  int width;        /* width in chars */
  float filled;     /* how much is it filled in percent */
  std::string orig_title; /* optional title */
  char title[BAR_TITLE_SIZE]; /* title with the percent value */
  int show_val;     /* show the title and the value? */
  int show_pct;     /* show percentage in the title value? */
  int fill_color;   /* color (ncurses attributes) of the filled part */
  int empty_color;  /* color of the empty part */
};

/* History for entries' values. */
struct entry_history
{
  std::vector<std::string> items;
};

/* An input area where a user can type text to enter a file name etc. */
struct entry
{
  enum entry_type type;
  int width; /* width of the entry part for typing */

  /* The text the user types: */
  wchar_t text_ucs[512];  /* unicode */
  wchar_t saved_ucs[512]; /* unicode saved during history scrolling */

  std::string title;             /* displayed title */
  std::string file;              /* optional: file associated with the entry */
  int cur_pos;                   /* cursor position */
  int display_from;              /* displaying from this char */
  struct entry_history *history; /* history to use with this entry or
            nullptr is history is not used */
  int history_pos;               /* current position in the history */
};

/* Type of message. */
enum message_type
{
  NORMAL_MSG,
  ERROR_MSG,
  QUERY_MSG
};

/* Save a new message for display. */
struct queued_message
{
  /* What type is this message? */
  enum message_type type;
  /* Message to be displayed instead of the file's title. */
  std::string msg;
  /* Prompt to use for user query menu. */
  std::string prompt;
  /* How many seconds does the message linger? */
  time_t timeout;
  /* The callback function and opaque data for user replies. */
  t_user_reply_callback *callback;
  void *data;
};

static struct info_win
{
  WINDOW *win;

  std::optional<queued_message>
      current_message; /* Message currently being displayed */

  std::deque<queued_message> queued_messages; /* FIFO queue of pending
                                                  messages */
  int queued_message_errors;                  /* Error messages on queue */

  int too_small; /* is the current window too small to display this widget? */

  struct entry entry;
  int in_entry; /* are we using the entry (is the above
         structure initialized)?  */
  struct entry_history dirs_history;
  struct entry_history user_history;

  /* true/false options values */
  bool state_stereo;
  bool state_shuffle;
  bool state_repeat;
  bool state_next;


  int bitrate; /* in kbps */
  int rate;    /* in kHz */

  int files_in_queue;

  /* time in seconds */
  int curr_time;
  int total_time;
  int block_start;
  int block_end;

  int plist_time;         /* total time of files displayed in the menu */
  int plist_time_for_all; /* is the above time for all files? */

  std::string title;       /* title of the played song. */
  char status_msg[STATUS_MSG_SIZE]; /* status message */
  int state_play;      /* STATE_(PLAY | STOP | PAUSE) */

  /* Saved user reply callback data. */
  t_user_reply_callback *callback;
  void *data;

  struct bar mixer_bar;
  struct bar time_bar;
} info_win;

/* Are we running on xterm? */
static bool has_xterm = false;

/* Are we running inside screen? */
static bool has_screen = false;

/* Was the interface initialized? */
static int iface_initialized = 0;

/* Was initscr() called? */
static int screen_initialized = 0;

/* ---------------------------------------------------------------------------
 * MainWindow and InfoWindow — C++ class wrappers around the static C-struct
 * globals above.  These objects give UserInterface something concrete to hold
 * as std::unique_ptr members without touching any of the internal
 * implementation.  Construction and destruction follow the existing
 * windows_init() / windows_end() lifetime.
 * --------------------------------------------------------------------------- */
static MainWindow g_main_window;
static InfoWindow g_info_window;

MainWindow *get_main_window() { return &g_main_window; }
InfoWindow *get_info_window()  { return &g_info_window; }

/* Chars used to make lines (for borders etc.). */
static struct
{
  chtype vert;   /* vertical */
  chtype horiz;  /* horizontal */
  chtype ulcorn; /* upper left corner */
  chtype urcorn; /* upper right corner */
  chtype llcorn; /* lower left corner */
  chtype lrcorn; /* lower right corner */
  chtype rtee;   /* right tee */
  chtype ltee;   /* left tee */
} lines;

static void entry_history_init(struct entry_history *h)
{
  assert(h != nullptr);

  h->items.clear();
}

static void entry_history_add(struct entry_history *h, const char *text)
{
  assert(h != nullptr);
  assert(text != nullptr);

  if (strlen(text) != strspn(text, " "))
  {
    if (h->items.empty() || h->items.back() != text)
    {
      if (h->items.size() >= HISTORY_SIZE)
      {
        h->items.erase(h->items.begin());
      }
      h->items.push_back(text);
    }
  }
}

static void entry_history_replace(struct entry_history *h, int num,
                                  const char *text)
{
  assert(h != nullptr);
  assert(in_range(num, h->items.size()));
  assert(text != nullptr);

  if (strlen(text) != strspn(text, " ") && h->items[num] != text)
  {
    h->items[num] = text;
  }
}

static void entry_history_clear(struct entry_history *h)
{
  assert(h != nullptr);

  h->items.clear();
}

static int entry_history_nitems(const struct entry_history *h)
{
  assert(h != nullptr);

  return static_cast<int>(h->items.size());
}

static std::string entry_history_get(const struct entry_history *h, const int num)
{
  assert(h != nullptr);
  assert(in_range(num, h->items.size()));

  return h->items[num];
}

/* Draw the entry.  Use this function at the end of screen drawing
 * because it sets the cursor position in the right place. */
static void entry_draw(const struct entry *e, WINDOW *w, const int posx,
                       const int posy)
{
  assert(e != nullptr);
  assert(w != nullptr);
  assert(posx >= 0);
  assert(posy >= 0);

  wmove(w, posy, posx);
  wattrset(w, get_color(CLR_ENTRY_TITLE));
  xwprintw(w, "%s", e->title.c_str());

  wattrset(w, get_color(CLR_ENTRY));
  size_t len = wcslen(e->text_ucs) - e->display_from;

  std::vector<wchar_t> text_ucs(len + 1);
  memcpy(text_ucs.data(), e->text_ucs + e->display_from, sizeof(wchar_t) * (len + 1));
  if (len > static_cast<size_t>(e->width))
  {
    text_ucs[e->width] = L'\0';
  }
  size_t mlen = wcstombs(nullptr, text_ucs.data(), 0) + 1;
  assert(mlen >= 1);

  std::vector<char> text(mlen);
  wcstombs(text.data(), text_ucs.data(), mlen);

  xwprintw(w, " %-*s", e->width, text.data());

  /* Move the cursor */
  wmove(w, posy, e->cur_pos - e->display_from + strwidth(e->title.c_str()) + posx + 1);
}

static void entry_init(struct entry *e, const enum entry_type type,
                       const int width, struct entry_history *history,
                       const char *prompt)
{
  const char *title;

  assert(e != nullptr);

  switch (type)
  {
    case ENTRY_SEARCH:
      title = "SEARCH";
      break;
    case ENTRY_PLIST_SAVE:
      title = "SAVE PLAYLIST";
      break;
    case ENTRY_GO_DIR:
      title = "GO";
      break;
    case ENTRY_PLIST_OVERWRITE:
      title = "File exists, overwrite?";
      break;
    case ENTRY_USER_QUERY:
      title = prompt;
      break;
    default:
      abort();
  }

  e->type = type;
  e->text_ucs[0] = L'\0';
  e->saved_ucs[0] = L'\0';
  e->file = "";
  e->title = title;
  if (e->title[e->title.size() - 1] != ':' &&
      e->title[e->title.size() - 1] != '?')
  {
    e->title += ':';
  }
  e->width = width - strwidth(title);
  e->cur_pos = 0;
  e->display_from = 0;
  e->history = history;

  if (history)
  {
    e->history_pos = static_cast<int>(history->items.size());
  }
}

static enum entry_type entry_get_type(const struct entry *e)
{
  assert(e != nullptr);

  return e->type;
}

/* Set the entry text as UCS.  Move the cursor to the end. */
static void entry_set_text_ucs(struct entry *e, const wchar_t *text)
{
  int width, len;

  assert(e != nullptr);

  len = std::min(wcslen(text) + 1, std::size(e->text_ucs));
  wmemcpy(e->text_ucs, text, len);
  e->text_ucs[std::size(e->text_ucs) - 1] = L'\0';

  width = wcswidth(e->text_ucs, WIDTH_MAX);
  e->cur_pos = wcslen(e->text_ucs);

  e->display_from = 0;
  if (e->cur_pos > e->width)
  {
    e->display_from = width - e->width;
  }
}

/* Set the entry text. */
static void entry_set_text(struct entry *e, const char *text)
{
  wchar_t text_ucs[std::size(e->text_ucs)];

  assert(e != nullptr);

  mbstowcs(text_ucs, text, std::size(e->text_ucs));
  e->text_ucs[std::size(e->text_ucs) - 1] = L'\0';

  entry_set_text_ucs(e, text_ucs);
}

/* Add a char to the entry where the cursor is placed. */
static void entry_add_char(struct entry *e, const wchar_t c)
{
  size_t len;

  assert(e != nullptr);

  len = wcslen(e->text_ucs);
  if (len >= std::size(e->text_ucs) - sizeof(wchar_t))
  {
    return;
  }

  memmove(e->text_ucs + e->cur_pos + 1, e->text_ucs + e->cur_pos,
          (len - e->cur_pos + 1) * sizeof(e->text_ucs[0]));
  e->text_ucs[e->cur_pos] = c;
  e->cur_pos++;

  if (e->cur_pos - e->display_from > e->width)
  {
    e->display_from++;
  }
}

/* Delete 'count' chars before the cursor. */
static void entry_del_chars(struct entry *e, int count)
{
  assert(e != nullptr);
  assert(e->cur_pos > 0);

  int width = wcslen(e->text_ucs);
  if (e->cur_pos < count)
  {
    count = e->cur_pos;
  }

  memmove(e->text_ucs + e->cur_pos - count, e->text_ucs + e->cur_pos,
          (width - e->cur_pos) * sizeof(e->text_ucs[0]));
  width -= count;
  e->text_ucs[width] = L'\0';
  e->cur_pos -= count;

  if (e->cur_pos < e->display_from)
  {
    e->display_from = e->cur_pos;
  }

  /* Can we show more after deleting the chars? */
  if (e->display_from > 0 && width - e->display_from < e->width)
  {
    e->display_from = width - e->width;
  }
  if (e->display_from < 0)
  {
    e->display_from = 0;
  }
}

/* Delete the char before the cursor. */
static void entry_back_space(struct entry *e)
{
  assert(e != nullptr);

  if (e->cur_pos > 0)
  {
    entry_del_chars(e, 1);
  }
}

/* Delete the char under the cursor. */
static void entry_del_char(struct entry *e)
{
  int len;

  assert(e != nullptr);

  len = wcslen(e->text_ucs);
  if (e->cur_pos < len)
  {
    e->cur_pos += 1;
    entry_del_chars(e, 1);
  }
}

/* Delete the chars from cursor to start of line. */
static void entry_del_to_start(struct entry *e)
{
  assert(e != nullptr);

  if (e->cur_pos > 0)
  {
    entry_del_chars(e, e->cur_pos);
  }
}

/* Delete the chars from cursor to end of line. */
static void entry_del_to_end(struct entry *e)
{
  int len;

  assert(e != nullptr);

  len = wcslen(e->text_ucs);
  if (e->cur_pos < len)
  {
    int count;

    count = len - e->cur_pos;
    e->cur_pos = len;
    entry_del_chars(e, count);
  }
}

/* Move the cursor one char left. */
static void entry_curs_left(struct entry *e)
{
  assert(e != nullptr);

  if (e->cur_pos > 0)
  {
    e->cur_pos--;

    if (e->cur_pos < e->display_from)
    {
      e->display_from--;
    }
  }
}

/* Move the cursor one char right. */
static void entry_curs_right(struct entry *e)
{
  int width;

  assert(e != nullptr);

  width = wcslen(e->text_ucs);

  if (e->cur_pos < width)
  {
    e->cur_pos++;

    if (e->cur_pos > e->width + e->display_from)
    {
      e->display_from++;
    }
  }
}

/* Move the cursor to the end of the entry text. */
static void entry_end(struct entry *e)
{
  int width;

  assert(e != nullptr);

  width = wcslen(e->text_ucs);

  e->cur_pos = width;

  if (width > e->width)
  {
    e->display_from = width - e->width;
  }
  else
  {
    e->display_from = 0;
  }
}

/* Move the cursor to the beginning of the entry field. */
static void entry_home(struct entry *e)
{
  assert(e != nullptr);

  e->display_from = 0;
  e->cur_pos = 0;
}

static void entry_resize(struct entry *e, const int width)
{
  assert(e != nullptr);
  assert(width > 0);

  e->width = width - e->title.length();
  entry_end(e);
}

static std::string entry_get_text(const struct entry *e)
{
  assert(e != nullptr);

  int len = wcstombs(nullptr, e->text_ucs, 0) + 1;
  assert(len >= 1);
  std::vector<char> buf(len);
  wcstombs(buf.data(), e->text_ucs, len);

  return std::string(buf.data());
}

/* Copy the previous history item to the entry if available, move the entry
 * history position down. */
static void entry_set_history_up(struct entry *e)
{
  assert(e != nullptr);
  assert(e->history != nullptr);

  if (e->history_pos > 0)
  {
    if (e->history_pos == entry_history_nitems(e->history))
    {
      wmemcpy(e->saved_ucs, e->text_ucs, wcslen(e->text_ucs) + 1);
    }
    else
    {
      std::string t = entry_get_text(e);
      entry_history_replace(e->history, e->history_pos, t.c_str());
    }
    e->history_pos--;

    std::string t = entry_history_get(e->history, e->history_pos);
    entry_set_text(e, t.c_str());
  }
}

/* Copy the next history item to the entry if available, move the entry history
 * position down. */
static void entry_set_history_down(struct entry *e)
{
  assert(e != nullptr);
  assert(e->history != nullptr);

  if (e->history_pos < entry_history_nitems(e->history))
  {
    std::string t = entry_get_text(e);
    entry_history_replace(e->history, e->history_pos, t.c_str());

    e->history_pos++;
    if (e->history_pos == entry_history_nitems(e->history))
    {
      entry_set_text_ucs(e, e->saved_ucs);
    }
    else
    {
      t = entry_history_get(e->history, e->history_pos);
      entry_set_text(e, t.c_str());
    }
  }
}

static void entry_set_file(struct entry *e, const char *file)
{
  assert(e != nullptr);
  assert(file != nullptr);

  e->file = file;
}

static std::string entry_get_file(const struct entry *e) { return e->file; }

static void entry_destroy(struct entry *e)
{
  assert(e != nullptr);
}

static void entry_add_text_to_history(struct entry *e)
{
  assert(e != nullptr);
  assert(e->history);

  std::string text = entry_get_text(e);
  entry_history_add(e->history, text.c_str());
}

/* Return the list menu height inside the side menu. */
static int side_menu_get_menu_height(const struct side_menu *m)
{
  if (m->posy + m->height == LINES - 4)
  {
    return m->height - 1;
  }
  return m->height - 2;
}

static void side_menu_init_menu(struct side_menu *m)
{
  assert(m != nullptr);

  m->menu.list.main.reset(menu_new(m->win, m->posx + 1, m->posy + 1,
                                    m->width - 2,
                                    side_menu_get_menu_height(m)));
}

static void side_menu_init(struct side_menu *m, const enum side_menu_type type,
                           WINDOW *parent_win, const struct window_params *wp)
{
  assert(m != nullptr);
  assert(parent_win != nullptr);
  assert(wp != nullptr);
  assert(wp->width >= 8);
  assert(wp->height >= 3);

  m->type = type;
  m->win = parent_win;
  m->posx = wp->x;
  m->posy = wp->y;
  m->height = wp->height;
  m->width = wp->width;

  m->title = "";

  m->total_time = 0;
  m->total_time_for_all = 0;

  if (type == MENU_DIR || type == MENU_PLAYLIST)
  {
    side_menu_init_menu(m);
    m->menu.list.copy = nullptr;

    menu_set_items_numbering(m->menu.list.main.get(),
                             type == MENU_PLAYLIST &&
                                 options_get_bool("PlaylistNumbering"));
    menu_set_show_format(m->menu.list.main.get(), options_get_bool("ShowFormat"));
    menu_set_show_time(m->menu.list.main.get(),
                       strcasecmp(options_get_symb("ShowTime"), "no"));
    menu_set_info_attr_normal(m->menu.list.main.get(), get_color(CLR_MENU_ITEM_INFO));
    menu_set_info_attr_sel(m->menu.list.main.get(),
                           get_color(CLR_MENU_ITEM_INFO_SELECTED));
    menu_set_info_attr_marked(m->menu.list.main.get(),
                              get_color(CLR_MENU_ITEM_INFO_MARKED));
    menu_set_info_attr_sel_marked(
        m->menu.list.main.get(), get_color(CLR_MENU_ITEM_INFO_MARKED_SELECTED));
  }
  else if (type == MENU_THEMES)
  {
    side_menu_init_menu(m);
    m->menu.list.copy = nullptr;
  }
  else
  {
    abort();
  }

  m->visible = 1;
}

static void side_menu_destroy(struct side_menu *m)
{
  assert(m != nullptr);

  if (m->visible)
  {
    if (m->type == MENU_DIR || m->type == MENU_PLAYLIST ||
        m->type == MENU_THEMES)
    {
      m->menu.list.main.reset();
      m->menu.list.copy.reset();
    }
    else
    {
      abort();
    }

    m->visible = 0;
  }
}

static void side_menu_set_title(struct side_menu *m, const char *title)
{
  assert(m != nullptr);
  assert(title != nullptr);

  m->title = title;
}

/* Parse one layout coordinate from "0,2,54%,1" and put it in val.
 * Max is the maximum value of the field.  It's also used when processing
 * percent values.
 * Return false on error. */
static bool parse_layout_coordinate(const char *fmt, int *val, const int max)
{
  long v;
  const char *e = fmt;

  if (!strcasecmp(fmt, "FILL"))
  {
    *val = LAYOUT_SIZE_FILL;
    return true;
  }

  v = strtol(fmt, const_cast<char **>(&e), 10);
  if (e == fmt)
  {
    return false;
  }

  if (*e == '%')
  {
    v = lroundf(max * v / 100.0 - 0.1);
  }
  *val = v;

  if (!in_closed_range(0, *val, max))
  {
    logit("Coordinate out of range - %d is not in (0, %d)", *val, max);
    return false;
  }

  return true;
}

/* Split a string on any character in delims, mirroring the old
 * lists_strs_split(): consecutive and leading/trailing delimiters do
 * not produce empty entries. */
static std::vector<std::string> split_on_chars(const char *s, const char *delims)
{
  std::vector<std::string> result;
  std::string buf(s);
  size_t start = 0;

  while (start < buf.size())
  {
    size_t end = buf.find_first_of(delims, start);
    if (end == std::string::npos)
    {
      result.push_back(buf.substr(start));
      break;
    }
    if (end > start)
    {
      result.push_back(buf.substr(start, end - start));
    }
    start = end + 1;
  }

  return result;
}

/* Parse the layout string. Return false on error. */
/* Reference size used to check a layout for syntax errors on its own,
 * rather than against whatever terminal happens to be in front of us. */
#define LAYOUT_REFERENCE_SIZE 1000

/* Parse fmt into l, measured against a window of the given size. A false
 * return means either a malformed layout or one that cannot fit that size;
 * pass LAYOUT_REFERENCE_SIZE for both to test only the former. */
static bool parse_layout(struct main_win_layout *l,
                         const std::vector<std::string> &fmt, const int width,
                         const int height)
{
  int ix;
  bool result = false;
  std::vector<std::string> format;

  assert(l != nullptr);

  /* default values */
  l->menus[0].x = 0;
  l->menus[0].y = 0;
  l->menus[0].width = width;
  l->menus[0].height = height;
  l->menus[1] = l->menus[0];
  l->menus[2] = l->menus[0];

  for (ix = 0; ix < static_cast<int>(fmt.size()); ix += 1)
  {
    const char *menu, *name;
    struct window_params p;

    menu = fmt[ix].c_str();
    format = split_on_chars(menu, "(,)");
    if (format.size() != 5)
    {
      goto err;
    }

    name = format[0].c_str();

    if (!parse_layout_coordinate(format[1].c_str(), &p.x, width))
    {
      logit("Coordinate parse error when parsing X");
      goto err;
    }
    if (!parse_layout_coordinate(format[2].c_str(), &p.y, height))
    {
      logit("Coordinate parse error when parsing Y");
      goto err;
    }
    if (!parse_layout_coordinate(format[3].c_str(), &p.width, width))
    {
      logit("Coordinate parse error when parsing width");
      goto err;
    }
    if (!parse_layout_coordinate(format[4].c_str(), &p.height,
                                 height))
    {
      logit("Coordinate parse error when parsing height");
      goto err;
    }

    if (p.width == LAYOUT_SIZE_FILL)
    {
      p.width = width - p.x;
    }
    if (p.height == LAYOUT_SIZE_FILL)
    {
      p.height = height - p.y;
    }

    if (p.width < 15)
    {
      logit("Width is less than 15");
      goto err;
    }
    if (p.height < 3)
    {
      logit("Height is less than 3");
      goto err;
    }
    if (p.x + p.width > width)
    {
      logit("X + width is more than width (%d)", width);
      goto err;
    }
    if (p.y + p.height > height)
    {
      logit("Y + height is more than the window height (%d)", height);
      goto err;
    }

    if (!strcmp(name, "directory"))
    {
      l->menus[MENU_DIR] = p;
    }
    else if (!strcmp(name, "playlist"))
    {
      l->menus[MENU_PLAYLIST] = p;
    }
    else
    {
      logit("Bad subwindow name '%s'", name);
      goto err;
    }
  }

  result = true;

err:
  return result;
}

static void main_win_init(struct main_win *w, std::vector<std::string> &layout_fmt)
{
  struct main_win_layout l;

  assert(w != nullptr);

  w->win = newwin(LINES - 4, COLS, 0, 0);
  wbkgd(w->win, get_color(CLR_BACKGROUND));
  nodelay(w->win, TRUE);
  keypad(w->win, TRUE);

  w->curr_file = "";
  w->in_help = 0;
  w->too_small = 0;
  w->help_screen_top = 0;
  w->layout_fmt = &layout_fmt;

  if (!parse_layout(&l, layout_fmt, COLS, LINES - 4))
  {
    /* Started in a terminal too small for the layout. The too small screen
     * is shown instead of the menus, so give them the smallest geometry
     * they accept and let a later resize lay them out properly. */
    l.menus[0].x = 0;
    l.menus[0].y = 0;
    l.menus[0].width = std::max(COLS, 8);
    l.menus[0].height = std::max(LINES - 4, 3);
    l.menus[1] = l.menus[0];
    l.menus[2] = l.menus[0];
  }

  side_menu_init(&w->menus[0], MENU_DIR, w->win, &l.menus[0]);
  side_menu_init(&w->menus[1], MENU_PLAYLIST, w->win, &l.menus[1]);
  side_menu_set_title(&w->menus[1], "Playlist");
  w->menus[2].visible = 0;

  w->selected_menu = 0;
}

static void main_win_destroy(struct main_win *w)
{
  assert(w != nullptr);

  side_menu_destroy(&w->menus[0]);
  side_menu_destroy(&w->menus[1]);
  side_menu_destroy(&w->menus[2]);

  if (w->win)
  {
    delwin(w->win);
  }
}

/* Add an item from the playlist to the menu.
 * If full_paths has non-zero value, full paths will be displayed instead of
 * just file names.
 * Return a non-zero value if the added item is visible on the screen. */
static int add_to_menu(struct menu *menu, const struct plist *plist,
                       const int num, const int full_paths)
{
  bool made_from_tags;
  struct menu_item *added;
  const struct plist_item *item = &plist->items[num];
  std::string title;
  std::string type_name;

  made_from_tags = (options_get_bool("ReadTags") && !item->title_tags.empty());

  if (made_from_tags)
  {
    title = item->title_tags;
  }
  else
  {
    title = file_title(item->file.c_str());
    if (!full_paths)
    {
      size_t slash = title.rfind('/');
      if (slash != std::string::npos && slash != 0)
      {
        title = title.substr(slash + 1);
      }
    }
  }
  added = menu_add(menu, title.c_str(), plist_file_type(plist, num), item->file);

  if (item->tags && item->tags->time != -1)
  {
    std::string time_str = sec_to_min(item->tags->time);
    menu_item_set_time(added, time_str.c_str());
  }

  menu_item_set_attr_normal(added, get_color(CLR_MENU_ITEM_FILE));
  menu_item_set_attr_sel(added, get_color(CLR_MENU_ITEM_FILE_SELECTED));
  menu_item_set_attr_marked(added, get_color(CLR_MENU_ITEM_FILE_MARKED));
  menu_item_set_attr_sel_marked(added,
                                get_color(CLR_MENU_ITEM_FILE_MARKED_SELECTED));

  if (item->tags && item->tags->unreadable)
  {
    /* No decoder can play this file: show it the same way a playback
     * failure does, without waiting for a play attempt. */
    menu_item_set_time(added, "ERROR");
    menu_item_set_attr_normal(added, get_color(CLR_ERROR));
    menu_item_set_attr_sel(added, get_color(CLR_ERROR) | A_REVERSE);
    menu_item_set_attr_marked(added, get_color(CLR_ERROR));
    menu_item_set_attr_sel_marked(added, get_color(CLR_ERROR) | A_REVERSE);
  }

  type_name = file_type_name(item->file.c_str());
  if (item->tags && !item->tags->real_format.empty())
  {
    /* The file's content is not what its extension claims.
     * Show the true format coloured to flag the mismatch. */
    type_name = item->tags->real_format;
    menu_item_set_format(added, type_name.c_str());
    menu_item_set_format_attr(added, get_color(CLR_ERROR));
  }
  else
  {
    menu_item_set_format(added, type_name.c_str());
  }
  menu_item_set_queue_pos(added, item->queue_pos);

  if (full_paths && !made_from_tags)
  {
    menu_item_set_align(added, MENU_ALIGN_RIGHT);
  }

  return menu_is_visible(menu, added);
}

static void side_menu_clear(struct side_menu *m)
{
  assert(m != nullptr);
  assert(m->visible);
  assert(m->type == MENU_DIR || m->type == MENU_PLAYLIST);
  assert(m->menu.list.main != nullptr);
  assert(m->menu.list.copy == nullptr);

  m->menu.list.main.reset();
  side_menu_init_menu(m);
  menu_set_items_numbering(m->menu.list.main.get(),
                           m->type == MENU_PLAYLIST &&
                               options_get_bool("PlaylistNumbering"));

  menu_set_show_format(m->menu.list.main.get(), options_get_bool("ShowFormat"));
  menu_set_show_time(m->menu.list.main.get(),
                     strcasecmp(options_get_symb("ShowTime"), "no"));
  menu_set_info_attr_normal(m->menu.list.main.get(), get_color(CLR_MENU_ITEM_INFO));
  menu_set_info_attr_sel(m->menu.list.main.get(),
                         get_color(CLR_MENU_ITEM_INFO_SELECTED));
  menu_set_info_attr_marked(m->menu.list.main.get(),
                            get_color(CLR_MENU_ITEM_INFO_MARKED));
  menu_set_info_attr_sel_marked(m->menu.list.main.get(),
                                get_color(CLR_MENU_ITEM_INFO_MARKED_SELECTED));
}

/* Fill the directory or playlist side menu with this content. */
static void side_menu_make_list_content(struct side_menu *m,
                                        const struct plist *files,
                                        const std::vector<std::string> &dirs,
                                        const std::vector<std::string> &playlists,
                                        const int add_up_dir)
{
  struct menu_item *added;
  int i;

  assert(m != nullptr);
  assert(m->type == MENU_DIR || m->type == MENU_PLAYLIST);
  assert(m->menu.list.main != nullptr);
  assert(m->menu.list.copy == nullptr);

  side_menu_clear(m);

  if (add_up_dir)
  {
    added = menu_add(m->menu.list.main.get(), "../", F_DIR, "..");
    menu_item_set_attr_normal(added, get_color(CLR_MENU_ITEM_DIR));
    menu_item_set_attr_sel(added, get_color(CLR_MENU_ITEM_DIR_SELECTED));
  }

  for (i = 0; i < static_cast<int>(dirs.size()); i++)
  {
    std::string title;

    if (options_get_bool("FileNamesIconv"))
    {
      title = files_iconv_str(strrchr(dirs[i].c_str(), '/') + 1);
      title += "/";
    }
    else
    {
      title = strrchr(dirs[i].c_str(), '/') + 1;
      title += "/";
    }

    added = menu_add(m->menu.list.main.get(), title.c_str(), F_DIR, dirs[i].c_str());
    menu_item_set_attr_normal(added, get_color(CLR_MENU_ITEM_DIR));
    menu_item_set_attr_sel(added, get_color(CLR_MENU_ITEM_DIR_SELECTED));
  }

  for (i = 0; i < static_cast<int>(playlists.size()); i++)
  {
    added = menu_add(m->menu.list.main.get(),
                     strrchr(playlists[i].c_str(), '/') + 1,
                     F_PLAYLIST, playlists[i].c_str());
    menu_item_set_attr_normal(added, get_color(CLR_MENU_ITEM_PLAYLIST));
    menu_item_set_attr_sel(added, get_color(CLR_MENU_ITEM_PLAYLIST_SELECTED));
  }

  /* playlist items */
  for (i = 0; i < static_cast<int>(files->items.size()); i++)
  {
    if (!plist_deleted(files, i))
    {
      add_to_menu(m->menu.list.main.get(), files, i,
                  m->type == MENU_PLAYLIST &&
                      options_get_bool("PlaylistFullPaths"));
    }
  }

  m->total_time = plist_total_time(files, &m->total_time_for_all);
}

static void clear_area(WINDOW *w, const int posx, const int posy,
                       const int width, const int height)
{
  int y;
  char line[512];

  assert(width < ssizeof(line));

  memset(line, ' ', width);
  line[width] = 0;

  wattrset(w, get_color(CLR_BACKGROUND));
  for (y = posy; y < posy + height; y++)
  {
    wmove(w, y, posx);
    xwaddstr(w, line);
  }
}

static void side_menu_draw_frame(const struct side_menu *m)
{
  std::string title;

  assert(m != nullptr);
  assert(m->visible);

  if (!m->title.empty())
  {
    if (static_cast<int>(strwidth(m->title.c_str())) > m->width - 4)
    {
      std::string tail = xstrtail(m->title.c_str(), m->width - 7);
      title = "..." + tail;
    }
    else
    {
      title = m->title;
    }
  }

  /* Border */
  wattrset(m->win, get_color(CLR_FRAME));

  /* upper left corner */
  wmove(m->win, m->posy, m->posx);
  waddch(m->win, lines.ulcorn);

  /* upper line */
  whline(m->win, lines.horiz, m->width - 2);

  /* upper right corner */
  wmove(m->win, m->posy, m->posx + m->width - 1);
  waddch(m->win, lines.urcorn);

  /* left line */
  wmove(m->win, m->posy + 1, m->posx);
  wvline(m->win, lines.vert, m->height - 1);

  /* right line */
  wmove(m->win, m->posy + 1, m->posx + m->width - 1);
  wvline(m->win, lines.vert, m->height - 1);

  if (m->posy + m->height < LINES - 4)
  {
    /* bottom left corner */
    wmove(m->win, m->posy + m->height - 1, m->posx);
    waddch(m->win, lines.llcorn);

    /* bottom line */
    whline(m->win, lines.horiz, m->width - 2);

    /* bottom right corner */
    wmove(m->win, m->posy + m->height - 1, m->posx + m->width - 1);
    waddch(m->win, lines.lrcorn);
  }

  /* The title */
  if (!title.empty())
  {
    wmove(m->win, m->posy, m->posx + m->width / 2 - strwidth(title.c_str()) / 2 - 1);

    wattrset(m->win, get_color(CLR_FRAME));
    waddch(m->win, lines.rtee);

    wattrset(m->win, get_color(CLR_WIN_TITLE));
    xwaddstr(m->win, title.c_str());

    wattrset(m->win, get_color(CLR_FRAME));
    waddch(m->win, lines.ltee);
  }
}

static void side_menu_draw(const struct side_menu *m, const int active)
{
  assert(m != nullptr);
  assert(m->visible);

  clear_area(m->win, m->posx, m->posy, m->width, m->height);
  side_menu_draw_frame(m);

  if (m->type == MENU_DIR || m->type == MENU_PLAYLIST || m->type == MENU_THEMES)
  {
    menu_draw(m->menu.list.main.get(), active);
    if (options_get_bool("UseCursorSelection"))
    {
      menu_set_cursor(m->menu.list.main.get());
    }
  }
  else
  {
    abort();
  }
}

static void side_menu_cmd(struct side_menu *m, const enum key_cmd cmd)
{
  assert(m != nullptr);
  assert(m->visible);

  if (m->type == MENU_DIR || m->type == MENU_PLAYLIST || m->type == MENU_THEMES)
  {
    switch (cmd)
    {
      case KEY_CMD_MENU_DOWN:
        menu_driver(m->menu.list.main.get(), REQ_DOWN);
        break;
      case KEY_CMD_MENU_UP:
        menu_driver(m->menu.list.main.get(), REQ_UP);
        break;
      case KEY_CMD_MENU_NPAGE:
        menu_driver(m->menu.list.main.get(), REQ_PGDOWN);
        break;
      case KEY_CMD_MENU_PPAGE:
        menu_driver(m->menu.list.main.get(), REQ_PGUP);
        break;
      case KEY_CMD_MENU_FIRST:
        menu_driver(m->menu.list.main.get(), REQ_TOP);
        break;
      case KEY_CMD_MENU_LAST:
        menu_driver(m->menu.list.main.get(), REQ_BOTTOM);
        break;
      default:
        abort();
    }
  }
  else
  {
    abort();
  }
}

static enum file_type side_menu_curritem_get_type(const struct side_menu *m)
{
  struct menu_item *mi;

  assert(m != nullptr);
  assert(m->visible);
  assert(m->type == MENU_DIR || m->type == MENU_PLAYLIST ||
         m->type == MENU_THEMES);

  mi = menu_curritem(m->menu.list.main.get());

  if (mi)
  {
    return menu_item_get_type(mi);
  }

  return F_OTHER;
}

static std::string side_menu_get_curr_file(const struct side_menu *m)
{
  struct menu_item *mi;

  assert(m != nullptr);
  assert(m->visible);
  assert(m->type == MENU_DIR || m->type == MENU_PLAYLIST ||
         m->type == MENU_THEMES);

  mi = menu_curritem(m->menu.list.main.get());

  if (mi)
  {
    return menu_item_get_file(mi);
  }

  return "";
}

static struct side_menu *find_side_menu(struct main_win *w,
                                        const enum side_menu_type type)
{
  size_t ix;

  assert(w != nullptr);

  for (ix = 0; ix < std::size(w->menus); ix += 1)
  {
    struct side_menu *m = &w->menus[ix];

    if (m->visible && m->type == type)
    {
      return m;
    }
  }

  abort(); /* menu not found - BUG */
}

static void side_menu_set_curr_item_title(struct side_menu *m,
                                          const char *title)
{
  assert(m != nullptr);
  assert(m->visible);
  assert(title != nullptr);

  menu_setcurritem_title(m->menu.list.main.get(), title);
}

/* Update menu item using the playlist item. */
static void update_menu_item(struct menu_item *mi, const struct plist *plist,
                             const int n, const int full_path)
{
  bool made_from_tags;
  std::string title;
  const struct plist_item *item;

  assert(mi != nullptr);
  assert(plist != nullptr);
  assert(n >= 0);

  item = &plist->items[n];

  if (item->tags && item->tags->time != -1)
  {
    std::string time_str = sec_to_min(item->tags->time);
    menu_item_set_time(mi, time_str.c_str());
  }
  else if (item->tags && item->tags->unreadable)
  {
    /* No decoder can play this file: show it the same way a playback
     * failure does, without waiting for a play attempt. */
    menu_item_set_time(mi, "ERROR");
    menu_item_set_attr_normal(mi, get_color(CLR_ERROR));
    menu_item_set_attr_sel(mi, get_color(CLR_ERROR) | A_REVERSE);
    menu_item_set_attr_marked(mi, get_color(CLR_ERROR));
    menu_item_set_attr_sel_marked(mi, get_color(CLR_ERROR) | A_REVERSE);
  }
  else
  {
    menu_item_set_time(mi, "");
  }

  made_from_tags = (options_get_bool("ReadTags") && !item->title_tags.empty());

  if (made_from_tags)
  {
    title = item->title_tags;
  }
  else
  {
    title = file_title(item->file.c_str());
    if (!full_path)
    {
      size_t slash = title.rfind('/');
      if (slash != std::string::npos && slash != 0)
      {
        title = title.substr(slash + 1);
      }
    }
  }

  menu_item_set_title(mi, title.c_str());

  if (item->tags && !item->tags->real_format.empty())
  {
    /* Content does not match the extension: show the true format in the
     * error colour. */
    menu_item_set_format(mi, item->tags->real_format.c_str());
    menu_item_set_format_attr(mi, get_color(CLR_ERROR));
  }
  else
  {
    std::string type_name = file_type_name(item->file.c_str());
    menu_item_set_format(mi, type_name.c_str());
    menu_item_set_format_attr(mi, 0);
  }

  if (full_path && !made_from_tags)
  {
    menu_item_set_align(mi, MENU_ALIGN_RIGHT);
  }
  else
  {
    menu_item_set_align(mi, MENU_ALIGN_LEFT);
  }

  menu_item_set_queue_pos(mi, item->queue_pos);
}

/* Update item title and time for this item if it's present on this menu.
 * Return a non-zero value if the item is visible. */
static int side_menu_update_item(struct side_menu *m, const struct plist *plist,
                                 const int n)
{
  struct menu_item *mi;
  int visible = 0;
  std::string file;

  assert(m != nullptr);
  assert(m->visible);
  assert(m->type == MENU_DIR || m->type == MENU_PLAYLIST);
  assert(plist != nullptr);
  assert(in_range(n, plist->items.size()));

  file = plist_get_file(plist, n);
  assert(!file.empty());

  if ((mi = menu_find(m->menu.list.main.get(), file.c_str())))
  {
    update_menu_item(mi, plist, n,
                     m->type == MENU_PLAYLIST &&
                         options_get_bool("PlaylistFullpaths"));
    visible = menu_is_visible(m->menu.list.main.get(), mi);
  }
  if (m->menu.list.copy && (mi = menu_find(m->menu.list.copy.get(), file.c_str())))
  {
    update_menu_item(mi, plist, n,
                     m->type == MENU_PLAYLIST &&
                         options_get_bool("PlaylistFullpaths"));
    visible = visible || menu_is_visible(m->menu.list.main.get(), mi);
  }

  m->total_time = plist_total_time(plist, &m->total_time_for_all);

  return visible;
}

static void side_menu_unmark_file(struct side_menu *m)
{
  assert(m != nullptr);
  assert(m->visible);
  assert(m->type == MENU_DIR || m->type == MENU_PLAYLIST);

  menu_unmark_item(m->menu.list.main.get());
  if (m->menu.list.copy)
  {
    menu_unmark_item(m->menu.list.copy.get());
  }
}

static void side_menu_mark_file(struct side_menu *m, const char *file)
{
  assert(m != nullptr);
  assert(m->visible);
  assert(m->type == MENU_DIR || m->type == MENU_PLAYLIST);

  menu_mark_item(m->menu.list.main.get(), file);
  if (m->menu.list.copy)
  {
    menu_mark_item(m->menu.list.copy.get(), file);
  }
}

static void side_menu_add_file(struct side_menu *m, const char *file,
                               const char *title, const enum file_type type)
{
  menu_add(m->menu.list.main.get(), title, type, file);
}

static int side_menu_add_plist_item(struct side_menu *m,
                                    const struct plist *plist, const int num)
{
  int visible;

  assert(m != nullptr);
  assert(plist != nullptr);
  assert(m->visible);
  assert(m->type == MENU_DIR || m->type == MENU_PLAYLIST);

  visible = add_to_menu(
      (m->menu.list.copy ? m->menu.list.copy : m->menu.list.main).get(), plist, num,
      m->type == MENU_PLAYLIST && options_get_bool("PlaylistFullPaths"));
  m->total_time = plist_total_time(plist, &m->total_time_for_all);

  return visible;
}

static int side_menu_is_time_for_all(const struct side_menu *m)
{
  assert(m != nullptr);
  assert(m->visible);

  return m->total_time_for_all;
}

static int side_menu_get_files_time(const struct side_menu *m)
{
  assert(m != nullptr);
  assert(m->visible);

  return m->total_time;
}

static void side_menu_update_show_time(struct side_menu *m)
{
  assert(m != nullptr);
  assert(m->visible);
  assert(m->type == MENU_DIR || m->type == MENU_PLAYLIST);

  menu_set_show_time(m->menu.list.main.get(),
                     strcasecmp(options_get_symb("ShowTime"), "no"));
}

static void side_menu_update_show_format(struct side_menu *m)
{
  assert(m != nullptr);
  assert(m->visible);
  assert(m->type == MENU_DIR || m->type == MENU_PLAYLIST);

  menu_set_show_format(m->menu.list.main.get(), options_get_bool("ShowFormat"));
}

static void side_menu_get_state(const struct side_menu *m,
                                struct side_menu_state *st)
{
  assert(m != nullptr);
  assert(st != nullptr);
  assert(m->visible);
  assert(m->type == MENU_DIR || m->type == MENU_PLAYLIST);

  menu_get_state(m->menu.list.main.get(), &st->menu_state);
}

static void side_menu_set_state(struct side_menu *m,
                                const struct side_menu_state *st)
{
  assert(m != nullptr);
  assert(st != nullptr);
  assert(m->visible);
  assert(m->type == MENU_DIR || m->type == MENU_PLAYLIST);

  menu_set_state(m->menu.list.main.get(), &st->menu_state);
}

static void side_menu_del_item(struct side_menu *m, const char *file)
{
  assert(m != nullptr);
  assert(m->visible);
  assert(m->type == MENU_DIR || m->type == MENU_PLAYLIST);

  menu_del_item((m->menu.list.copy ? m->menu.list.copy : m->menu.list.main).get(),
                file);
}

static void side_menu_set_plist_time(struct side_menu *m, const int time,
                                     const int time_for_all)
{
  assert(m != nullptr);
  assert(time >= 0);
  assert(m->type == MENU_DIR || m->type == MENU_PLAYLIST);

  m->total_time = time;
  m->total_time_for_all = time_for_all;
}

/* Replace the menu with one having only those items which contain 'pattern'.
 * If no items match, don't do anything.
 * Return the number of matching items. */
static int side_menu_filter(struct side_menu *m, const char *pattern)
{
  assert(m != nullptr);
  assert(pattern != nullptr);
  assert(m->menu.list.main != nullptr);

  unique_menu filtered_menu(menu_filter_pattern(
      (m->menu.list.copy ? m->menu.list.copy : m->menu.list.main).get(),
      pattern));

  int nitems = menu_nitems(filtered_menu.get());
  if (nitems == 0)
  {
    return 0;
  }

  if (m->menu.list.copy)
  {
    m->menu.list.main.reset();
  }
  else
  {
    m->menu.list.copy = std::move(m->menu.list.main);
  }

  m->menu.list.main = std::move(filtered_menu);

  return nitems;
}

static void side_menu_use_main(struct side_menu *m)
{
  assert(m != nullptr);
  assert(m->menu.list.main != nullptr);

  if (m->menu.list.copy)
  {
    m->menu.list.main = std::move(m->menu.list.copy);
  }
}

static void side_menu_make_visible(struct side_menu *m, const char *file)
{
  assert(m != nullptr);
  assert(m->visible);
  assert(m->type == MENU_PLAYLIST || m->type == MENU_DIR);
  assert(file != nullptr);

  if (!m->menu.list.copy)
  {
    menu_make_visible(m->menu.list.main.get(), file);
  }
}

static void side_menu_swap_items(struct side_menu *m, const char *file1,
                                 const char *file2)
{
  assert(m != nullptr);
  assert(m->visible);
  assert(m->type == MENU_PLAYLIST || m->type == MENU_DIR);
  assert(file1 != nullptr);
  assert(file2 != nullptr);
  assert(m->menu.list.main != nullptr);
  assert(m->menu.list.copy == nullptr);

  menu_swap_items(m->menu.list.main.get(), file1, file2);
}

static void side_menu_select_file(struct side_menu *m, const char *file)
{
  assert(m != nullptr);
  assert(file != nullptr);

  if (m->type == MENU_DIR || m->type == MENU_PLAYLIST)
  {
    menu_setcurritem_file(m->menu.list.main.get(), file);
  }
  else
  {
    abort();
  }
}

static void side_menu_resize(struct side_menu *m,
                             const struct window_params *wp)
{
  assert(m != nullptr);

  m->posx = wp->x;
  m->posy = wp->y;
  m->height = wp->height;
  m->width = wp->width;

  if (m->type == MENU_DIR || m->type == MENU_PLAYLIST || m->type == MENU_THEMES)
  {
    menu_update_size(m->menu.list.main.get(), m->posx + 1, m->posy + 1, m->width - 2,
                     side_menu_get_menu_height(m));
    if (m->menu.list.copy)
    {
      menu_update_size(m->menu.list.copy.get(), m->posx + 1, m->posy + 1,
                       m->width - 2, side_menu_get_menu_height(m));
    }
  }
  else
  {
    abort();
  }
}

static void main_win_draw_too_small_screen(const struct main_win *w)
{
  static const char msg[] = "...TERMINAL TOO SMALL...";
  int height;
  int width;
  int x;

  assert(w != nullptr);
  assert(w->too_small);

  werase(w->win);
  wbkgd(w->win, get_color(CLR_BACKGROUND));

  /* Centre in the window rather than on the screen. The window is only
   * LINES - 4 tall, so LINES / 2 can fall outside it and a row outside the
   * window draws nothing at all. */
  getmaxyx(w->win, height, width);

  x = (width - static_cast<int>(sizeof(msg) - 1)) / 2;
  if (x < 0)
  {
    x = 0;
  }

  wattrset(w->win, get_color(CLR_MESSAGE));

  /* Truncate on a window too narrow for the whole message, so that something
   * is shown instead of nothing. */
  xmvwaddnstr(w->win, height / 2, x, msg, width - x);
}

static void main_win_draw_help_screen(const struct main_win *w)
{
  int i;
  int max_lines;
  int help_lines;
  char **help;

  assert(w != nullptr);
  assert(w->in_help);

  max_lines = w->help_screen_top + LINES - 6;

  help = get_keys_help(&help_lines);

  werase(w->win);
  wbkgd(w->win, get_color(CLR_BACKGROUND));

  wmove(w->win, 0, 0);
  if (w->help_screen_top != 0)
  {
    wattrset(w->win, get_color(CLR_MESSAGE));
    xmvwaddstr(w->win, 0, COLS / 2 - (sizeof("...MORE...") - 1) / 2,
               "...MORE...");
  }
  wmove(w->win, 1, 0);
  wattrset(w->win, get_color(CLR_LEGEND));
  for (i = w->help_screen_top; i < max_lines && i < help_lines; i++)
  {
    xwaddstr(w->win, help[i]);
    waddch(w->win, '\n');
  }
  if (i != help_lines)
  {
    wattrset(w->win, get_color(CLR_MESSAGE));
    xmvwaddstr(w->win, LINES - 5, COLS / 2 - (sizeof("...MORE...") - 1) / 2,
               "...MORE...");
  }
}

/* While updates are held, changed items and the screen wait to be drawn. */
static bool updates_held = false;
static bool draw_pending = false;

static void main_win_draw(struct main_win *w)
{
  size_t ix;

  draw_pending = false;

  if (w->in_help)
  {
    main_win_draw_help_screen(w);
  }
  else if (w->too_small)
  {
    main_win_draw_too_small_screen(w);
  }
  else
  {
    werase(w->win);

    /* Draw all visible menus.  Draw the selected menu last. */
    for (ix = 0; ix < std::size(w->menus); ix += 1)
    {
      if (w->menus[ix].visible && ix != static_cast<size_t>(w->selected_menu))
      {
        side_menu_draw(&w->menus[ix], 0);
      }
    }

    side_menu_draw(&w->menus[w->selected_menu], 1);
  }
}

static enum side_menu_type iface_to_side_menu(const enum iface_menu iface_menu)
{
  switch (iface_menu)
  {
    case IFACE_MENU_PLIST:
      return MENU_PLAYLIST;
    case IFACE_MENU_DIR:
      return MENU_DIR;
    default:
      abort(); /* BUG */
  }
}

static void main_win_set_dir_content(struct main_win *w,
                                     const enum iface_menu iface_menu,
                                     const struct plist *files,
                                     const std::vector<std::string> &dirs,
                                     const std::vector<std::string> &playlists)
{
  struct side_menu *m;

  assert(w != nullptr);

  m = find_side_menu(w, iface_to_side_menu(iface_menu));

  side_menu_make_list_content(m, files, dirs, playlists,
                              iface_menu == IFACE_MENU_DIR);
  if (!w->curr_file.empty())
  {
    side_menu_mark_file(m, w->curr_file.c_str());
  }
  main_win_draw(w);
}

static void main_win_set_title(struct main_win *w,
                               const enum side_menu_type type,
                               const char *title)
{
  struct side_menu *m;

  assert(w != nullptr);
  assert(title != nullptr);

  m = find_side_menu(w, type);
  side_menu_set_title(m, title);
  main_win_draw(w);
}

static void main_win_update_dir_content(struct main_win *w,
                                        const enum iface_menu iface_menu,
                                        const struct plist *files,
                                        const std::vector<std::string> &dirs,
                                        const std::vector<std::string> &playlists)
{
  struct side_menu *m;
  struct side_menu_state ms;

  assert(w != nullptr);

  m = find_side_menu(w,
                     iface_menu == IFACE_MENU_DIR ? MENU_DIR : MENU_PLAYLIST);

  std::string selected = side_menu_get_curr_file(m);
  side_menu_get_state(m, &ms);
  side_menu_make_list_content(m, files, dirs, playlists, 1);
  side_menu_set_state(m, &ms);
  /* Other files may have moved the selected one to another row. */
  menu_setcurritem_file(m->menu.list.main.get(), selected.c_str());
  if (!w->curr_file.empty())
  {
    side_menu_mark_file(m, w->curr_file.c_str());
  }
  main_win_draw(w);
}

static void main_win_switch_to(struct main_win *w,
                               const enum side_menu_type menu)
{
  size_t ix;

  assert(w != nullptr);

  if (w->selected_menu == 2) /* if the themes menu is selected */
  {
    side_menu_destroy(&w->menus[2]);
  }

  for (ix = 0; ix < std::size(w->menus); ix += 1)
  {
    if (w->menus[ix].type == menu)
    {
      w->selected_menu = ix;
      break;
    }
  }

  assert(ix < std::size(w->menus));

  main_win_draw(w);
}

static void main_win_switch_to_help(struct main_win *w)
{
  assert(w != nullptr);

  w->in_help = 1;
  main_win_draw(w);
}

static void main_win_create_themes_menu(struct main_win *w)
{
  struct window_params p;

  assert(w != nullptr);

  p.x = 0;
  p.y = 0;
  p.width = COLS;
  p.height = LINES - 4;

  side_menu_init(&w->menus[2], MENU_THEMES, w->win, &p);
  side_menu_set_title(&w->menus[2], "Themes");
}

static void main_win_menu_cmd(struct main_win *w, const enum key_cmd cmd)
{
  assert(w != nullptr);

  side_menu_cmd(&w->menus[w->selected_menu], cmd);
  main_win_draw(w);
}

static enum file_type main_win_curritem_get_type(const struct main_win *w)
{
  assert(w != nullptr);

  return side_menu_curritem_get_type(&w->menus[w->selected_menu]);
}

static std::string main_win_get_curr_file(const struct main_win *w)
{
  assert(w != nullptr);

  return side_menu_get_curr_file(&w->menus[w->selected_menu]);
}

static int main_win_in_dir_menu(const struct main_win *w)
{
  assert(w != nullptr);

  return w->menus[w->selected_menu].type == MENU_DIR;
}

static int main_win_in_help(const struct main_win *w)
{
  assert(w != nullptr);

  return w->in_help;
}

static int main_win_in_plist_menu(const struct main_win *w)
{
  assert(w != nullptr);

  return w->menus[w->selected_menu].type == MENU_PLAYLIST;
}

static int main_win_in_theme_menu(const struct main_win *w)
{
  assert(w != nullptr);

  return w->menus[w->selected_menu].type == MENU_THEMES;
}

static void main_win_set_curr_item_title(struct main_win *w, const char *title)
{
  assert(w != nullptr);
  assert(title != nullptr);

  side_menu_set_curr_item_title(&w->menus[w->selected_menu], title);
  main_win_draw(w);
}

/* Update item title and time on all menus where it's present. */
static void main_win_update_item(struct main_win *w,
                                 const enum iface_menu iface_menu,
                                 const struct plist *plist, const int n)
{
  struct side_menu *m;

  assert(w != nullptr);
  assert(plist != nullptr);
  assert(in_range(n, plist->items.size()));

  m = find_side_menu(w, iface_to_side_menu(iface_menu));

  if (side_menu_update_item(m, plist, n))
  {
    if (updates_held) draw_pending = true;
    else main_win_draw(w);
  }
}

/* Mark the played file on all lists of files or unmark it when file is nullptr. */
static void main_win_set_played_file(struct main_win *w, const char *file)
{
  size_t ix;

  assert(w != nullptr);

  w->curr_file = file ? file : "";

  for (ix = 0; ix < std::size(w->menus); ix += 1)
  {
    struct side_menu *m = &w->menus[ix];

    if (m->visible && (m->type == MENU_DIR || m->type == MENU_PLAYLIST))
    {
      side_menu_unmark_file(m);
      if (file)
      {
        side_menu_mark_file(m, file);
      }
    }
  }

  main_win_draw(w);
}

static int main_win_menu_filter(struct main_win *w, const char *pattern)
{
  int num;

  assert(w != nullptr);
  assert(pattern != nullptr);

  num = side_menu_filter(&w->menus[w->selected_menu], pattern);

  if (num)
  {
    main_win_draw(w);
  }

  return num;
}

static void main_win_clear_filter_menu(struct main_win *w)
{
  assert(w != nullptr);

  side_menu_use_main(&w->menus[w->selected_menu]);
  main_win_draw(w);
}

static void main_win_set_plist_time(struct main_win *w, const int time,
                                    const int time_for_all)
{
  struct side_menu *m;

  assert(w != nullptr);

  m = find_side_menu(w, MENU_PLAYLIST);
  side_menu_set_plist_time(m, time, time_for_all);
}

static void main_win_add_to_plist(struct main_win *w, const struct plist *plist,
                                  const int num)
{
  struct side_menu *m;
  int need_redraw;

  assert(plist != nullptr);

  m = find_side_menu(w, MENU_PLAYLIST);
  need_redraw = side_menu_add_plist_item(m, plist, num);
  if (!w->curr_file.empty())
  {
    side_menu_mark_file(m, w->curr_file.c_str());
  }
  if (need_redraw)
  {
    main_win_draw(w);
  }
}

static void main_win_add_file(struct main_win *w, const char *file,
                              const char *title, const enum file_type type)
{
  assert(w != nullptr);
  assert(file != nullptr);
  assert(title != nullptr);

  side_menu_add_file(&w->menus[w->selected_menu], file, title, type);
  main_win_draw(w);
}

static int main_win_get_files_time(const struct main_win *w,
                                   const enum iface_menu menu)
{
  struct side_menu *m;

  assert(w != nullptr);

  m = find_side_menu(const_cast<struct main_win *>(w), iface_to_side_menu(menu));

  return side_menu_get_files_time(m);
}

static int main_win_is_time_for_all(const struct main_win *w,
                                    const enum iface_menu menu)
{
  struct side_menu *m;

  assert(w != nullptr);

  m = find_side_menu(const_cast<struct main_win *>(w), iface_to_side_menu(menu));

  return side_menu_is_time_for_all(m);
}

static int main_win_get_curr_files_time(const struct main_win *w)
{
  assert(w != nullptr);

  return side_menu_get_files_time(&w->menus[w->selected_menu]);
}

static int main_win_is_curr_time_for_all(const struct main_win *w)
{
  assert(w != nullptr);

  return side_menu_is_time_for_all(&w->menus[w->selected_menu]);
}

static void main_win_handle_help_key(struct main_win *w,
                                     const struct iface_key *k)
{
  int help_lines;

  assert(w != nullptr);
  assert(w->in_help);

  get_keys_help(&help_lines);

  if ((k->type == IFACE_KEY_FUNCTION &&
       (k->key.func == KEY_DOWN || k->key.func == KEY_NPAGE)) ||
      (k->key.ucs == '\n'))
  {
    if (w->help_screen_top + LINES - 5 <= help_lines)
    {
      w->help_screen_top++;
    }
  }
  else
  {
    if (k->type == IFACE_KEY_FUNCTION &&
        (k->key.func == KEY_UP || k->key.func == KEY_PPAGE))
    {
      if (w->help_screen_top > 0)
      {
        w->help_screen_top--;
      }
    }
    else if (k->key.func != KEY_RESIZE)
    {
      w->in_help = 0;
    }
  }

  main_win_draw(w);
}

static void main_win_swap_plist_items(struct main_win *w, const char *file1,
                                      const char *file2)
{
  struct side_menu *m;

  assert(w != nullptr);
  assert(file1 != nullptr);
  assert(file2 != nullptr);

  m = find_side_menu(w, MENU_PLAYLIST);
  side_menu_swap_items(m, file1, file2);
  main_win_draw(w);
}

static void main_win_use_layout(struct main_win *w, std::vector<std::string> &layout_fmt)
{
  struct main_win_layout l;

  assert(w != nullptr);

  w->layout_fmt = &layout_fmt;

  if (!parse_layout(&l, layout_fmt, COLS, LINES - 4))
  {
    /* Too small for this layout. Leave the menus as they are; the too
     * small screen is drawn instead. */
    main_win_draw(w);
    return;
  }

  side_menu_resize(&w->menus[0], &l.menus[0]);
  side_menu_resize(&w->menus[1], &l.menus[1]);

  main_win_draw(w);
}

static void validate_layouts()
{
  struct main_win_layout l;
  std::vector<std::string> *layout_fmt;

  layout_fmt = &options_get_list("Layout1");
  if (layout_fmt->empty()
      || !parse_layout(&l, *layout_fmt, LAYOUT_REFERENCE_SIZE,
                       LAYOUT_REFERENCE_SIZE))
  {
    interface_fatal("Layout1 is malformed!");
  }

  layout_fmt = &options_get_list("Layout2");
  if (!layout_fmt->empty()
      && !parse_layout(&l, *layout_fmt, LAYOUT_REFERENCE_SIZE,
                       LAYOUT_REFERENCE_SIZE))
  {
    interface_fatal("Layout2 is malformed!");
  }

  layout_fmt = &options_get_list("Layout3");
  if (!layout_fmt->empty()
      && !parse_layout(&l, *layout_fmt, LAYOUT_REFERENCE_SIZE,
                       LAYOUT_REFERENCE_SIZE))
  {
    interface_fatal("Layout3 is malformed!");
  }
}

/* Handle terminal size change. */
static void main_win_resize(struct main_win *w)
{
  struct main_win_layout l;

  assert(w != nullptr);

  keypad(w->win, TRUE);
  wresize(w->win, LINES - 4, COLS);
  werase(w->win);

  if (!parse_layout(&l, *w->layout_fmt, COLS, LINES - 4))
  {
    /* Too small for the layout. The too small screen is drawn instead, so
     * leave the menus at their old geometry. */
    assert(w->too_small);
    main_win_draw(w);
    return;
  }

  side_menu_resize(&w->menus[0], &l.menus[0]);
  side_menu_resize(&w->menus[1], &l.menus[1]);

  if (w->menus[2].visible)
  { /* Themes menu */
    struct window_params p;

    p.x = 0;
    p.y = 0;
    p.width = COLS;
    p.height = LINES - 4;

    side_menu_resize(&w->menus[2], &p);
  }

  main_win_draw(w);
}

static void main_win_make_visible(struct main_win *w,
                                  const enum side_menu_type type,
                                  const char *file)
{
  struct side_menu *m;

  assert(w != nullptr);
  assert(file != nullptr);

  m = find_side_menu(w, type);
  side_menu_make_visible(m, file);
  main_win_draw(w);
}

static void main_win_update_show_time(struct main_win *w)
{
  size_t ix;

  assert(w != nullptr);

  for (ix = 0; ix < std::size(w->menus); ix += 1)
  {
    struct side_menu *m = &w->menus[ix];

    if (m->visible && (m->type == MENU_DIR || m->type == MENU_PLAYLIST))
    {
      side_menu_update_show_time(&w->menus[ix]);
    }
  }

  main_win_draw(w);
}

static void main_win_select_file(struct main_win *w, const char *file)
{
  assert(w != nullptr);
  assert(file != nullptr);

  side_menu_select_file(&w->menus[w->selected_menu], file);
  main_win_draw(w);
}

static void main_win_update_show_format(struct main_win *w)
{
  size_t ix;

  assert(w != nullptr);

  for (ix = 0; ix < std::size(w->menus); ix += 1)
  {
    struct side_menu *m = &w->menus[ix];

    if (m->visible && (m->type == MENU_DIR || m->type == MENU_PLAYLIST))
    {
      side_menu_update_show_format(&w->menus[ix]);
    }
  }

  main_win_draw(w);
}

static void main_win_del_plist_item(struct main_win *w, const char *file)
{
  struct side_menu *m;

  assert(w != nullptr);
  assert(file != nullptr);

  m = find_side_menu(w, MENU_PLAYLIST);
  side_menu_del_item(m, file);
  main_win_draw(w);
}

static void main_win_clear_plist(struct main_win *w)
{
  struct side_menu *m;

  assert(w != nullptr);

  m = find_side_menu(w, MENU_PLAYLIST);
  side_menu_clear(m);
  main_win_draw(w);
}

/* Write to a file and log but otherwise ignore any error. */
static void soft_write(int fd, const void *buf, size_t count)
{
  ssize_t rc;

  rc = write(fd, buf, count);
  if (rc < 0)
  {
    log_errno("write() failed", errno);
  }
}

/* Set the has_xterm variable. */
static void detect_term()
{
  char *term;

  term = getenv("TERM");
  if (term)
  {
    const std::vector<std::string> &xterms = options_get_list("XTerms");

    has_xterm = std::find(xterms.begin(), xterms.end(), term) != xterms.end();
  }
}

static void xterm_set_title(const int state, const char *title)
{
  if (has_xterm && options_get_bool("SetXtermTitle"))
  {
    soft_write(1, "\033]0;", sizeof("\033]0;") - 1);
    soft_write(1, "MOC ", sizeof("MOC ") - 1);

    switch (state)
    {
      case STATE_PLAY:
        soft_write(1, "[play]", sizeof("[play]") - 1);
        break;
      case STATE_STOP:
        soft_write(1, "[stop]", sizeof("[stop]") - 1);
        break;
      case STATE_PAUSE:
        soft_write(1, "[pause]", sizeof("[pause]") - 1);
        break;
    }

    if (title)
    {
      soft_write(1, " - ", sizeof(" - ") - 1);
      if (options_get_bool("NonUTFXterm"))
      {
        std::string iconv_title = xterm_iconv_str(title);
        soft_write(1, iconv_title.c_str(), iconv_title.length());
      }
      else
      {
        soft_write(1, title, strlen(title));
      }
    }

    soft_write(1, "\007", 1);
  }
}

static void xterm_clear_title()
{
  if (has_xterm && options_get_bool("SetXtermTitle"))
  {
    soft_write(1, "\033]2;\007", sizeof("\033]2;\007") - 1);
  }
}

/* Set the has_screen variable. */
static void detect_screen()
{
  char *term, *window;

  term = getenv("TERM");
  window = getenv("WINDOW");
  if (term && window && isdigit(*window))
  {
    const std::vector<std::string> &screen_terms = options_get_list("ScreenTerms");

    has_screen = std::find(screen_terms.begin(), screen_terms.end(), term) !=
                 screen_terms.end();
  }
}

#define SCREEN_TITLE_START "\033k"
#define SCREEN_TITLE_END "\033\\"
static void screen_set_title(const int state, const char *title)
{
  if (has_screen && options_get_bool("SetScreenTitle"))
  {
    soft_write(1, SCREEN_TITLE_START, sizeof(SCREEN_TITLE_START) - 1);
    soft_write(1, "MOC ", sizeof("MOC ") - 1);

    switch (state)
    {
      case STATE_PLAY:
        soft_write(1, "[play]", sizeof("[play]") - 1);
        break;
      case STATE_STOP:
        soft_write(1, "[stop]", sizeof("[stop]") - 1);
        break;
      case STATE_PAUSE:
        soft_write(1, "[pause]", sizeof("[pause]") - 1);
        break;
    }

    if (title)
    {
      soft_write(1, " - ", sizeof(" - ") - 1);
      soft_write(1, title, strlen(title));
    }

    soft_write(1, SCREEN_TITLE_END, sizeof(SCREEN_TITLE_END) - 1);
  }
}

static void screen_clear_title()
{
  if (has_screen && options_get_bool("SetScreenTitle"))
  {
    soft_write(1, SCREEN_TITLE_START, sizeof(SCREEN_TITLE_START) - 1);
    soft_write(1, SCREEN_TITLE_END, sizeof(SCREEN_TITLE_END) - 1);
  }
}

/* Based on ASCIILines option initialize line characters with curses lines or
 * ASCII characters. */
static void init_lines()
{
  if (options_get_bool("ASCIILines"))
  {
    lines.vert = '|';
    lines.horiz = '-';
    lines.ulcorn = '+';
    lines.urcorn = '+';
    lines.llcorn = '+';
    lines.lrcorn = '+';
    lines.rtee = '|';
    lines.ltee = '|';
  }
  else
  {
    lines.vert = ACS_VLINE;
    lines.horiz = ACS_HLINE;
    lines.ulcorn = ACS_ULCORNER;
    lines.urcorn = ACS_URCORNER;
    lines.llcorn = ACS_LLCORNER;
    lines.lrcorn = ACS_LRCORNER;
    lines.rtee = ACS_RTEE;
    lines.ltee = ACS_LTEE;
  }
}

/* Decide whether the terminal can show the interface at its current size.
 * A layout that is valid but cannot fit counts as too small: the layout
 * itself was already checked by validate_layouts() at startup. */
static void check_term_size(struct main_win *mw, struct info_win *iw)
{
  struct main_win_layout l;

  mw->too_small = iw->too_small =
      COLS < 38 || LINES < 6
      || !parse_layout(&l, *mw->layout_fmt, COLS, LINES - 4);
}

/* Update the title with the current fill. */
static void bar_update_title(struct bar *b)
{
  size_t maxsize, len, total_space, left_space, right_space;
  int margin = 0;
  assert(b != nullptr);
  assert(b->show_val);
  assert(sizeof(b->title) > (size_t)b->width);

  maxsize = b->width;

  if (b->show_pct)
  {
    maxsize -= 5;
  }
  len = std::min(b->orig_title.size(), maxsize - 2 * margin);

  // center text
  total_space = maxsize - 2 * margin - len;
  left_space = total_space / 2 + margin;
  right_space = left_space;

  memset(b->title, ' ', left_space * sizeof(char));
  memcpy(b->title + left_space, b->orig_title.c_str(), len);
  if (total_space % 2)
  {
    // pad
    b->title[left_space + len++] = ' ';
  }

  if (b->show_pct)
  {
    snprintf(b->title + left_space + len, 6, " %3.0f%%", b->filled);
  }

  memset(b->title + b->width - right_space, ' ', right_space * sizeof(char));
  b->title[b->width] = 0;
}

/* Returns true when the title changed and the bar needs redrawing. */
static bool bar_set_title(struct bar *b, const char *title)
{
  assert(b != nullptr);
  assert(b->show_val);
  assert(title != nullptr);
  assert(strlen(title) < sizeof(b->title) - 5);

  if (b->orig_title == title)
  {
    return false;
  }

  b->orig_title = title;
  bar_update_title(b);

  return true;
}

static void bar_init(struct bar *b, int width, const char *title,
                     const int show_val, const int show_pct,
                     const int fill_color, const int empty_color)
{
  assert(b != nullptr);
  /* Clamp rather than insist: the bars are not drawn while the terminal is
   * too small to have a sensible width, and a very wide one must not run
   * past the title buffer. A later resize gives the real width. */
  if (width < BAR_MIN_WIDTH)
  {
    width = BAR_MIN_WIDTH;
  }
  else if (width > BAR_TITLE_SIZE - 1)
  {
    width = BAR_TITLE_SIZE - 1;
  }
  assert(title != nullptr || !show_val);

  b->width = width;
  b->filled = 0.0;
  b->show_val = show_val;
  b->show_pct = show_pct;
  b->fill_color = fill_color;
  b->empty_color = empty_color;

  if (show_val)
  {
    b->orig_title = title;
    bar_update_title(b);
  }
  else
  {
    b->orig_title = "";
    memset(b->title, ' ', b->width);
    b->title[b->width] = 0;
  }
}

static void bar_draw(const struct bar *b, WINDOW *win, const int pos_x,
                     const int pos_y)
{
  int fill_chars; /* how many chars are "filled" */

  assert(b != nullptr);
  assert(win != nullptr);
  assert(in_range(pos_x, COLS - b->width));
  assert(in_range(pos_y, LINES));

  fill_chars = b->filled * b->width / 100.0;

  wattrset(win, b->fill_color);
  xmvwaddnstr(win, pos_y, pos_x, b->title, fill_chars);

  wattrset(win, b->empty_color);
  xwaddstr(win, b->title + fill_chars);
}

/* Returns true when the fill changed and the bar needs redrawing. */
static bool bar_set_fill(struct bar *b, const double fill)
{
  assert(b != nullptr);
  assert(fill >= 0.0);

  const float filled = static_cast<float>(std::min(fill, 100.0));

  if (b->filled == filled)
  {
    return false;
  }

  b->filled = filled;

  if (b->show_val)
  {
    bar_update_title(b);
  }

  return true;
}

static void bar_resize(struct bar *b, int width)
{
  assert(b != nullptr);
  /* Clamp rather than insist: the bars are not drawn while the terminal is
   * too small to have a sensible width, and a very wide one must not run
   * past the title buffer. A later resize gives the real width. */
  if (width < BAR_MIN_WIDTH)
  {
    width = BAR_MIN_WIDTH;
  }
  else if (width > BAR_TITLE_SIZE - 1)
  {
    width = BAR_TITLE_SIZE - 1;
  }

  b->width = width;

  if (b->show_val)
  {
    bar_update_title(b);
  }
  else
  {
    memset(b->title, ' ', b->width);
    b->title[b->width] = 0;
  }
}

static struct queued_message queued_message_create(enum message_type type)
{
  struct queued_message result{};

  result.type = type;
  result.timeout = 0;
  result.callback = nullptr;
  result.data = nullptr;

  return result;
}

static void set_startup_message(struct info_win *w)
{
  assert(w != nullptr);

  w->current_message = queued_message_create(NORMAL_MSG);
  w->current_message->msg = STARTUP_MESSAGE;
  w->current_message->timeout = time(nullptr);
  w->current_message->timeout += options_get_int("MessageLingerTime");

  if (is_help_still_h())
  {
    struct queued_message msg = queued_message_create(NORMAL_MSG);

    msg.msg = "Press 'h' for the list of commands.";
    msg.timeout = options_get_int("MessageLingerTime");

    w->queued_messages.push_back(std::move(msg));
  }
}

/* Width of the mixer bar, which is the configured width once the terminal is
 * wide enough for it.  The bar is drawn MIXER_BAR_RIGHT_SPACE from the right
 * edge, so a narrow terminal has to have a narrower bar or it would start left
 * of the window frame. */
static int mixer_bar_width()
{
  return std::min(options_get_int("MixerBarWidth"),
                  COLS - MIXER_BAR_RIGHT_SPACE - MIXER_BAR_LEFT_LIMIT);
}

/* Is there room left for the bar once the status field has its share? */
static bool mixer_bar_visible()
{
  return mixer_bar_width() >= BAR_MIN_WIDTH;
}

static void info_win_init(struct info_win *w)
{
  assert(w != nullptr);

  w->win = newwin(4, COLS, LINES - 4, 0);
  wbkgd(w->win, get_color(CLR_BACKGROUND));

  w->queued_messages.clear();
  w->queued_message_errors = 0;

  w->too_small = 0;

  w->state_stereo = false;
  w->state_shuffle = false;
  w->state_repeat = false;
  w->state_next = false;
  w->state_play = STATE_STOP;


  w->bitrate = -1;
  w->rate = -1;

  w->files_in_queue = 0;

  w->curr_time = -1;
  w->total_time = -1;
  w->block_start = -1;
  w->block_end = -1;

  w->title = "";
  w->status_msg[0] = 0;

  w->in_entry = 0;
  entry_history_init(&w->dirs_history);
  entry_history_init(&w->user_history);

  set_startup_message(w);

  bar_init(&w->mixer_bar, mixer_bar_width(), "", 1, 1,
           get_color(CLR_MIXER_BAR_FILL), get_color(CLR_MIXER_BAR_EMPTY));
  bar_init(&w->time_bar, COLS - 4, "", 1,
           options_get_bool("ShowTimePercent") ? 1 : 0,
           get_color(CLR_TIME_BAR_FILL), get_color(CLR_TIME_BAR_EMPTY));
}

static void info_win_destroy(struct info_win *w)
{
  assert(w != nullptr);

  if (w->win)
  {
    delwin(w->win);
  }
  if (w->in_entry)
  {
    entry_destroy(&w->entry);
  }

  entry_history_clear(&w->dirs_history);
  entry_history_clear(&w->user_history);
}

/* Set the cursor position in the right place if needed. */
static void info_win_update_curs(const struct info_win *w)
{
  assert(w != nullptr);

  if (w->in_entry && !w->too_small)
  {
    entry_draw(&w->entry, w->win, 1, 0);
  }
}

/* Returns true when the bar was redrawn and the screen needs refreshing. */
static bool info_win_set_mixer_name(struct info_win *w, const char *name)
{
  assert(w != nullptr);
  assert(name != nullptr);

  if (!bar_set_title(&w->mixer_bar, name) || w->in_entry || w->too_small
      || !mixer_bar_visible())
  {
    return false;
  }

  bar_draw(&w->mixer_bar, w->win,
           COLS - w->mixer_bar.width - MIXER_BAR_RIGHT_SPACE, 0);
  info_win_update_curs(w);

  return true;
}

/* Width of the status field. It gives way to the playlist time frame, which is
 * the next thing along the row, so that the two do not overlap on a narrow
 * terminal. */
static int status_field_width()
{
  return std::max(0, std::min(STATUS_MSG_SIZE - 1,
                              COLS - PLIST_TIME_WIDTH - 1 - 6));
}

static void info_win_draw_status(const struct info_win *w)
{
  assert(w != nullptr);

  if (!w->in_entry && !w->too_small)
  {
    wattrset(w->win, get_color(CLR_STATUS));
    wmove(w->win, 0, 6);
    xwprintw(w->win, "%-*.*s", status_field_width(), status_field_width(),
             w->status_msg);

    info_win_update_curs(w);
  }
}

static void info_win_set_status(struct info_win *w, const char *msg)
{
  assert(w != nullptr);
  assert(msg != nullptr);
  strncpy(w->status_msg, msg, sizeof(w->status_msg) - 1);
  w->status_msg[sizeof(w->status_msg) - 1] = '\0';
  info_win_draw_status(w);
}

/* The queue counter is "-Q:nnn-" when drawn and clears 9 columns of frame
 * otherwise. */
#define QUEUE_COUNTER_WIDTH 7
#define QUEUE_COUNTER_CLEAR 9

static void info_win_draw_files_in_queue(const struct info_win *w)
{
  const int hstart = 5 + sizeof(w->status_msg) + 2;
  int space;

  assert(w != nullptr);

  /* Keep the counter clear of whatever comes next along the row: the mixer
   * bar and its frame when there is one, the playlist time otherwise. */
  if (mixer_bar_visible())
  {
    space = COLS - w->mixer_bar.width - MIXER_BAR_RIGHT_SPACE - 1 - hstart;
  }
  else
  {
    space = COLS - PLIST_TIME_WIDTH - hstart;
  }

  if (space < 0)
  {
    space = 0;
  }

  if (!w->in_entry && !w->too_small)
  {
    if (w->files_in_queue && space >= QUEUE_COUNTER_WIDTH)
    {
      wattrset(w->win, get_color(CLR_STATUS));
      mvwaddch(w->win, 0, hstart, lines.rtee);
      xwprintw(w->win, "Q:%3d", w->files_in_queue);
      waddch(w->win, lines.ltee);
    }
    else if (space > 0)
    {
      wattrset(w->win, get_color(CLR_FRAME));
      mvwhline(w->win, 0, hstart, lines.horiz,
               space < QUEUE_COUNTER_CLEAR ? space : QUEUE_COUNTER_CLEAR);
    }
  }

  info_win_update_curs(w);
}

static void info_win_set_files_in_queue(struct info_win *w, const int num)
{
  assert(w != nullptr);
  assert(num >= 0);

  w->files_in_queue = num;
  info_win_draw_files_in_queue(w);
}

static void info_win_draw_state(const struct info_win *w)
{
  const char *state_symbol;

  assert(w != nullptr);

  switch (w->state_play)
  {
    case STATE_PLAY:
      state_symbol = " >";
      break;
    case STATE_STOP:
      state_symbol = "[]";
      break;
    case STATE_PAUSE:
      state_symbol = "||";
      break;
    default:
      abort(); /* BUG */
  }

  if (!w->too_small)
  {
    wattrset(w->win, get_color(CLR_STATE));
    xmvwaddstr(w->win, 1, 1, state_symbol);
  }

  info_win_update_curs(w);
}

/* Draw the title or the message (informative or error). */
static void info_win_draw_title(const struct info_win *w)
{
  assert(w != nullptr);

  if (!w->too_small)
  {
    clear_area(w->win, 4, 1, COLS - 5, 1);

    if (w->current_message && !w->current_message->msg.empty() &&
        w->current_message->timeout >= time(nullptr))
    {
      wattrset(w->win, w->current_message->type == ERROR_MSG
                           ? get_color(CLR_ERROR)
                           : get_color(CLR_MESSAGE));
      xmvwaddnstr(w->win, 1, 4, w->current_message->msg.c_str(), COLS - 5);
    }
    else
    {
      wattrset(w->win, get_color(CLR_TITLE));
      xmvwaddnstr(w->win, 1, 4, w->title.c_str(), COLS - 5);
    }
  }

  info_win_update_curs(w);
}

static void info_win_set_state(struct info_win *w, const int state)
{
  assert(w != nullptr);
  assert(state == STATE_PLAY || state == STATE_STOP || state == STATE_PAUSE);

  w->state_play = state;
  xterm_set_title(state, w->title.c_str());
  screen_set_title(state, w->title.c_str());
  info_win_draw_state(w);
}

static void info_win_draw_time(const struct info_win *w)
{
  assert(w != nullptr);

  if (!w->too_small)
  {
    /* current time */
    std::string time_str = sec_to_min(w->curr_time != -1 ? w->curr_time : 0);
    wattrset(w->win, get_color(CLR_TIME_CURRENT));
    xmvwaddstr(w->win, 2, 1, time_str.c_str());

    /* time left */
    if (w->total_time > 0 && w->curr_time >= 0 && w->total_time >= w->curr_time)
    {
      time_str = sec_to_min(w->total_time - w->curr_time);
      wmove(w->win, 2, 7);
      wattrset(w->win, get_color(CLR_TIME_LEFT));
      xwaddstr(w->win, time_str.c_str());
    }
    else
    {
      xmvwaddstr(w->win, 2, 7, "     ");
    }

    /* total time */
    time_str = sec_to_min(w->total_time != -1 ? w->total_time : 0);
    wmove(w->win, 2, 14);
    wattrset(w->win, get_color(CLR_TIME_TOTAL));
    xwaddstr(w->win, time_str.c_str());

    bar_draw(&w->time_bar, w->win, 2, 3);
  }
  info_win_update_curs(w);
}

static void info_win_draw_block(const struct info_win *w)
{
  assert(w != nullptr);

  if (!w->too_small)
  {
    bar_draw(&w->time_bar, w->win, 2, 3);
  }
  info_win_update_curs(w);
}

static void info_win_set_curr_time(struct info_win *w, const int time)
{
  assert(w != nullptr);
  assert(time >= -1);

  w->curr_time = time;
  if (w->total_time > 0 && w->curr_time >= 0)
  {
    double fill = (w->curr_time >= w->total_time - 1)
                      ? 100.0
                      : w->curr_time * 100.0 / w->total_time;
    bar_set_fill(&w->time_bar, fill);
  }
  else
  {
    bar_set_fill(&w->time_bar, 0.0);
  }

  info_win_draw_time(w);
}

static void info_win_set_total_time(struct info_win *w, const int time)
{
  assert(w != nullptr);
  assert(time >= -1);

  w->total_time = time;

  if (w->total_time > 0 && w->curr_time >= 0)
  {
    bar_set_fill(&w->time_bar, w->curr_time * 100.0 / w->total_time);
  }
  else
  {
    bar_set_fill(&w->time_bar, 0.0);
  }

  info_win_draw_time(w);
}

static void info_win_set_block_title(struct info_win *w)
{
  assert(w != nullptr);

  if (w->total_time == -1)
  {
    bar_set_title(&w->time_bar, "");
  }
  else if (w->block_start == -1 || w->block_end == -1)
  {
    bar_set_title(&w->time_bar, "");
  }
  else if (w->block_start == 0 && w->block_end == w->total_time)
  {
    bar_set_title(&w->time_bar, "");
  }
  else
  {
    int start_pos, end_pos;
    const char *decorators;

    start_pos = w->block_start * w->time_bar.width / w->total_time;
    if (w->block_end < w->total_time)
    {
      end_pos = w->block_end * w->time_bar.width / w->total_time;
    }
    else
    {
      end_pos = w->time_bar.width - 1;
    }

    std::string new_title(w->time_bar.width, ' ');
    decorators = options_get_str("BlockDecorators");
    if (start_pos == end_pos)
    {
      new_title[start_pos] = decorators[1];
    }
    else
    {
      new_title[start_pos] = decorators[0];
      new_title[end_pos] = decorators[2];
    }

    bar_set_title(&w->time_bar, new_title.c_str());
  }
}

static void info_win_set_block(struct info_win *w, const int block_start,
                               const int block_end)
{
  assert(w != nullptr);
  assert(block_start == -1 || in_closed_range(0, block_start, w->total_time));
  assert(block_end == -1 || in_closed_range(0, block_end, w->total_time));

  info_win.block_start = block_start;
  info_win.block_end = block_end;

  info_win_set_block_title(w);
  info_win_draw_block(w);
}

static void info_win_set_played_title(struct info_win *w, const char *title)
{
  assert(w != nullptr);

  if (w->title.empty() && !title)
  {
    return;
  }

  if (title && w->title == title)
  {
    return;
  }

  w->title = title ? title : "";
  xterm_set_title(w->state_play, title);
  screen_set_title(w->state_play, title);
  info_win_draw_title(w);
}

static void info_win_draw_rate(const struct info_win *w)
{
  assert(w != nullptr);

  wattrset(w->win, get_color(CLR_SOUND_PARAMS));
  wmove(w->win, 2, 22);
  if (w->rate != -1)
  {
    xwprintw(w->win, "%3d", w->rate);
  }
  else
  {
    xwaddstr(w->win, "   ");
  }
}

static void info_win_draw_bitrate(const struct info_win *w)
{
  assert(w != nullptr);

  if (!w->too_small)
  {
    wattrset(w->win, get_color(CLR_SOUND_PARAMS));
    wmove(w->win, 2, 29);
    if (w->bitrate != -1)
    {
      xwprintw(w->win, "%4d", std::min(w->bitrate, 9999));
    }
    else
    {
      xwaddstr(w->win, "    ");
    }
  }
  info_win_update_curs(w);
}

static void info_win_set_bitrate(struct info_win *w, const int bitrate)
{
  assert(w != nullptr);
  assert(bitrate >= -1);

  w->bitrate = bitrate > 0 ? bitrate : -1;
  info_win_draw_bitrate(w);
}

static void info_win_set_rate(struct info_win *w, const int rate)
{
  assert(w != nullptr);
  assert(rate >= -1);

  w->rate = rate > 0 ? rate : -1;
  info_win_draw_rate(w);
}

/* Returns true when the bar was redrawn and the screen needs refreshing. */
static bool info_win_set_mixer_value(struct info_win *w, const int value)
{
  assert(w != nullptr);

  if (!bar_set_fill(&w->mixer_bar, static_cast<double>(value)) ||
      w->in_entry || w->too_small || !mixer_bar_visible())
  {
    return false;
  }

  bar_draw(&w->mixer_bar, w->win,
           COLS - w->mixer_bar.width - MIXER_BAR_RIGHT_SPACE, 0);

  return true;
}

/* Draw a switch that is turned on or off in form of [TITLE]. */
static void info_win_draw_switch(const struct info_win *w, const int posx,
                                 const int posy, const char *title,
                                 const bool value)
{
  /* Width of "[title]". */
  const int width = static_cast<int>(strlen(title)) + 2;

  assert(w != nullptr);
  assert(title != nullptr);

  /* Leave the switch out rather than let it reach the right frame
   * character. ncurses wraps an overrun onto the frame line below, and a
   * position at or past COLS makes wmove() fail without moving, so the
   * text would land wherever the previous field left the cursor. */
  if (!w->too_small && posx >= 0 && posx + width <= COLS - 1)
  {
    wattrset(w->win, get_color(value ? CLR_INFO_ENABLED : CLR_INFO_DISABLED));
    wmove(w->win, posy, posx);
    xwprintw(w->win, "[%s]", title);
  }
  info_win_update_curs(w);
}

/* The option indicators, with short labels for a narrow terminal and the
 * columns MOC has always drawn them at. */
static const struct
{
  const char *full;
  const char *abbrev;
  int fixed_x;
} option_switches[] = {{"STEREO", "ST", 38},
                       {"SHUFFLE", "SH", 53},
                       {"REPEAT", "RE", 63},
                       {"NEXT", "NX", 72}};

#define OPTION_SWITCHES \
  (sizeof(option_switches) / sizeof(option_switches[0]))

/* First column the indicators may use, after the bitrate field. */
#define OPTION_SWITCHES_START 38

/* Width of "[title]" plus one column of padding. */
static int option_switch_width(const char *title)
{
  return static_cast<int>(strlen(title)) + 3;
}

/* Last column a run of the switches packed together would write to. */
static int option_switches_end(const bool abbrev)
{
  size_t i;
  int x = OPTION_SWITCHES_START;

  for (i = 0; i < OPTION_SWITCHES; i++)
  {
    x += option_switch_width(abbrev ? option_switches[i].abbrev
                                    : option_switches[i].full);
  }

  /* Drop the padding after the last one. */
  return x - 2;
}

static void info_win_draw_options_state(const struct info_win *w)
{
  size_t i;
  int x;
  bool packed;
  bool abbrev;

  assert(w != nullptr);

  const bool value[OPTION_SWITCHES] = {w->state_stereo, w->state_shuffle,
                                       w->state_repeat, w->state_next};

  /* Widest arrangement that fits, so nothing moves on a wide terminal:
   * the historical columns, then the same labels packed together, then the
   * short labels. Anything that still does not fit is left out by
   * info_win_draw_switch(). */
  packed = option_switches[OPTION_SWITCHES - 1].fixed_x
               + option_switch_width(option_switches[OPTION_SWITCHES - 1].full)
               - 1 > COLS - 1;
  abbrev = packed && option_switches_end(false) > COLS - 2;

  x = OPTION_SWITCHES_START;
  for (i = 0; i < OPTION_SWITCHES; i++)
  {
    const char *title =
        abbrev ? option_switches[i].abbrev : option_switches[i].full;

    info_win_draw_switch(w, packed ? x : option_switches[i].fixed_x, 2, title,
                         value[i]);
    x += option_switch_width(title);
  }
}

static void info_win_make_entry(struct info_win *w, const enum entry_type type)
{
  struct entry_history *history;
  const char *prompt;

  assert(w != nullptr);
  assert(!w->in_entry);

  prompt = nullptr;
  switch (type)
  {
    case ENTRY_GO_DIR:
      history = &w->dirs_history;
      break;
    case ENTRY_USER_QUERY:
      history = &w->user_history;
      prompt = w->current_message->prompt.c_str();
      break;
    default:
      history = nullptr;
  }

  entry_init(&w->entry, type, COLS - 4, history, prompt);
  w->in_entry = 1;
  curs_set(1);
  entry_draw(&w->entry, w->win, 1, 0);
}

/* Display the next queued message. */
static void info_win_display_msg(struct info_win *w)
{
  int msg_changed;

  assert(w != nullptr);

  msg_changed = 0;
  if (w->current_message && time(nullptr) > w->current_message->timeout)
  {
    w->callback = w->current_message->callback;
    w->data = w->current_message->data;
    w->current_message.reset();
    msg_changed = 1;
  }

  if (!w->current_message && !w->queued_messages.empty() && !w->in_entry)
  {
    w->current_message = std::move(w->queued_messages.front());
    w->queued_messages.pop_front();
    if (w->current_message->type == ERROR_MSG)
    {
      w->queued_message_errors -= 1;
    }

    if (msg_changed && !w->current_message->msg.empty() &&
        options_get_bool("PrefixQueuedMessages"))
    {
      const char *decorator;

      decorator = options_get_str("ErrorMessagesQueued");
      w->current_message->msg = "(" +
                                std::to_string(w->queued_messages.size()) +
                                (w->queued_message_errors ? decorator : "") +
                                ") " + w->current_message->msg;
    }

    if (w->current_message->type == QUERY_MSG)
    {
      info_win_make_entry(w, ENTRY_USER_QUERY);
      w->current_message->timeout = 86400;
    }

    w->current_message->timeout += time(nullptr);
    msg_changed = 1;
  }

  if (msg_changed)
  {
    info_win_draw_title(w);
  }
}

/* Force the next queued message to be displayed. */
static void info_win_disable_msg(struct info_win *w)
{
  assert(w != nullptr);

  if (w->current_message)
  {
    w->current_message->timeout = 0;
    info_win_display_msg(w);
  }
}

/* Clear all queued messages. */
static void info_win_clear_msg(struct info_win *w)
{
  assert(w != nullptr);

  w->queued_messages.clear();
  w->queued_message_errors = 0;

  w->current_message.reset();
}

/* Queue a new message for display. */
static void info_win_msg(struct info_win *w, const char *msg,
                         enum message_type msg_type, const char *prompt,
                         t_user_reply_callback *callback, void *data)
{
  struct queued_message this_msg = queued_message_create(msg_type);

  assert(w != nullptr);
  assert(msg != nullptr || prompt != nullptr);

  if (msg)
  {
    this_msg.msg = msg;
  }
  if (prompt)
  {
    this_msg.prompt = prompt;
  }
  this_msg.timeout = options_get_int("MessageLingerTime");
  this_msg.callback = callback;
  this_msg.data = data;

  w->queued_messages.push_back(std::move(this_msg));
  if (msg_type == ERROR_MSG)
  {
    w->queued_message_errors += 1;
  }

  info_win_display_msg(w);
}

static void iface_win_user_reply(struct info_win *w, const char *reply)
{
  assert(w != nullptr);

  if (w->callback)
  {
    w->callback(reply, w->data);
  }
}

static void info_win_user_history_add(struct info_win *w, const char *text)
{
  assert(w != nullptr);

  entry_history_add(&w->user_history, text);
}

static void info_win_set_channels(struct info_win *w, const int channels)
{
  assert(w != nullptr);
  assert(channels == 1 || channels == 2);

  w->state_stereo = (channels == 2);
  info_win_draw_options_state(w);
}

static int info_win_in_entry(const struct info_win *w)
{
  assert(w != nullptr);

  return w->in_entry;
}

static enum entry_type info_win_get_entry_type(const struct info_win *w)
{
  assert(w != nullptr);
  assert(w->in_entry);

  return entry_get_type(&w->entry);
}

static void info_win_set_option_state(struct info_win *w, const char *name,
                                      const bool value)
{
  assert(w != nullptr);
  assert(name != nullptr);

  if (!strcasecmp(name, "Shuffle"))
  {
    w->state_shuffle = value;
  }
  else if (!strcasecmp(name, "Repeat"))
  {
    w->state_repeat = value;
  }
  else if (!strcasecmp(name, "AutoNext"))
  {
    w->state_next = value;
  }

  else
  {
    abort();
  }

  info_win_draw_options_state(w);
}

/* Convert time in second to min:sec text format(for total time in playlist).
 * 'buff' must be 48 chars long. */
static void sec_to_min_plist(char *buff, const int seconds)
{
  assert(seconds >= 0);
  if (seconds < 999 * 60 * 60 - 1)
  {
    /* the time is less than 999 * 60 minutes */
    int hour, min, sec;
    hour = seconds / 3600;
    min = (seconds / 60) % 60;
    sec = seconds % 60;

    snprintf(buff, 48, "%03d:%02d:%02d", hour, min, sec);
  }
  else
  {
    snprintf(buff, 48, "!!!!!!!!!");
  }
}

static void info_win_draw_files_time(const struct info_win *w)
{
  assert(w != nullptr);

  if (!w->in_entry && !w->too_small)
  {
    char buf[48];

    sec_to_min_plist(buf, w->plist_time);
    wmove(w->win, 0, COLS - PLIST_TIME_WIDTH);
    wattrset(w->win, get_color(CLR_PLIST_TIME));
    waddch(w->win, w->plist_time_for_all ? ' ' : '>');
    xwaddstr(w->win, buf);
    info_win_update_curs(w);
  }
}

/* Set the total time for files in the displayed menu. If time_for_all
 * has a non zero value, the time is for all files. */
static void info_win_set_files_time(struct info_win *w, const int time,
                                    const int time_for_all)
{
  assert(w != nullptr);

  w->plist_time = time;
  w->plist_time_for_all = time_for_all;

  info_win_draw_files_time(w);
}

/* Update the message timeout, redraw the window if needed. */
static void info_win_tick(struct info_win *w) { info_win_display_msg(w); }

/* Draw static elements of info_win: frames, legend etc. */
static void info_win_draw_static_elements(const struct info_win *w)
{
  assert(w != nullptr);

  if (!w->too_small)
  {
    /* window frame */
    wattrset(w->win, get_color(CLR_FRAME));
    wborder(w->win, lines.vert, lines.vert, lines.horiz, lines.horiz,
            lines.ltee, lines.rtee, lines.llcorn, lines.lrcorn);

    /* mixer frame */
    if (mixer_bar_visible())
    {
      mvwaddch(w->win, 0,
               COLS - 1 - w->mixer_bar.width - MIXER_BAR_RIGHT_SPACE,
               lines.rtee);
      mvwaddch(w->win, 0, COLS - MIXER_BAR_RIGHT_SPACE, lines.ltee);
    }

    /* playlist time frame */
    mvwaddch(w->win, 0, COLS - 13, lines.rtee);
    mvwaddch(w->win, 0, COLS - 2, lines.ltee);

    /* total time frames */
    wattrset(w->win, get_color(CLR_TIME_TOTAL_FRAMES));
    mvwaddch(w->win, 2, 13, '[');
    mvwaddch(w->win, 2, 19, ']');

    /* time bar frame */
    wattrset(w->win, get_color(CLR_FRAME));
    mvwaddch(w->win, 3, COLS - 2, lines.ltee);
    mvwaddch(w->win, 3, 1, lines.rtee);

    /* status line frame */
    mvwaddch(w->win, 0, 5, lines.rtee);
    if (6 + status_field_width() < COLS - PLIST_TIME_WIDTH - 1)
    {
      mvwaddch(w->win, 0, 6 + status_field_width(), lines.ltee);
    }

    /* rate and bitrate units */
    wmove(w->win, 2, 25);
    wattrset(w->win, get_color(CLR_LEGEND));
    xwaddstr(w->win, "kHz	 kbps");
  }

  info_win_update_curs(w);
}

static void info_win_draw(const struct info_win *w)
{
  assert(w != nullptr);

  if (!w->too_small)
  {
    info_win_draw_static_elements(w);
    info_win_draw_state(w);
    info_win_draw_time(w);
    info_win_draw_block(w);
    info_win_draw_title(w);
    info_win_draw_options_state(w);
    info_win_draw_status(w);
    info_win_draw_files_in_queue(w);
    info_win_draw_files_time(w);
    info_win_draw_bitrate(w);
    info_win_draw_rate(w);

    if (w->in_entry)
    {
      entry_draw(&w->entry, w->win, 1, 0);
    }
    else if (mixer_bar_visible())
    {
      bar_draw(&w->mixer_bar, w->win,
               COLS - w->mixer_bar.width - MIXER_BAR_RIGHT_SPACE, 0);
    }

    bar_draw(&w->time_bar, w->win, 2, 3);
  }
  info_win_update_curs(w);
}

static void info_win_entry_disable(struct info_win *w)
{
  assert(w != nullptr);
  assert(w->in_entry);

  entry_destroy(&w->entry);
  w->in_entry = 0;

  if (!options_get_bool("UseCursorSelection"))
  {
    curs_set(0);
  }
  info_win_draw(w);
}

/* Handle a key while in entry. main_win is used to update the menu (filter
 * only matching items) when ENTRY_SEARCH is used. */
static void info_win_entry_handle_key(struct info_win *iw, struct main_win *mw,
                                      const struct iface_key *k)
{
  enum key_cmd cmd;
  enum entry_type type;

  assert(iw != nullptr);
  assert(mw != nullptr);
  assert(iw->in_entry);

  cmd = get_key_cmd(CON_ENTRY, k);
  type = entry_get_type(&iw->entry);

  if (type == ENTRY_SEARCH)
  {
    if (k->type == IFACE_KEY_CHAR)
    {
      if (iswprint(k->key.ucs))
      {
        entry_add_char(&iw->entry, k->key.ucs);
        std::string text = entry_get_text(&iw->entry);
        if (!main_win_menu_filter(mw, text.c_str()))
        {
          entry_back_space(&iw->entry);
        }
      }
    }
    else if (k->key.func == KEY_BACKSPACE)
    {
      entry_back_space(&iw->entry);
      std::string text = entry_get_text(&iw->entry);
      main_win_menu_filter(mw, text.c_str());
    }
    else if (cmd == KEY_CMD_CANCEL)
    {
      main_win_clear_filter_menu(mw);
      info_win_entry_disable(iw);
    }
    else
    {
      enum key_cmd cmd = get_key_cmd(CON_MENU, k);

      if (cmd == KEY_CMD_MENU_UP || cmd == KEY_CMD_MENU_DOWN ||
          cmd == KEY_CMD_MENU_NPAGE || cmd == KEY_CMD_MENU_PPAGE ||
          cmd == KEY_CMD_MENU_FIRST || cmd == KEY_CMD_MENU_LAST)
      {
        main_win_menu_cmd(mw, cmd);
      }
    }
  }
  else
  {
    if (k->type == IFACE_KEY_CHAR)
    {
      if (iswprint(k->key.ucs))
      {
        entry_add_char(&iw->entry, k->key.ucs);
      }
    }
    else if (k->key.func == KEY_LEFT)
    {
      entry_curs_left(&iw->entry);
    }
    else if (k->key.func == KEY_RIGHT)
    {
      entry_curs_right(&iw->entry);
    }
    else if (k->key.func == KEY_BACKSPACE)
    {
      entry_back_space(&iw->entry);
    }
    else if (k->key.func == KEY_DC)
    {
      entry_del_char(&iw->entry);
    }
    else if (k->key.func == KEY_HOME)
    {
      entry_home(&iw->entry);
    }
    else if (k->key.func == KEY_END)
    {
      entry_end(&iw->entry);
    }
    else if (cmd == KEY_CMD_CANCEL)
    {
      info_win_entry_disable(iw);
      if (type == ENTRY_USER_QUERY)
      {
        iface_user_reply(nullptr);
      }
    }
    else if ((type == ENTRY_GO_DIR || type == ENTRY_USER_QUERY) &&
             cmd != KEY_CMD_WRONG)
    {
      if (cmd == KEY_CMD_HISTORY_UP)
      {
        entry_set_history_up(&iw->entry);
      }
      else if (cmd == KEY_CMD_HISTORY_DOWN)
      {
        entry_set_history_down(&iw->entry);
      }
      else if (cmd == KEY_CMD_DELETE_START)
      {
        entry_del_to_start(&iw->entry);
      }
      else if (cmd == KEY_CMD_DELETE_END)
      {
        entry_del_to_end(&iw->entry);
      }
    }
  }

  if (iw->in_entry) /* the entry could be disabled above */
  {
    entry_draw(&iw->entry, iw->win, 1, 0);
  }
}

static void info_win_entry_set_text(struct info_win *w, const char *text)
{
  assert(w != nullptr);
  assert(text != nullptr);
  assert(w->in_entry);

  entry_set_text(&w->entry, text);
  entry_draw(&w->entry, w->win, 1, 0);
}

static std::string info_win_entry_get_text(const struct info_win *w)
{
  assert(w != nullptr);
  assert(w->in_entry);

  return entry_get_text(&w->entry);
}

static void info_win_entry_history_add(struct info_win *w)
{
  assert(w != nullptr);
  assert(w->in_entry);

  entry_add_text_to_history(&w->entry);
}

static void info_win_entry_set_file(struct info_win *w, const char *file)
{
  assert(w != nullptr);
  assert(w->in_entry);
  assert(file != nullptr);

  entry_set_file(&w->entry, file);
}

static std::string info_win_entry_get_file(const struct info_win *w)
{
  assert(w != nullptr);
  assert(w->in_entry);

  return entry_get_file(&w->entry);
}

/* Handle terminal size change. */
static void info_win_resize(struct info_win *w)
{
  assert(w != nullptr);
  keypad(w->win, TRUE);
  wresize(w->win, 4, COLS);
  mvwin(w->win, LINES - 4, 0);
  werase(w->win);

  /* The bars are not drawn while the terminal is too small, and they have
   * no valid width at that size, so leave them alone until it grows. */
  if (!w->too_small)
  {
    bar_resize(&w->mixer_bar, mixer_bar_width());
    bar_resize(&w->time_bar, COLS - 4);
    info_win_set_block_title(w);
  }

  if (w->in_entry)
  {
    entry_resize(&w->entry, COLS - 4);
  }

  info_win_draw(w);
}

void windows_init()
{
  if (getenv("ESCDELAY") == nullptr)
  {
#ifdef HAVE_SET_ESCDELAY
    set_escdelay(25);
#else
    setenv("ESCDELAY", "25", 0);
#endif
  }

  utf8_init();
  if (!initscr())
  {
    fatal("Can't initialize terminal!");
  }
  screen_initialized = 1;
  validate_layouts();
  cbreak();
  noecho();
  if (!options_get_bool("UseCursorSelection"))
  {
    curs_set(0);
  }
  use_default_colors();

  detect_term();
  detect_screen();
  start_color();
  theme_init(has_xterm);
  init_lines();

  main_win_init(&main_win, options_get_list("Layout1"));
  info_win_init(&info_win);

  check_term_size(&main_win, &info_win);

  main_win_draw(&main_win);
  info_win_draw(&info_win);

  wnoutrefresh(main_win.win);
  wnoutrefresh(info_win.win);
  doupdate();

  iface_initialized = 1;
}

void windows_reset()
{
  if (screen_initialized)
  {
    screen_initialized = 0;

    /* endwin() sometimes fails on X-terminals when we get SIGCHLD
     * at this moment.  Double invocation seems to solve this. */
    if (endwin() == ERR && endwin() == ERR)
    {
      logit("endwin() failed!");
    }

    /* Make sure that the next line after we exit will be "clear". */
    printf("\n");
    fflush(stdout);
  }
}

void windows_end()
{
  if (iface_initialized)
  {
    iface_initialized = 0;

    main_win_destroy(&main_win);
    info_win_clear_msg(&info_win);
    info_win_destroy(&info_win);

    xterm_clear_title();
    screen_clear_title();
    utf8_cleanup();
  }

  windows_reset();
}

static void iface_refresh_screen()
{
  if (updates_held) return;

  /* We must do it in proper order to get the right cursor position. */
  if (iface_in_entry())
  {
    wnoutrefresh(main_win.win);
    wnoutrefresh(info_win.win);
  }
  else
  {
    wnoutrefresh(info_win.win);
    wnoutrefresh(main_win.win);
  }
  doupdate();
}

/* Hold drawing while handling many events, then draw everything once. */
void iface_hold_updates(const bool hold)
{
  updates_held = hold;

  if (!hold)
  {
    if (draw_pending) main_win_draw(&main_win);
    iface_refresh_screen();
  }
}

/* Set state of the options displayed in the information window. */
void iface_set_option_state(const char *name, const bool value)
{
  assert(name != nullptr);

  info_win_set_option_state(&info_win, name, value);
  iface_refresh_screen();
}

/* Set the mixer name. */
void iface_set_mixer_name(const char *name)
{
  assert(name != nullptr);

  if (info_win_set_mixer_name(&info_win, name))
  {
    iface_refresh_screen();
  }
}

/* Set the status message in the info window. */
void iface_set_status(const char *msg)
{
  assert(msg != nullptr);

  if (iface_initialized)
  {
    info_win_set_status(&info_win, msg);
    iface_refresh_screen();
  }
}

/* Set the number of files in song queue in the info window */
void iface_set_files_in_queue(const int num)
{
  assert(num >= 0);

  if (iface_initialized)
  {
    info_win_set_files_in_queue(&info_win, num);
    iface_refresh_screen();
  }
}

void iface_show_num_files(const int num)
{
  char str[20];

  snprintf(str, sizeof(str), "Files: %d", num);
  iface_set_status(str);
}

/* Change the content of the directory menu to these files, directories, and
 * playlists. */
void iface_set_dir_content(const enum iface_menu iface_menu,
                           const struct plist *files,
                           const std::vector<std::string> &dirs,
                           const std::vector<std::string> &playlists)
{
  main_win_set_dir_content(&main_win, iface_menu, files, dirs, playlists);
  info_win_set_files_time(&info_win,
                          main_win_get_files_time(&main_win, iface_menu),
                          main_win_is_time_for_all(&main_win, iface_menu));

  iface_show_num_files(static_cast<int>(plist_count(files) + dirs.size() +
                                        playlists.size()));

  iface_refresh_screen();
}

/* Refreshes all menu structs with updated theme attributes. */
void iface_update_attrs()
{
  size_t ix;

  info_win.mixer_bar.fill_color = get_color(CLR_MIXER_BAR_FILL);
  info_win.mixer_bar.empty_color = get_color(CLR_MIXER_BAR_EMPTY);
  info_win.time_bar.fill_color = get_color(CLR_TIME_BAR_FILL);
  info_win.time_bar.empty_color = get_color(CLR_TIME_BAR_EMPTY);

  for (ix = 0; ix < std::size(main_win.menus); ix += 1)
  {
    struct side_menu *m = &main_win.menus[ix];
    struct menu *menu = m->menu.list.main.get();

    if (m->type == MENU_DIR || m->type == MENU_PLAYLIST)
    {
      menu_set_info_attr_normal(menu, get_color(CLR_MENU_ITEM_INFO));
      menu_set_info_attr_sel(menu, get_color(CLR_MENU_ITEM_INFO_SELECTED));
      menu_set_info_attr_marked(menu, get_color(CLR_MENU_ITEM_INFO_MARKED));
      menu_set_info_attr_sel_marked(
          menu, get_color(CLR_MENU_ITEM_INFO_MARKED_SELECTED));

      for (auto& mi_ptr : menu->items)
      {
        struct menu_item *mi = mi_ptr.get();
        if (mi->type == F_DIR)
        {
          menu_item_set_attr_normal(mi, get_color(CLR_MENU_ITEM_DIR));
          menu_item_set_attr_sel(mi, get_color(CLR_MENU_ITEM_DIR_SELECTED));
        }
        else if (mi->type == F_PLAYLIST)
        {
          menu_item_set_attr_normal(mi, get_color(CLR_MENU_ITEM_PLAYLIST));
          menu_item_set_attr_sel(mi,
                                 get_color(CLR_MENU_ITEM_PLAYLIST_SELECTED));
        }
        else
        {
          menu_item_set_attr_normal(mi, get_color(CLR_MENU_ITEM_FILE));
          menu_item_set_attr_sel(mi, get_color(CLR_MENU_ITEM_FILE_SELECTED));
        }
      }
    }
    else
    {
      menu_set_info_attr_normal(menu, get_color(CLR_MENU_ITEM_FILE));
      menu_set_info_attr_sel(menu, get_color(CLR_MENU_ITEM_FILE_SELECTED));

      for (auto& mi_ptr : menu->items)
      {
        struct menu_item *mi = mi_ptr.get();
        menu_item_set_attr_normal(mi, get_color(CLR_MENU_ITEM_FILE));
        menu_item_set_attr_sel(mi, get_color(CLR_MENU_ITEM_FILE_SELECTED));
      }
    }
  }
}

void iface_update_theme_selection(const char *file)
{
  /* menus[2] is theme menu. */
  assert(main_win.menus[2].menu.list.main->selected_idx >= 0);

  menu_setcurritem_file(main_win.menus[2].menu.list.main.get(), file);
}

/* Like iface_set_dir_content(), but before replacing the menu content, save
 * the menu state (selected file, view position) and restore it after making
 * a new menu. */
void iface_update_dir_content(const enum iface_menu iface_menu,
                              const struct plist *files,
                              const std::vector<std::string> &dirs,
                              const std::vector<std::string> &playlists)
{
  main_win_update_dir_content(&main_win, iface_menu, files, dirs, playlists);
  info_win_set_files_time(&info_win, main_win_get_curr_files_time(&main_win),
                          main_win_is_curr_time_for_all(&main_win));

  iface_refresh_screen();
}

/* Update item title and time in the menu. */
void iface_update_item(const enum iface_menu menu, const struct plist *plist,
                       const int n)
{
  assert(plist != nullptr);

  main_win_update_item(&main_win, menu, plist, n);
  info_win_set_files_time(&info_win, main_win_get_curr_files_time(&main_win),
                          main_win_is_curr_time_for_all(&main_win));
  iface_refresh_screen();
}

/* Change the current item in the directory menu to this item. */
void iface_set_curr_item_title(const char *title)
{
  assert(title != nullptr);

  main_win_set_curr_item_title(&main_win, title);
  iface_refresh_screen();
}

/* Set the title for the directory menu. */
void iface_set_title(const enum iface_menu menu, const char *title)
{
  assert(title != nullptr);

  if (options_get_bool("FileNamesIconv"))
  {
    std::string conv_title = files_iconv_str(title);

    main_win_set_title(&main_win,
                       menu == IFACE_MENU_DIR ? MENU_DIR : MENU_PLAYLIST,
                       conv_title.c_str());
  }
  else
  {
    main_win_set_title(
        &main_win, menu == IFACE_MENU_DIR ? MENU_DIR : MENU_PLAYLIST, title);
  }
  iface_refresh_screen();
}

/* Get the char code from the user with meta flag set if necessary. */
void iface_get_key(struct iface_key *k)
{
  wint_t ch;

  ch = wgetch(main_win.win);
  if (ch == static_cast<wint_t>ERR)
  {
    interface_fatal("wgetch() failed!");
  }

  /* Handle keypad ENTER as newline. */
  if (ch == KEY_ENTER)
  {
    ch = '\n';
  }

  if (ch < 32 && ch != '\n' && ch != '\t' && ch != KEY_ESCAPE)
  {
    /* Unprintable, generally control sequences */
    k->type = IFACE_KEY_FUNCTION;
    k->key.func = ch;
  }
  else if (ch == 0x7f)
  {
    /* Workaround for backspace on many terminals */
    k->type = IFACE_KEY_FUNCTION;
    k->key.func = KEY_BACKSPACE;
  }
  else if (ch < 255)
  {
    /* Regular char */
    int meta;

#ifdef HAVE_NCURSESW
    ungetch(ch);
    if (wget_wch(main_win.win, &ch) == ERR)
    {
      interface_fatal("wget_wch() failed!");
    }
#endif

    /* Recognize meta sequences */
    if (ch == KEY_ESCAPE)
    {
      meta = wgetch(main_win.win);
      if (meta != ERR)
      {
        ch = meta | META_KEY_FLAG;
      }
      k->type = IFACE_KEY_FUNCTION;
      k->key.func = ch;
    }
    else
    {
      k->type = IFACE_KEY_CHAR;
      k->key.ucs = ch;
    }
  }
  else
  {
    k->type = IFACE_KEY_FUNCTION;
    k->key.func = ch;
  }
}

/* Return a non zero value if the key is not a real key - KEY_RESIZE. */
int iface_key_is_resize(const struct iface_key *k)
{
  return k->type == IFACE_KEY_FUNCTION && k->key.func == KEY_RESIZE;
}

/* Handle a key command for the menu. */
void iface_menu_key(const enum key_cmd cmd)
{
  main_win_menu_cmd(&main_win, cmd);
  iface_refresh_screen();
}

/* Get the type of the currently selected item. */
enum file_type iface_curritem_get_type()
{
  return main_win_curritem_get_type(&main_win);
}

/* Return a non zero value if a directory menu is currently selected. */
int iface_in_dir_menu() { return main_win_in_dir_menu(&main_win); }

/* Return a non zero value if the playlist menu is currently selected. */
int iface_in_plist_menu() { return main_win_in_plist_menu(&main_win); }

/* Return a non zero value if the theme menu is currently selected. */
int iface_in_theme_menu() { return main_win_in_theme_menu(&main_win); }

/* Return the currently selected file or an empty string if the menu is
 * empty. */
std::string iface_get_curr_file() { return main_win_get_curr_file(&main_win); }

/* Set the current time of playing. */
void iface_set_curr_time(const int time)
{
  info_win_set_curr_time(&info_win, time);
  iface_refresh_screen();
}

/* Set the total time for the currently played file. */
void iface_set_total_time(const int time)
{
  info_win_set_total_time(&info_win, time);
  info_win_set_block(&info_win, -1, -1);
  iface_refresh_screen();
}

/* Set the start and end marks for the currently played file. */
void iface_set_block(const int block_start, const int block_end)
{
  info_win_set_block(&info_win, block_start, block_end);
  iface_refresh_screen();
}

/* Set the state (STATE_(PLAY|STOP|PAUSE)). */
void iface_set_state(const int state)
{
  info_win_set_state(&info_win, state);
  iface_refresh_screen();
}

/* Set the bitrate (in kbps). 0 or -1 means no bitrate information. */
void iface_set_bitrate(const int bitrate)
{
  assert(bitrate >= -1);

  info_win_set_bitrate(&info_win, bitrate);
  iface_refresh_screen();
}

/* Set the rate (in kHz). 0 or -1 means no rate information. */
void iface_set_rate(const int rate)
{
  assert(rate >= -1);

  info_win_set_rate(&info_win, rate);
  iface_refresh_screen();
}

/* Set the number of channels. */
void iface_set_channels(const int channels)
{
  assert(channels == 1 || channels == 2);

  info_win_set_channels(&info_win, channels);
  iface_refresh_screen();
}

/* Set the currently played file. If file is nullptr, nothing is played. */
void iface_set_played_file(const char *file)
{
  main_win_set_played_file(&main_win, file);

  if (!file)
  {
    info_win_set_played_title(&info_win, nullptr);
    info_win_set_bitrate(&info_win, -1);
    info_win_set_rate(&info_win, -1);
    info_win_set_curr_time(&info_win, -1);
    info_win_set_total_time(&info_win, -1);
    info_win_set_block(&info_win, -1, -1);
  }

  iface_refresh_screen();
}

/* Set the title for the currently played file. */
void iface_set_played_file_title(const char *title)
{
  assert(title != nullptr);

  info_win_set_played_title(&info_win, title);
  iface_refresh_screen();
}

/* Update timeouts, refresh the screen if needed. This should be called at
 * least once a second. */
void iface_tick()
{
  info_win_tick(&info_win);
  iface_refresh_screen();
}

void iface_set_mixer_value(const int value)
{
  assert(value >= 0);

  if (info_win_set_mixer_value(&info_win, value))
  {
    iface_refresh_screen();
  }
}

/* Switch to the playlist menu. */
void iface_switch_to_plist()
{
  main_win_switch_to(&main_win, MENU_PLAYLIST);
  info_win_set_files_time(&info_win, main_win_get_curr_files_time(&main_win),
                          main_win_is_curr_time_for_all(&main_win));

  iface_refresh_screen();
}

/* Switch to the directory menu. */
void iface_switch_to_dir()
{
  main_win_switch_to(&main_win, MENU_DIR);
  info_win_set_files_time(&info_win, main_win_get_curr_files_time(&main_win),
                          main_win_is_curr_time_for_all(&main_win));

  iface_refresh_screen();
}

/* Add the item from the playlist to the playlist menu. */
void iface_add_to_plist(const struct plist *plist, const int num)
{
  assert(plist != nullptr);

  main_win_add_to_plist(&main_win, plist, num);
  info_win_set_files_time(&info_win, main_win_get_curr_files_time(&main_win),
                          main_win_is_curr_time_for_all(&main_win));

  iface_show_num_files(plist_count(plist));

  iface_refresh_screen();
}

/* Display an error message. */
void iface_error(const char *msg)
{
  if (iface_initialized)
  {
    info_win_msg(&info_win, msg, ERROR_MSG, nullptr, nullptr, nullptr);
    iface_refresh_screen();
  }
  else
  {
    fprintf(stderr, "ERROR: %s", msg);
  }
}

/* Handle screen resizing. */
void iface_resize()
{
  endwin();
  refresh();
  check_term_size(&main_win, &info_win);
  main_win_resize(&main_win);
  info_win_resize(&info_win);
  iface_refresh_screen();
}

void iface_refresh()
{
  wclear(main_win.win);
  wclear(info_win.win);

  main_win_draw(&main_win);
  info_win_draw(&info_win);

  iface_refresh_screen();
}

void iface_update_show_time()
{
  main_win_update_show_time(&main_win);
  iface_refresh_screen();
}

void iface_update_show_format()
{
  main_win_update_show_format(&main_win);
  iface_refresh_screen();
}

void iface_clear_plist()
{
  main_win_clear_plist(&main_win);
  iface_refresh_screen();
}

void iface_del_plist_item(const char *file)
{
  assert(file != nullptr);

  main_win_del_plist_item(&main_win, file);
  info_win_set_files_time(&info_win, main_win_get_curr_files_time(&main_win),
                          main_win_is_curr_time_for_all(&main_win));
  iface_refresh_screen();
}

void iface_make_entry(const enum entry_type type)
{
  info_win_make_entry(&info_win, type);
  iface_refresh_screen();
}

enum entry_type iface_get_entry_type()
{
  return info_win_get_entry_type(&info_win);
}

int iface_in_entry() { return info_win_in_entry(&info_win); }

void iface_entry_handle_key(const struct iface_key *k)
{
  info_win_entry_handle_key(&info_win, &main_win, k);
  iface_refresh_screen();
}

void iface_entry_set_text(const char *text)
{
  assert(text != nullptr);

  info_win_entry_set_text(&info_win, text);
  iface_refresh_screen();
}

/* Get text from the entry. */
std::string iface_entry_get_text() { return info_win_entry_get_text(&info_win); }

void iface_entry_history_add() { info_win_entry_history_add(&info_win); }

void iface_entry_disable()
{
  if (iface_get_entry_type() == ENTRY_SEARCH)
  {
    main_win_clear_filter_menu(&main_win);
  }
  info_win_entry_disable(&info_win);
  iface_refresh_screen();
}

void iface_entry_set_file(const char *file)
{
  assert(file != nullptr);

  info_win_entry_set_file(&info_win, file);
}

std::string iface_entry_get_file() { return info_win_entry_get_file(&info_win); }

void iface_message(const char *msg)
{
  assert(msg != nullptr);

  info_win_msg(&info_win, msg, NORMAL_MSG, nullptr, nullptr, nullptr);
  iface_refresh_screen();
}

void iface_disable_message()
{
  info_win_disable_msg(&info_win);
  iface_refresh_screen();
}

void iface_user_query(const char *msg, const char *prompt,
                      t_user_reply_callback *callback, void *data)
{
  assert(prompt != nullptr);

  info_win_msg(&info_win, msg, QUERY_MSG, prompt, callback, data);
  iface_refresh_screen();
}

void iface_user_reply(const char *reply)
{
  info_win_disable_msg(&info_win);
  iface_win_user_reply(&info_win, reply);
}

void iface_user_history_add(const char *text)
{
  info_win_user_history_add(&info_win, text);
}

void iface_plist_set_total_time(const int time, const int for_all_files)
{
  if (iface_in_plist_menu())
  {
    info_win_set_files_time(&info_win, time, for_all_files);
  }
  main_win_set_plist_time(&main_win, time, for_all_files);
  iface_refresh_screen();
}

void iface_select_file(const char *file)
{
  assert(file != nullptr);

  main_win_select_file(&main_win, file);
  iface_refresh_screen();
}

int iface_in_help() { return main_win_in_help(&main_win); }

void iface_switch_to_help()
{
  main_win_switch_to_help(&main_win);
  iface_refresh_screen();
}

void iface_handle_help_key(const struct iface_key *k)
{
  main_win_handle_help_key(&main_win, k);
  iface_refresh_screen();
}

void iface_toggle_layout()
{
  static int curr_layout = 1;
  char layout_option[32];
  std::vector<std::string> *layout_fmt;

  if (++curr_layout > 3)
  {
    curr_layout = 1;
  }

  snprintf(layout_option, sizeof(layout_option), "Layout%d", curr_layout);
  layout_fmt = &options_get_list(layout_option);
  if (layout_fmt->empty())
  {
    curr_layout = 1;
    layout_fmt = &options_get_list("Layout1");
  }

  main_win_use_layout(&main_win, *layout_fmt);
  iface_refresh_screen();
}

void iface_toggle_percent()
{
  info_win.time_bar.show_pct = !info_win.time_bar.show_pct;
  bar_update_title(&info_win.time_bar);
  info_win_draw_block(&info_win);
  iface_refresh_screen();
}

void iface_swap_plist_items(const char *file1, const char *file2)
{
  main_win_swap_plist_items(&main_win, file1, file2);
  iface_refresh_screen();
}

/* Make sure that this file in this menu is visible. */
void iface_make_visible(const enum iface_menu menu, const char *file)
{
  assert(file != nullptr);

  main_win_make_visible(
      &main_win, menu == IFACE_MENU_DIR ? MENU_DIR : MENU_PLAYLIST, file);
  iface_refresh_screen();
}

void iface_switch_to_theme_menu()
{
  main_win_create_themes_menu(&main_win);
  main_win_switch_to(&main_win, MENU_THEMES);
  iface_refresh_screen();
}

/* Add a file to the current menu. */
void iface_add_file(const char *file, const char *title,
                    const enum file_type type)
{
  assert(file != nullptr);
  assert(file != nullptr);

  main_win_add_file(&main_win, file, title, type);
  iface_refresh_screen();
}

/* Temporary exit the interface (ncurses mode). */
void iface_temporary_exit() { endwin(); }

/* Restore the interface after iface_temporary_exit(). */
void iface_restore()
{
  iface_refresh();
  if (!options_get_bool("UseCursorSelection"))
  {
    curs_set(0);
  }
}

static void update_queue_position(struct plist *playlist,
                                  struct plist *dir_list, const char *file,
                                  const int pos)
{
  int i;

  assert(file != nullptr);
  assert(pos >= 0);

  if (playlist && (i = plist_find_fname(playlist, file)) != -1)
  {
    playlist->items[i].queue_pos = pos;
    main_win_update_item(&main_win, IFACE_MENU_PLIST, playlist, i);
  }

  if (dir_list && (i = plist_find_fname(dir_list, file)) != -1)
  {
    dir_list->items[i].queue_pos = pos;
    main_win_update_item(&main_win, IFACE_MENU_DIR, dir_list, i);
  }
}

/* Update queue positions in the playlist and directory menus. Only those items
 * which are in the queue (and whose position has therefore changed are
 * updated. One exception is the item which was deleted from the queue --
 * this one can be passed as the deleted_file parameter */
void iface_update_queue_positions(const struct plist *queue,
                                  struct plist *playlist,
                                  struct plist *dir_list,
                                  const char *deleted_file)
{
  int i;
  int pos = 1;

  assert(queue != nullptr);

  for (i = 0; i < static_cast<int>(queue->items.size()); i++)
  {
    if (!plist_deleted(queue, i))
    {
      update_queue_position(playlist, dir_list, queue->items[i].file.c_str(), pos);
      pos++;
    }
  }

  if (deleted_file)
  {
    update_queue_position(playlist, dir_list, deleted_file, 0);
  }

  iface_refresh_screen();
}

/* Clear the queue -- zero the queue positions in playlist and directory
 * menus. */
void iface_clear_queue_positions(const struct plist *queue,
                                 struct plist *playlist, struct plist *dir_list)
{
  int i;

  assert(queue != nullptr);
  assert(playlist != nullptr);
  assert(dir_list != nullptr);

  for (i = 0; i < static_cast<int>(queue->items.size()); i++)
  {
    if (!plist_deleted(queue, i))
    {
      update_queue_position(playlist, dir_list, queue->items[i].file.c_str(), 0);
    }
  }

  iface_refresh_screen();
}

void iface_update_queue_position_last(const struct plist *queue,
                                      struct plist *playlist,
                                      struct plist *dir_list)
{
  int i;
  int pos;

  assert(queue != nullptr);

  i = plist_last(queue);
  pos = plist_get_position(queue, i);
  update_queue_position(playlist, dir_list, queue->items[i].file.c_str(), pos);
  iface_refresh_screen();
}

/* Mark a file as failed in all visible menus.  Called when the audio engine
 * reports a fatal playback error so the user can see at a glance which item
 * failed.  Sets the time field to "ERROR" and applies CLR_ERROR to all colour
 * states (normal, selected, marked, marked+selected) for the duration of the
 * session. */
void iface_mark_file_error(const char *file)
{
  int i;

  assert(file != nullptr);

  for (i = 0; i < 3; i++)
  {
    struct side_menu *m = &main_win.menus[i];
    struct menu_item *mi;

    if (!m->visible)
      continue;
    if (m->type != MENU_DIR && m->type != MENU_PLAYLIST)
      continue;

    if ((mi = menu_find(m->menu.list.main.get(), file)))
    {
      menu_item_set_time(mi, "ERROR");
      menu_item_set_attr_normal(mi, get_color(CLR_ERROR));
      menu_item_set_attr_sel(mi, get_color(CLR_ERROR) | A_REVERSE);
      menu_item_set_attr_marked(mi, get_color(CLR_ERROR));
      menu_item_set_attr_sel_marked(mi, get_color(CLR_ERROR) | A_REVERSE);
    }

    if (m->menu.list.copy && (mi = menu_find(m->menu.list.copy.get(), file)))
    {
      menu_item_set_time(mi, "ERROR");
      menu_item_set_attr_normal(mi, get_color(CLR_ERROR));
      menu_item_set_attr_sel(mi, get_color(CLR_ERROR) | A_REVERSE);
      menu_item_set_attr_marked(mi, get_color(CLR_ERROR));
      menu_item_set_attr_sel_marked(mi, get_color(CLR_ERROR) | A_REVERSE);
    }
  }

  iface_refresh_screen();
}

// EOF
