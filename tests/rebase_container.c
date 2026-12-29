/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* snx_rebase_container (common.h): the paths kept in an iOS app's data container after an update gave it a new <UUID> */
#include "common/utilities/common.h"
#include "common/utilities/game_ini.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#undef NDEBUG
#include <assert.h>

#define OLD "F47D683E-81CF-4D2F-9446-C18D0B72DA83"
#define NEW "7DED086F-1111-2222-3333-444455556666"

static void holds(const char* path, const char* want) {
    size_t size = 0;
    unsigned char* text = snx_read_file(path, &size);
    assert(text && size == strlen(want) && !memcmp(text, want, size));
    free(text);
}

int main(void) {
    char* temporary = snx_temp_dir(NULL);
    char *apps = snx_path_join(temporary, "Containers/Data/Application"), *home = snx_path_join(apps, NEW),
         *was = snx_path_join(apps, OLD);
    char *dumps = snx_path_join(home, "Documents/dumps"), *game = snx_path_join(home, "Library/recompiled/id"),
         *romfs = snx_path_join(game, "romfs");
    char *dump = snx_path_join(dumps, "a game.nsp"), *dump_was = snx_format("%s/Documents/dumps/a game.nsp", was);
    char *ini = snx_path_join(game, "id.ini"), *folders = snx_path_join(game, "id.folders"),
         *recent = snx_path_join(game, "recent.txt"), *kept = snx_path_join(romfs, "own.txt"),
         *link = snx_path_join(game, "id.source");
    assert(!snx_mkdirs(dumps) && !snx_mkdirs(romfs) && !snx_write_file(dump, "x", 1));
    assert(!snx_record_source(game, "id", dump_was)); /* a record of the build before */
    char* text = snx_format("config=/private%s/Library/a\nstate=%s/Library/b\n", was, was);
    assert(!snx_write_file(folders, text, strlen(text)) && !snx_write_file(recent, was, strlen(was)) &&
           !snx_write_file(kept, was, strlen(was)));
#ifndef _WIN32
    assert(!snx_symlink(dump_was, link));
#endif
    assert(!snx_rebase_container(temporary, "/Users/nobody")); /* no container: nothing touched */
    holds(recent, was);
    assert(snx_rebase_container(temporary, home) >= 3);

    char *file = snx_game_ini(game, "id"), *source = snx_ini_value(file, "source");
    assert(source && !strcmp(source, dump) && snx_is_file(source));
    char* want = snx_format("config=/private%s/Library/a\nstate=%s/Library/b\n", home, home);
    holds(folders, want);
    holds(recent, home);
    holds(kept, was); /* a game's own file */
#ifndef _WIN32
    char* target = snx_link_target(link);
    assert(target && !strcmp(target, dump));
    free(target);
#endif
    assert(!snx_rebase_container(temporary, home)); /* once */
    assert(!snx_remove_tree(temporary));
    free(file), free(source), free(want), free(text), free(ini), free(folders), free(recent), free(kept), free(link);
    free(dump), free(dump_was), free(dumps), free(game), free(romfs), free(home), free(was), free(apps);
    free(temporary);
    puts("rebase_container: ok");
    return 0;
}
