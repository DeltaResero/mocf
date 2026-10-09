// src/audio/ape_tags.h
// SPDX-License-Identifier: GPL-3.0-or-later
//
// mocf - Music on Console Framebuffer
//
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.

#ifndef APE_TAGS_H
#define APE_TAGS_H

struct file_tags;

/* Read the APEv2 tag at the end of a file into info.  What it lacks is taken
 * from an ID3v1 tag, if there is one. */
void read_ape_tags(const char *file_name, struct file_tags *info);

#endif

// EOF
