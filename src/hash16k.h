/*
 * Copyright 2007-2026 The SABnzbd-Team (sabnzbd.org)
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301, USA.
 */

#ifndef SABCTOOLS_HASH16K_H
#define SABCTOOLS_HASH16K_H

#include <cstddef>

#define HASH16K_SIZE 16384

// Incremental MD5 of the first 16 KiB of a file, using ParPar's MD5
struct Hash16k {
    alignas(8) unsigned char state[88];
};

void hash16k_reset(Hash16k* hash);
void hash16k_update(Hash16k* hash, const void* data, size_t length);
void hash16k_end(Hash16k* hash, unsigned char digest[16]);

#endif // SABCTOOLS_HASH16K_H
