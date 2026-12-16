/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef SV_FASTDOWNLOAD_H
#define SV_FASTDOWNLOAD_H

#include <stddef.h>
#include <stdint.h>

/* The game authorizes a file before calling this helper. A ticket is scoped to
 * that file and client IP; expiry is checked when an HTTP request starts. */
#define SV_DOWNLOAD_TICKET_SECONDS 900

/* A file a client may download: a .ff or .iwd in the running mod's folder
 * (mod_directory, fs_game such as mods/opencj) or in the current map's usermaps
 * folder. Returns 0 for anything else, including other maps' files. */
int SV_DownloadPathAllowed(const char *path, const char *current_map, const char *mod_directory);

int SV_SignedDownloadURL(const char *base_url, const char *secret, const char *path,
                         const char *client_ip, uint64_t now_seconds,
                         char *output, size_t output_size);

#endif
