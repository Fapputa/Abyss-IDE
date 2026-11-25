/* winclip: the Windows clipboard (CF_UNICODETEXT), as UTF-8 for the editor.
 * Plain C types only: winclip.c pulls in <windows.h>, which must never meet
 * the ncurses headers. On other systems both calls do nothing. */
#ifndef WINCLIP_H
#define WINCLIP_H

#include <stdbool.h>
#include <stddef.h>

/* puts n bytes of UTF-8 on the clipboard (\n becomes \r\n). false: failed */
bool  winclip_put(const char *utf8, size_t n);

/* the clipboard text as UTF-8, malloc'd, \r\n turned into \n;
 * NULL when there is no text (or on failure) */
char *winclip_get(size_t *len);

#endif
