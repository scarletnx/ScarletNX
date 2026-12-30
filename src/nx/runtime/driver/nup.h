/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* NUP packages (github.com/a55uka/nup, SPEC.md, version 1): a superblock, a hashed table of contents and one blob per
   file, raw or one zstd frame, already decrypted. Read with plain reads in pieces of a megabyte, never mapped, so that
   a file larger than the address space left (an iPhone's) is extracted as any other. The program is the newest update,
   laid over the base when the package has one; add-ons are left out */
#ifndef SNX_NUP_H
#define SNX_NUP_H

#include "common/utilities/common.h"

typedef struct {
    SnxU64 title, version; /* the game's title ID, and its program's content version */
    unsigned char *nacp, *icon; /* control.nacp and the icon's JPEG, owned; NULL when the package has none */
    size_t nacp_size, icon_size;
    char display[0x20]; /* the package's own display version, "" without one */
} SnxNupInfo;

/* 1 when the file at path starts as a NUP package does */
int snx_is_nup(const char* path);
/* What the package at path is, into info: its table of contents checked. 0, else nonzero, said why, info empty */
int snx_nup_info(const char* path, SnxNupInfo* info);
void snx_nup_info_free(SnxNupInfo* info);
/* The package's program into out/exefs, out/romfs (not with exefs_only), out/control.nacp and out/icon.jpg, each file
   checked against its SHA-256 and the progress said. out is there already. 0, else nonzero, said why */
int snx_nup_extract(const char* path, const char* out, int exefs_only);

#endif
