/* winclip: the Windows clipboard, see winclip.h */
#include "winclip.h"

#ifdef _WIN32
#  define WIN32_LEAN_AND_MEAN
#  include <windows.h>
#  include <stdlib.h>
#  include <string.h>

/* the clipboard may be held a moment by another program: a few tries */
static bool clip_open(void) {
    for (int i = 0; i < 10; i++) {
        if (OpenClipboard(NULL)) return true;
        Sleep(10);
    }
    return false;
}

bool winclip_put(const char *utf8, size_t n) {
    if (!utf8 || n == 0 || n > 0x7fffffff) return false;
    /* \n → \r\n (a \n already after \r stays as is) */
    size_t extra = 0;
    for (size_t i = 0; i < n; i++)
        if (utf8[i] == '\n' && (i == 0 || utf8[i - 1] != '\r')) extra++;
    char *crlf = malloc(n + extra);
    if (!crlf) return false;
    size_t m = 0;
    for (size_t i = 0; i < n; i++) {
        if (utf8[i] == '\n' && (i == 0 || utf8[i - 1] != '\r')) crlf[m++] = '\r';
        crlf[m++] = utf8[i];
    }
    int wn = MultiByteToWideChar(CP_UTF8, 0, crlf, (int)m, NULL, 0);
    if (wn <= 0) { free(crlf); return false; }
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, ((size_t)wn + 1) * sizeof(WCHAR));
    if (!h) { free(crlf); return false; }
    WCHAR *w = GlobalLock(h);
    if (!w) { GlobalFree(h); free(crlf); return false; }
    MultiByteToWideChar(CP_UTF8, 0, crlf, (int)m, w, wn);
    w[wn] = 0;
    GlobalUnlock(h);
    free(crlf);

    if (!clip_open()) { GlobalFree(h); return false; }
    EmptyClipboard();
    bool ok = SetClipboardData(CF_UNICODETEXT, h) != NULL;
    CloseClipboard();
    if (!ok) GlobalFree(h);                 /* owned by the system only on success */
    return ok;
}

char *winclip_get(size_t *len) {
    if (!IsClipboardFormatAvailable(CF_UNICODETEXT) || !clip_open()) return NULL;
    char *out = NULL;
    HANDLE h = GetClipboardData(CF_UNICODETEXT);
    const WCHAR *w = h ? GlobalLock(h) : NULL;
    if (w) {
        int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
        if (n > 1 && (out = malloc((size_t)n))) {
            WideCharToMultiByte(CP_UTF8, 0, w, -1, out, n, NULL, NULL);
            size_t m = 0;                   /* \r\n → \n, the length without the NUL */
            for (int i = 0; i < n - 1; i++)
                if (!(out[i] == '\r' && out[i + 1] == '\n')) out[m++] = out[i];
            out[m] = '\0';
            if (m) *len = m; else { free(out); out = NULL; }
        }
        GlobalUnlock(h);
    }
    CloseClipboard();
    return out;
}

#else

bool  winclip_put(const char *utf8, size_t n) { (void)utf8; (void)n; return false; }
char *winclip_get(size_t *len)                { (void)len; return NULL; }

#endif
