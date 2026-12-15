/*
 * Mountoid — SPDX-License-Identifier: GPL-3.0-or-later
 *
 * unorm.h — Unicode canonical equivalence for file names.
 *
 * Android stores names precomposed (NFC: "é" = U+00E9), macOS hands file
 * systems decomposed names (NFD: "e" + U+0301) as typed or copied by
 * Finder. Without this, Finder cannot find "relevés.pdf" on the phone
 * (ENOENT, then error -43 when copying the folder).
 */
#ifndef MOUNTOID_UNORM_H
#define MOUNTOID_UNORM_H

#include <stddef.h>
#include <stdint.h>

/* 1 if a and b are canonically equivalent (same text, any normal form). */
int un_equal(const char *a, size_t alen, const char *b, size_t blen);

/* FNV-1a style hash of the canonical decomposition: equivalent names
 * get the same hash. Feed h from a previous call or a seed. */
uint64_t un_hash(uint64_t h, const char *s, size_t len);

/* NFC copy of s (malloc'd): what is sent to the phone. Invalid UTF-8
 * bytes are kept as they are. */
char *un_nfc(const char *s);

#endif
