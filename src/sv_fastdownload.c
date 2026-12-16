/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include "sv_fastdownload.h"
#include "tomcrypt/tomcrypt.h"

#include <stdio.h>
#include <string.h>

#define DOWNLOAD_SECRET_CHARACTERS 64
#define DOWNLOAD_PATH_CHARACTERS 128
#define SHA256_BYTES 32
#define DOWNLOAD_SIGNATURE_CHARACTERS 43
#define MOD_DIRECTORY_CHARACTERS 64
// The managed download server publishes the mod folder at this path.
#define MANAGED_MOD_DIRECTORY "mods/opencj"

static int IsDownloadCharacter(unsigned char character)
{
    return (character >= 'a' && character <= 'z') ||
           (character >= 'A' && character <= 'Z') ||
           (character >= '0' && character <= '9') || character == '_';
}

// A mod folder as fs_game names it: "mods/" and a plain folder name.
static int IsModDirectory(const char *mod_directory)
{
    size_t length = strlen(mod_directory);
    if (length <= 5 || length > MOD_DIRECTORY_CHARACTERS || strncmp(mod_directory, "mods/", 5) != 0)
    {
        return 0;
    }
    for (const char *cursor = mod_directory + 5; *cursor; ++cursor)
    {
        if (!IsDownloadCharacter((unsigned char)*cursor))
        {
            return 0;
        }
    }
    return 1;
}

// The file name after "<mod_directory>/", or NULL when path is not in that folder.
static const char *ModFileName(const char *path, const char *mod_directory)
{
    if (mod_directory == NULL || !IsModDirectory(mod_directory))
    {
        return NULL;
    }
    size_t length = strlen(mod_directory);
    if (strncmp(path, mod_directory, length) != 0 || path[length] != '/')
    {
        return NULL;
    }
    return path + length + 1;
}

static int IsDownloadPath(const char *path, const char *mod_directory)
{
    const char *filename;
    const char *mod_filename = ModFileName(path, mod_directory);
    size_t length = strlen(path);
    if (length == 0 || length > DOWNLOAD_PATH_CHARACTERS)
    {
        return 0;
    }
    if (strncmp(path, "usermaps/", 9) == 0)
    {
        const char *map = path + 9;
        const char *separator = strchr(map, '/');
        if (separator == NULL || separator == map)
        {
            return 0;
        }
        for (const char *cursor = map; cursor < separator; ++cursor)
        {
            if (!IsDownloadCharacter((unsigned char)*cursor))
            {
                return 0;
            }
        }
        filename = separator + 1;
    }
    else if (mod_filename != NULL)
    {
        filename = mod_filename;
    }
    else
    {
        return 0;
    }
    if (!IsDownloadCharacter((unsigned char)*filename))
    {
        return 0;
    }
    for (const char *cursor = filename; *cursor; ++cursor)
    {
        if (!IsDownloadCharacter((unsigned char)*cursor) && *cursor != '.' && *cursor != '-')
        {
            return 0;
        }
    }
    const char *extension = strrchr(filename, '.');
    return extension != NULL && (strcmp(extension, ".ff") == 0 || strcmp(extension, ".iwd") == 0);
}

int SV_DownloadPathAllowed(const char *path, const char *current_map, const char *mod_directory)
{
    if (path == NULL || current_map == NULL || !IsDownloadPath(path, mod_directory))
    {
        return 0;
    }
    if (ModFileName(path, mod_directory) != NULL)
    {
        return 1;
    }
    const char *map = path + 9;
    const char *separator = strchr(map, '/');
    size_t map_length = (size_t)(separator - map);
    return strlen(current_map) == map_length && strncmp(map, current_map, map_length) == 0;
}

int SV_SignedDownloadURL(const char *base_url, const char *secret, const char *path,
                         const char *client_ip, uint64_t now_seconds,
                         char *output, size_t output_size)
{
    if (output == NULL || output_size == 0)
    {
        return 0;
    }
    output[0] = '\0';
    if (base_url == NULL || secret == NULL || path == NULL || client_ip == NULL ||
        strncmp(base_url, "http://", 7) != 0 || strlen(secret) != DOWNLOAD_SECRET_CHARACTERS ||
        !IsDownloadPath(path, MANAGED_MOD_DIRECTORY) || now_seconds > UINT64_MAX - SV_DOWNLOAD_TICKET_SECONDS)
    {
        return 0;
    }
    for (const char *cursor = secret; *cursor; ++cursor)
    {
        if (!(*cursor >= '0' && *cursor <= '9') && !(*cursor >= 'a' && *cursor <= 'f'))
        {
            return 0;
        }
    }
    if (*client_ip == '\0' || strlen(client_ip) > 45 || strpbrk(client_ip, "\r\n") != NULL ||
        strpbrk(base_url, "\r\n?#") != NULL)
    {
        return 0;
    }
    uint64_t expiry = now_seconds + SV_DOWNLOAD_TICKET_SECONDS;
    char message[256];
    int length = snprintf(message, sizeof(message), "%llu\n%s\n/%s",
                          (unsigned long long)expiry, client_ip, path);
    if (length < 0 || (size_t)length >= sizeof(message))
    {
        return 0;
    }
    unsigned char digest[SHA256_BYTES];
    unsigned long digest_size = sizeof(digest);
    int hash = find_hash("sha256");
    if (hash < 0 || hmac_memory(hash, (const unsigned char *)secret, strlen(secret),
                               (const unsigned char *)message, length, digest, &digest_size) != CRYPT_OK ||
        digest_size != sizeof(digest))
    {
        return 0;
    }
    unsigned char signature[48];
    unsigned long signature_size = sizeof(signature);
    if (base64_encode(digest, sizeof(digest), signature, &signature_size) != CRYPT_OK)
    {
        return 0;
    }
    for (size_t index = 0; index < DOWNLOAD_SIGNATURE_CHARACTERS; ++index)
    {
        if (signature[index] == '+')
        {
            signature[index] = '-';
        }
        else if (signature[index] == '/')
        {
            signature[index] = '_';
        }
    }
    signature[DOWNLOAD_SIGNATURE_CHARACTERS] = '\0';
    length = snprintf(output, output_size, "%s/%s?e=%llu&s=%s", base_url, path,
                      (unsigned long long)expiry, signature);
    if (length < 0 || (size_t)length >= output_size)
    {
        output[0] = '\0';
        return 0;
    }
    return 1;
}
