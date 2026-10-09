// src/ui/curses/interface_elements.h
// SPDX-License-Identifier: GPL-3.0-or-later
//
// mocf - Music on Console Framebuffer
//
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.

#ifndef INTERFACE_ELEMENTS_H
#define INTERFACE_ELEMENTS_H

#if defined HAVE_NCURSESW_CURSES_H
#include <ncursesw/curses.h>
#elif defined HAVE_NCURSESW_H
#include <ncursesw.h>
#elif defined HAVE_NCURSES_CURSES_H
#include <ncurses/curses.h>
#elif defined HAVE_NCURSES_H
#include <ncurses.h>
#elif defined HAVE_CURSES_H
#include <curses.h>
#endif

#include <wctype.h>
#include <wchar.h>

#include <string>
#include <vector>

#include "library/files.h"
#include "ui/input/keys.h"


  /* Interface's menus */
  enum iface_menu
  {
    IFACE_MENU_PLIST,
    IFACE_MENU_DIR
  };

  typedef void t_user_reply_callback(const char *reply, void *data);

  enum entry_type
  {
    ENTRY_SEARCH,
    ENTRY_PLIST_SAVE,
    ENTRY_GO_DIR,
    ENTRY_PLIST_OVERWRITE,
    ENTRY_USER_QUERY
  };

  enum iface_key_type
  {
    IFACE_KEY_CHAR,    /* Regular char */
    IFACE_KEY_FUNCTION /* Function key (arrow, F12, etc.) */
  };

  struct iface_key
  {
    /* Type of the key */
    iface_key_type type;

    union
    {
      wchar_t ucs; /* IFACE_KEY_CHAR */
      int func;    /* IFACE_KEY_FUNCTION */
    } key;
  };

  /* ---------------------------------------------------------------------------
   * MainWindow — encapsulates the top ncurses window (file/playlist menus,
   * help screen, etc.).  The singleton instance is created by windows_init()
   * and destroyed by windows_end().  UserInterface holds a non-owning pointer
   * obtained via get_main_window().
   * --------------------------------------------------------------------------- */
  class MainWindow
  {
  public:
    /* Construction and teardown are handled by windows_init / windows_end. */
    MainWindow() = default;
    ~MainWindow() = default;

    /* Prevent copying; the object manages ncurses WINDOW resources. */
    MainWindow(const MainWindow &) = delete;
    MainWindow &operator=(const MainWindow &) = delete;
  };

  /* ---------------------------------------------------------------------------
   * InfoWindow — encapsulates the bottom ncurses info bar (status, time,
   * mixer, entry, messages, etc.).
   * --------------------------------------------------------------------------- */
  class InfoWindow
  {
  public:
    InfoWindow() = default;
    ~InfoWindow() = default;

    InfoWindow(const InfoWindow &) = delete;
    InfoWindow &operator=(const InfoWindow &) = delete;
  };

  /* Lifecycle: windows_init() constructs both windows; windows_end() tears them
   * down.  windows_reset() is a lower-level endwin() wrapper. */
  void windows_init();
  void windows_reset();
  void windows_end();

  /* Accessors used by UserInterface to hold non-owning pointers to the window
   * objects.  Valid only between windows_init() and windows_end(). */
  MainWindow *get_main_window();
  InfoWindow *get_info_window();

  void iface_set_option_state(const char *name, const bool value);
  void iface_set_mixer_name(const char *name);
  void iface_set_status(const char *msg);
  void iface_show_num_files(const int num);
  void iface_set_dir_content(const enum iface_menu iface_menu,
                             const struct plist *files,
                             const std::vector<std::string> &dirs,
                             const std::vector<std::string> &playlists);
  void iface_update_dir_content(const enum iface_menu iface_menu,
                                const struct plist *files,
                                const std::vector<std::string> &dirs,
                                const std::vector<std::string> &playlists);
  void iface_set_curr_item_title(const char *title);
  void iface_get_key(struct iface_key *k);
  int iface_key_is_resize(const struct iface_key *k);
  void iface_menu_key(const enum key_cmd cmd);
  enum file_type iface_curritem_get_type();
  int iface_in_dir_menu();
  int iface_in_plist_menu();
  int iface_in_theme_menu();
  std::string iface_get_curr_file();
  void iface_hold_updates(const bool hold);
  void iface_update_item(const enum iface_menu menu, const struct plist *plist,
                         const int n);
  void iface_set_curr_time(const int time);
  void iface_set_total_time(const int time);
  void iface_set_block(const int start_time, const int end_time);
  void iface_set_state(const int state);
  void iface_set_bitrate(const int bitrate);
  void iface_set_rate(const int rate);
  void iface_set_channels(const int channels);
  void iface_set_played_file(const char *file);
  void iface_set_played_file_title(const char *title);
  void iface_set_mixer_value(const int value);
  void iface_set_files_in_queue(const int num);
  void iface_tick();
  void iface_switch_to_plist();
  void iface_switch_to_dir();
  void iface_add_to_plist(const struct plist *plist, const int num);
  void iface_error(const char *msg);
  void iface_resize();
  void iface_refresh();
  void iface_update_show_time();
  void iface_update_show_format();
  void iface_clear_plist();
  void iface_del_plist_item(const char *file);
  enum entry_type iface_get_entry_type();
  int iface_in_entry();
  void iface_make_entry(const enum entry_type type);
  void iface_entry_handle_key(const struct iface_key *k);
  void iface_entry_set_text(const char *text);
  std::string iface_entry_get_text();
  void iface_entry_history_add();
  void iface_entry_disable();
  void iface_entry_set_file(const char *file);
  std::string iface_entry_get_file();
  void iface_message(const char *msg);
  void iface_disable_message();
  void iface_user_query(const char *msg, const char *prompt,
                        t_user_reply_callback *callback, void *data);
  void iface_user_reply(const char *reply);
  void iface_user_history_add(const char *text);
  void iface_plist_set_total_time(const int time, const int for_all_files);
  void iface_set_title(const enum iface_menu menu, const char *title);
  void iface_select_file(const char *file);
  int iface_in_help();
  void iface_switch_to_help();
  void iface_handle_help_key(const struct iface_key *k);
  void iface_toggle_layout();
  void iface_toggle_percent();
  void iface_swap_plist_items(const char *file1, const char *file2);
  void iface_make_visible(const enum iface_menu menu, const char *file);
  void iface_switch_to_theme_menu();
  void iface_add_file(const char *file, const char *title,
                      const enum file_type type);
  void iface_temporary_exit();
  void iface_restore();
  void iface_update_queue_positions(const struct plist *queue,
                                    struct plist *playlist,
                                    struct plist *dir_list,
                                    const char *deleted_file);
  void iface_clear_queue_positions(const struct plist *queue,
                                   struct plist *playlist,
                                   struct plist *dir_list);
  void iface_update_queue_position_last(const struct plist *queue,
                                        struct plist *playlist,
                                        struct plist *dir_list);
  void iface_update_attrs();
  void iface_update_theme_selection(const char *file);
  void iface_mark_file_error(const char *file);


#endif

// EOF
