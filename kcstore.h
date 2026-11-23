/* kcstore: the shortcut settings, kept inside the abyss executable itself
 * (no config file beside it). Plain C types only: kcstore.c pulls in
 * <windows.h> on Windows, which must never meet the ncurses headers. */
#ifndef KCSTORE_H
#define KCSTORE_H

#include <stdbool.h>
#include <stddef.h>

#define KCSTORE_SLOTS 64

/* once, at startup: remembers the executable's path (and on Windows
 * removes the copy a previous save left behind) */
void kcstore_init(void);

/* the pairs saved in this executable: {logical key, physical key}.
 * Returns how many (0: none saved, or the block is damaged). */
int  kcstore_load(int pairs[][2], int max);

/* rewrites the executable with these pairs. false: err says why. */
bool kcstore_save(const int pairs[][2], int n, char *err, size_t esz);

/* the executable the settings live in ("" if unknown) */
const char *kcstore_path(void);

#endif
