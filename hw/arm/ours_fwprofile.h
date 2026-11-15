/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * ours_fwprofile: read firmware-release values from the user's profile file.
 *
 * The profile is a JSON file named by the environment variable OURS_FW_PROFILE (see
 * docs/fwprofile.md for the keys).  Without the variable there is no profile: every
 * lookup reports "absent", and a feature that needs a value stays off.  A malformed
 * profile, or an unreadable file, is a fatal error that names the file.
 */
#ifndef OURS_FWPROFILE_H
#define OURS_FWPROFILE_H

#include "qemu/osdep.h"

/* True when OURS_FW_PROFILE is set (and the file parsed). */
bool ours_fwprofile_loaded(void);

/* One integer value; false when the key is absent or holds no integer.  An array of more than one
 * integer is a fatal error naming the key. */
bool ours_fwprofile_u64(const char *key, uint64_t *out);

/* An array of integers (a single integer counts as an array of one); returns how many
 * were stored in out[], 0 when the key is absent.  More than max values is a fatal error naming the key. */
size_t ours_fwprofile_u64_list(const char *key, uint64_t *out, size_t max);

/* A key holding (first, second) integer pairs, flattened [a0, b0, a1, b1, ...]: returns how many pairs
 * were stored in out (at most max_pairs), 0 when the key is absent or no profile is set.  An odd number of
 * integers, or more than max_pairs pairs, is a fatal error naming the key. */
int ours_fwprofile_u64_pairs(const char *key, uint64_t out[][2], size_t max_pairs);

/* Like ours_fwprofile_u64, but a missing key is a fatal error naming the feature and the key
 * (the caller has already decided the feature is switched on). */
uint64_t ours_fwprofile_require_u64(const char *feature, const char *key);

#endif
