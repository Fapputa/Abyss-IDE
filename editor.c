#include "abyss.h"
#include "utf8.h"
#include "memscan.h"
#include "disview.h"

void ft_init_color_pairs(void);
#include <string.h>
#include <locale.h>
#include <time.h>
#include <dirent.h>
#include <strings.h>
#ifdef _WIN32
int win_console_size(int *rows, int *cols);
#ifdef _WIN32
void win_init_utf8(void);
#endif
#  define IDLE_TMO 250
#else
#  define IDLE_TMO (-1)
#endif

Editor E;
char E_notify[256] = "";

/* copies src into dst (size n), truncated and always NUL-terminated
 * (snprintf "%s" would do the same but warns -Wformat-truncation) */
static void str_copy(char *dst, size_t n, const char *src) {
    if (!n) return;
    size_t l = strlen(src);
    if (l >= n) l = n - 1;
    memmove(dst, src, l);
    dst[l] = '\0';
}

/* ^B builds and runs; ^B pressed twice within BUILD_DOUBLE_TAP_MS opens the
 * build-options menu instead (F5 too). The first ^B only arms
 * `build_tap_pending`; the main loop then waits that long for the second
 * one, and falls back to a plain build & run on timeout or any other key. */
#define BUILD_DOUBLE_TAP_MS 350
static bool build_tap_pending = false;

/* The cell being edited held newlines: the dialog shows them as \n (and
 * backslashes as \\), and they are turned back on confirm. */
static bool edit_escaped = false;

/* the memory editor asked for a value: which one, and the dialog title */
static int  mem_dialog_kind = 0;
static char mem_dialog_title[200];

/* true only while the active pane shows the F8 memory editor: the live
 * refresh runs there and nowhere else */
static bool mem_visible(void) {
    return E.npanes > 0 && E.panes[E.active]->mem_mode;
}

static void handle_key_normal(int key);
static void handle_key_dialog(int key);
static void handle_key_build_menu(int key);
static void build_menu_open(void);
static void build_and_run(void);
static void full_redraw(bool force);
#ifdef BUTTON5_PRESSED
#  define MOUSE_WHEEL_DOWN BUTTON5_PRESSED
#else
#  define MOUSE_WHEEL_DOWN 0
#endif
static bool finfo_focus = false;    /* F3 panel: Up / Down scroll it (also set by a click) */

/* Deferred Smart Highlight rescan: on buffers larger than HL_DEFER_BYTES the
 * scan is postponed until the keyboard goes idle instead of running on every
 * keystroke. `pending` arms a short input timeout in the main loop; `forced`
 * lets the idle path run the scan through full_redraw. */
static bool hl_scan_pending = false;
static bool hl_scan_forced  = false;

/* Braille spinner shown in the top-right corner of the title bar while a
 * long-running scan (Smart Highlight) is in progress. Called from inside the
 * scan loop, so it draws and refreshes the title window directly; the next
 * full_redraw repaints the title bar and erases it. Throttled to ~80 ms. */
static void hl_spinner_tick(size_t done, size_t total) {
    (void)done; (void)total;
    static const char *frames[] = {"⠋","⠙","⠹","⠸","⠼","⠴","⠦","⠧","⠇","⠏"};
    static int fi = 0;
    static struct timespec last;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    long ms = (now.tv_sec - last.tv_sec) * 1000 + (now.tv_nsec - last.tv_nsec) / 1000000;
    if (last.tv_sec != 0 && ms < 80) return;
    last = now;

    if (!E.title_win) return;
    int w = getmaxx(E.title_win);
    mvwaddstr(E.title_win, 0, w - 3, frames[fi]);
    fi = (fi + 1) % 10;
    wrefresh(E.title_win);
}
static void layout_windows(void);
static bool out_live(void);
static const char *out_name(void);
static void force_full_dirty(void);

/* Moves and resizes a window for a new layout. mvwin() refuses a spot
 * where the window, at its current size, would leave the screen (so after
 * the terminal shrank, a window stayed where it was): size first, then
 * move, and start over with a fresh window if curses still says no. */
static void place_win(WINDOW **w, int h, int ww, int y, int x) {
    if (h < 1) h = 1;
    if (ww < 1) ww = 1;
    if (*w) {
        int cy, cx, ch, cw;
        getbegyx(*w, cy, cx);
        getmaxyx(*w, ch, cw);
        if (cy == y && cx == x && ch == h && cw == ww) return;
        if (wresize(*w, h, ww) == OK && mvwin(*w, y, x) == OK) return;
        delwin(*w);
    }
    *w = newwin(h, ww, y, x);
}

static void layout_windows(void) {
    int rows, cols;
    getmaxyx(stdscr, rows, cols);

    int title_h  = 1;
    int status_h = 1;
    int out_h    = (E.out_visible && !E.out_docked) ? (rows / 3) : 0;
    int edit_h   = rows - title_h - status_h - out_h;
    if (edit_h < 1) edit_h = 1;

    

    int finfo_w = 0;
    if (E.finfo && E.finfo->visible) {
        finfo_w = E.finfo->width;
        if (finfo_w < FILEINFO_MIN_W) finfo_w = FILEINFO_MIN_W;
        if (finfo_w > cols / 2)       finfo_w = cols / 2;
        int fi_x = cols - finfo_w;
        place_win(&E.finfo->win, edit_h, finfo_w, title_h, fi_x);
    }

    int hl_w = 0;
    if (E.hl && E.hl->visible) {
        hl_w = HIGHLIGHT_DEFAULT_W;
        if (hl_w < HIGHLIGHT_MIN_W) hl_w = HIGHLIGHT_MIN_W;
        if (hl_w > (cols - finfo_w) / 2) hl_w = (cols - finfo_w) / 2;
        int hl_x = cols - finfo_w - hl_w;
        place_win(&E.hl->win, edit_h, hl_w, title_h, hl_x);
    }

    int tree_w = 0;
    if (E.tree && E.tree->visible) {
        tree_w = E.tree->width;
        if (tree_w < TREE_MIN_W) tree_w = TREE_MIN_W;
        if (tree_w > (cols - finfo_w - hl_w) / 2) tree_w = (cols - finfo_w - hl_w) / 2;
        int tree_x = cols - finfo_w - hl_w - tree_w;
        place_win(&E.tree->win, edit_h, tree_w, title_h, tree_x);
    }

    int edit_x    = 0;
    int edit_cols = cols - tree_w - hl_w - finfo_w;
    if (edit_cols < 1) edit_cols = 1;

    place_win(&E.title_win, title_h, cols, 0, 0);
    if (E.out_visible && E.out_docked) {
        /* ^L: the console is the last column of the split, a rule on its left */
        int dock_w = edit_cols * 2 / 5;
        if (dock_w < 24) dock_w = 24;
        if (dock_w > edit_cols - 21) dock_w = edit_cols - 21;
        if (dock_w < 1) dock_w = 1;
        int dock_x = edit_cols - dock_w;
        place_win(&E.out_win, edit_h, dock_w, title_h, dock_x);
        place_win(&E.out_div, edit_h, 1, title_h, dock_x - 1 < 0 ? 0 : dock_x - 1);
        edit_cols = dock_x - 1;
        if (edit_cols < 1) edit_cols = 1;
    } else {
        if (E.out_div) { delwin(E.out_div); E.out_div = NULL; }
        if (E.out_visible) place_win(&E.out_win, out_h, cols, title_h + edit_h, 0);
    }
    if (E.out_visible && E.out_win && run_active())
        run_resize(getmaxx(E.out_win), getmaxy(E.out_win) - 1);
    place_win(&E.status_win, status_h, cols, rows - 1, 0);

    int npanes = E.npanes < 1 ? 1 : E.npanes;
    int pane_w = (edit_cols - (npanes - 1)) / npanes;

    for (int i = 0; i < E.npanes; i++) {
        Pane *p = E.panes[i];
        int px = edit_x + i * (pane_w + 1);
        int pw = (i == E.npanes - 1) ? (edit_cols - i * (pane_w + 1)) : pane_w;
        if (pw < 1) pw = 1;
        place_win(&p->win, edit_h, pw, title_h, px);
        pane_set_window(p, p->win, title_h, px, edit_h, pw);
        if (i < E.npanes - 1) place_win(&E.div_win[i], edit_h, 1, title_h, px + pw);
    }
    for (int i = E.npanes - 1; i < MAX_PANES; i++)
        if (i >= 0 && E.div_win[i]) { delwin(E.div_win[i]); E.div_win[i] = NULL; }
}

/* display columns of a UTF-8 string */
static int title_width(const char *s) {
    int w = 0;
    size_t n = strlen(s);
    for (size_t i = 0; i < n; ) {
        uint32_t cp;
        int k = utf8_decode(s + i, n - i, &cp);
        if (k < 1) k = 1;
        int cw = utf8_cp_width(cp);
        w += cw > 0 ? cw : 0;
        i += (size_t)k;
    }
    return w;
}

static void render_title(void) {
    wbkgdset(E.title_win, ' ' | COLOR_PAIR(COLOR_PAIR_TITLE));
    wmove(E.title_win, 0, 0);
    wattron(E.title_win, COLOR_PAIR(COLOR_PAIR_TITLE) | A_BOLD);
    Pane *ap = E.panes[E.active];

    {
        bool mod         = ap->hex_mode ? (ap->hex && ap->hex->modified) : ap->modified;
        const char *hex_tag  = ap->dis_mode ? "  [DISASM]" : ap->mem_mode ? "  [MEMORY]" : ap->img_mode ? "  [IMAGE]" : ap->doc_mode ? "  [DOC]"
                             : ap->table_mode ? "  [TABLE]" : ap->hex_mode ? "  [HEX]" : "";
        const char *tree_tag = (E.tree && E.tree->visible && E.tree_focus) ? "  [TREE]" : "";
        const char *hl_tag   = (E.hl   && E.hl->visible)                  ? "  [HL]"   : "";
        static char srv_tag[128];
        srv_tag[0] = '\0';
        if (server_running()) snprintf(srv_tag, sizeof srv_tag, "  [SERVER %.80s]", server_url());
        /* left: the file name (always visible); right: its folder,
         * shortened from the left to whatever room is left */
        int tw = getmaxx(E.title_win);
        char base[512] = "[No File]", dir[4096] = "";
        if (ap->url[0]) {                 /* fetched page: its name, then the URL */
            snprintf(base, sizeof base, "%s  [URL]", ap->url_name);
            snprintf(dir, sizeof dir, "%s", ap->url);
        } else if (ap->filename[0]) {
            const char *sl = strrchr(ap->filename, '/');
#ifdef _WIN32
            const char *bs = strrchr(ap->filename, '\\');
            if (bs && (!sl || bs > sl)) sl = bs;
#endif
            str_copy(base, sizeof base, sl ? sl + 1 : ap->filename);
            if (sl) {
                const char *home = home_dir();
                size_t hl = home ? strlen(home) : 0;
                if (hl && !strncmp(ap->filename, home, hl) && (ap->filename[hl] == '/' || ap->filename[hl] == '\\'))
                    snprintf(dir, sizeof dir, "~%.*s", (int)(sl - ap->filename - hl), ap->filename + hl);
                else
                    snprintf(dir, sizeof dir, "%.*s", (int)(sl - ap->filename), ap->filename);
                if (!dir[0]) snprintf(dir, sizeof dir, "/");
            }
        }
        char left[1024];
        snprintf(left, sizeof left, " Abyss  │  %s%s%s%s%s%s", base, mod ? " ●" : "",
                 hex_tag, tree_tag, hl_tag, srv_tag);
        int lw = title_width(left);
        char help[40], kn[16];                /* the key that opens the settings, as set */
        snprintf(help, sizeof help, "  %s: shortcuts ", keycfg_key_name(keycfg_physical('a' & 0x1f), kn, sizeof kn));
        int hw = title_width(help);
        wprintw(E.title_win, "%s", left);
        wclrtoeol(E.title_win);
        int room = tw - lw - 3;
        bool show_help = room - hw >= 8;
        if (show_help) room -= hw;
        if (dir[0] && room >= 6) {
            int dw = title_width(dir);
            const char *dp = dir;
            while (dw > room - 1 && *dp) {          /* cut whole characters from the left */
                dp++;
                while (*dp && ((unsigned char)*dp & 0xC0) == 0x80) dp++;
                dw = title_width(dp);
            }
            wattroff(E.title_win, A_BOLD);
            mvwprintw(E.title_win, 0, lw, "   %s%s", dp != dir ? "…" : "", dp);
            wattron(E.title_win, A_BOLD);
        }
        if (show_help) {
            wattroff(E.title_win, A_BOLD);
            mvwaddstr(E.title_win, 0, tw - hw, help);
            wattron(E.title_win, A_BOLD);
        }
    }
    wclrtoeol(E.title_win);
    wattroff(E.title_win, COLOR_PAIR(COLOR_PAIR_TITLE) | A_BOLD);
    wnoutrefresh(E.title_win);
}

static void render_status(void) {
    wbkgdset(E.status_win, ' ' | COLOR_PAIR(COLOR_PAIR_STATUS));
    wmove(E.status_win, 0, 0);
    wattron(E.status_win, COLOR_PAIR(COLOR_PAIR_STATUS));
    Pane *ap = E.panes[E.active];

    if (ap->dis_mode && ap->dis) {
        char info[512];
        dis_status(ap->dis, info, sizeof info);
        waddstr(E.status_win, info);
    } else if (ap->mem_mode) {
        char info[512];
        mem_ui_status(info, sizeof info);
        waddstr(E.status_win, info);
    } else if (ap->img_mode && ap->img) {
        ImageView *iv = ap->img;
        if (iv->rgba)
            wprintw(E.status_win, " [IMAGE]  %dx%d  %s  ·  shown in %dx%d cells  ·  %s ",
                    iv->src_w, iv->src_h, iv->fmt, iv->img_w, iv->img_h,
                    iv->dither ? "dithered" : "smooth");
        else
            wprintw(E.status_win, " [IMAGE]  %s ", iv->use_chafa ? "drawn by chafa" : "not shown");
    } else if (ap->doc_mode && ap->doc) {
        char info[512];
        doc_status(ap->doc, info, sizeof info);
        waddstr(E.status_win, info);
    } else if (ap->table_mode && ap->table) {
        char info[512];
        tbl_status(ap->table, info, sizeof info);
        waddstr(E.status_win, info);
    } else if (ap->hex_mode && ap->hex) {
        HexPane *h = ap->hex;
        const char *panel = (h->focus == HEX_FOCUS_HEX) ? "HEX" : "ASCII";
        wprintw(E.status_win,
                " Offset 0x%07zx (%zu)  Row %zu  Col %zu  [%s]  %zu bytes%s ",
                h->cursor, h->cursor,
                h->cursor / 16, h->cursor % 16,
                panel, h->data_len,
                h->modified ? "  [modified]" : "");
    } else {
        size_t line, col;
        pane_cursor_line_col(ap, &line, &col);
        static const char *lang_names[] = {
            "C","C++","Python","Shell","JS","JSON","SQL","ASM",
            "HTML","CSS","PHP","C#","Rust","HEX","Plain"
        };
        const char *lname = lang_names[ap->lang <= LANG_NONE ? ap->lang : LANG_NONE];
        size_t nlines = li_line_count(ap->li);
        char search_info[512] = "";
        if (ap->search.query[0])
            snprintf(search_info, sizeof search_info, " | \"%s\" [%d/%zu]",
                     ap->search.query,
                     ap->search.current >= 0 ? ap->search.current + 1 : 0,
                     ap->search.count);
        bool readonly = ap->filename[0] && access(ap->filename, W_OK) != 0;
        wprintw(E.status_win, " Ln %zu/%zu  Col %zu  [%s]%s%s%s ",
                line + 1, nlines, col + 1, lname, search_info,
                ap->show_line_numbers ? "  [LN]" : "",
                readonly ? "  [RO]" : "");
    }
    wclrtoeol(E.status_win);

    if (E_notify[0]) {
        int rows, cols; getmaxyx(stdscr, rows, cols); (void)rows;
        int msglen = (int)strlen(E_notify);
        int nx = cols - msglen - 2;
        if (nx < 1) nx = 1;
        wattron(E.status_win, COLOR_PAIR(colors_notify_pair()) | A_BOLD);
        mvwprintw(E.status_win, 0, nx, " %s ", E_notify);
        wattroff(E.status_win, COLOR_PAIR(99) | A_BOLD);
    }
    wattroff(E.status_win, COLOR_PAIR(COLOR_PAIR_STATUS));
    wnoutrefresh(E.status_win);
}

/* memory scans can take a few seconds: show how far they are */
static void mem_scan_progress(uint64_t done, uint64_t total) {
    static long long last = 0;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    long long t = (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
    if (t - last < 100) return;
    last = t;
    snprintf(E_notify, sizeof E_notify, "Scanning... %d%%", total ? (int)(done * 100 / total) : 0);
    render_status();
    doupdate();
}

static void render_pane_borders(void) {
    for (int i = 0; i + 1 < E.npanes && i < MAX_PANES; i++) {
        WINDOW *w = E.div_win[i];
        if (!w) continue;
        int cp = (i == E.active || i + 1 == E.active)
                 ? COLOR_PAIR_ACTIVE_BORDER : COLOR_PAIR_INACTIVE_BORDER;
        werase(w);
        wattron(w, COLOR_PAIR(cp));
        mvwvline(w, 0, 0, ACS_VLINE, getmaxy(w));
        wattroff(w, COLOR_PAIR(cp));
        wnoutrefresh(w);
    }
}

/* Output of ^B, wrapped to the panel width (by display columns, so
 * accented compiler messages wrap where they should). Row 0 is a header
 * saying what runs and which keys do what; while the console follows
 * the output, the newest rows stay in view. */
static size_t out_total_rows = 0;   /* wrapped rows of the text, last render */
static int    out_text_rows  = 1;   /* rows the panel shows text on          */

/* Walks the text wrapped to `w` columns: returns how many rows it takes,
 * draws rows [first, first + h) from y0 when `win` is given, and tells
 * where the text ends (where the console cursor goes). */
static size_t out_layout(WINDOW *win, int y0, int w, size_t first, int h,
                         size_t *end_row, int *end_col) {
    const char *ptr = E.out_text;
    size_t row = 0;
    int last_cols = 0;
    while (*ptr) {
        const char *nl  = strchr(ptr, '\n');
        size_t      len = nl ? (size_t)(nl - ptr) : strlen(ptr);
        if (len && ptr[len - 1] == '\r') len--;
        size_t off = 0;
        do {                                       /* one screen row */
            size_t end = off;
            int cols = 0;
            while (end < len) {
                uint32_t cp;
                int k = utf8_decode(ptr + end, len - end, &cp);
                if (k < 1) k = 1;
                int cw = cp == '\t' ? 4 : utf8_cp_width(cp) > 0 ? utf8_cp_width(cp) : (cp < 32 ? 0 : 1);
                if (cols + cw > w) break;
                cols += cw;
                end += (size_t)k;
            }
            if (end == off && off < len) end = off + 1;
            if (win && row >= first && row < first + (size_t)h) {
                wmove(win, y0 + (int)(row - first), 0);
                for (size_t i = off; i < end; i++) {
                    if (ptr[i] == '\t') waddstr(win, "    ");
                    else if ((unsigned char)ptr[i] >= 32) waddch(win, (chtype)(unsigned char)ptr[i]);
                }
            }
            last_cols = cols;
            row++;
            off = end;
        } while (off < len);
        if (!nl) {                                 /* text ends mid-line */
            if (end_row) { *end_row = row - 1; *end_col = last_cols; }
            return row;
        }
        ptr = nl + 1;
    }
    if (end_row) { *end_row = row; *end_col = 0; } /* after a newline */
    return row;
}

static void render_output(void) {
    if (!E.out_visible || !E.out_win) return;
    if (E.out_docked && E.out_div) {
        werase(E.out_div);
        int cp = E.out_focus ? COLOR_PAIR_ACTIVE_BORDER : COLOR_PAIR_INACTIVE_BORDER;
        wattron(E.out_div, COLOR_PAIR(cp));
        mvwvline(E.out_div, 0, 0, ACS_VLINE, getmaxy(E.out_div));
        wattroff(E.out_div, COLOR_PAIR(cp));
        wnoutrefresh(E.out_div);
    }
    int h, w; getmaxyx(E.out_win, h, w);
    if (w < 1 || h < 1) return;
    werase(E.out_win);
    if (!E.out_text) {                       /* docked before any run */
        wattron(E.out_win, COLOR_PAIR(COLOR_PAIR_TITLE) | A_BOLD | A_REVERSE);
        mvwhline(E.out_win, 0, 0, ' ', w);
        mvwaddnstr(E.out_win, 0, 0, " Console  |  ^B: build & run   ^X: close", w);
        wattroff(E.out_win, COLOR_PAIR(COLOR_PAIR_TITLE) | A_BOLD | A_REVERSE);
        if (h > 2) {
            wattron(E.out_win, COLOR_PAIR(COLOR_PAIR_COMMENT));
            mvwaddnstr(E.out_win, 2, 1, "No program yet: ^B runs the file here.", w - 1);
            wattroff(E.out_win, COLOR_PAIR(COLOR_PAIR_COMMENT));
        }
        wnoutrefresh(E.out_win);
        return;
    }

    bool live    = out_live();
    bool console = live && E.out_focus;
    int  y0      = h >= 2 ? 1 : 0;
    int  th      = h - y0;
    if (y0) {
        char hdr[256];
        if (console && E.out_docked)
            snprintf(hdr, sizeof hdr, " %s %.60s  |  Enter: send  ^D: EOF  ^C: stop  Esc: editor  ^L: to the bottom",
                     run_compiling() ? "Compiling" : "Running", out_name());
        else if (live && E.out_docked)
            snprintf(hdr, sizeof hdr, " %s %.60s  |  ^X: type into it", run_compiling() ? "Compiling" : "Running", out_name());
        else if (E.out_docked)
            snprintf(hdr, sizeof hdr, " Output of %.60s  |  ^B: run again  ^X: close  wheel: scroll", out_name());
        else if (console)
            snprintf(hdr, sizeof hdr, " %s %.60s  |  type: input   Enter: send   ^D: end of input   ^C: stop   Esc: editor   ^X: hide   PgUp/PgDn: scroll",
                     run_compiling() ? "Compiling" : "Running", out_name());
        else if (live)
            snprintf(hdr, sizeof hdr, " %s %.60s in the background  |  ^X: its console",
                     run_compiling() ? "Compiling" : "Running", out_name());
        else
            snprintf(hdr, sizeof hdr, " Output of %.60s  |  Enter, ^X: close   ^B: build & run again   ^L: side view   PgUp/PgDn, wheel: scroll", out_name());
        wattron(E.out_win, COLOR_PAIR(COLOR_PAIR_TITLE) | A_BOLD | A_REVERSE);
        mvwhline(E.out_win, 0, 0, ' ', w);
        mvwaddnstr(E.out_win, 0, 0, hdr, w);
        wattroff(E.out_win, COLOR_PAIR(COLOR_PAIR_TITLE) | A_BOLD | A_REVERSE);
    }

    size_t end_row = 0; int end_col = 0;
    size_t total = out_layout(NULL, 0, w, 0, 0, &end_row, &end_col);
    size_t need  = (console && end_row >= total) ? end_row + 1 : total;
    size_t max_first = need > (size_t)th ? need - (size_t)th : 0;
    if (E.out_follow || E.out_scroll > max_first) E.out_scroll = max_first;
    if (E.out_scroll >= max_first) E.out_follow = true;
    out_total_rows = need;
    out_text_rows  = th;

    wattron(E.out_win, COLOR_PAIR(COLOR_PAIR_COMMENT));
    out_layout(E.out_win, y0, w, E.out_scroll, th, NULL, NULL);
    wattroff(E.out_win, COLOR_PAIR(COLOR_PAIR_COMMENT));

    if (console && end_row >= E.out_scroll && end_row < E.out_scroll + (size_t)th)
        mvwaddch(E.out_win, y0 + (int)(end_row - E.out_scroll),
                 end_col < w ? end_col : w - 1, ' ' | A_REVERSE);
    wnoutrefresh(E.out_win);
}

/* Scrolls the panel; reaching the bottom follows the output again. */
static void out_scroll_by(long d) {
    size_t max = out_total_rows > (size_t)out_text_rows ? out_total_rows - (size_t)out_text_rows : 0;
    long cur = E.out_follow ? (long)max : (long)E.out_scroll;
    cur += d;
    if (cur < 0) cur = 0;
    if ((size_t)cur >= max) { E.out_follow = true;  E.out_scroll = max; }
    else                    { E.out_follow = false; E.out_scroll = (size_t)cur; }
}

/* One-line input box. Wider for cell edits; the text scrolls sideways so
 * the cursor stays visible, and UTF-8 (accents...) is measured by display
 * columns, not bytes. */
static void render_dialog(const char *title) {
    int rows, cols; getmaxyx(stdscr, rows, cols);
    int dw = (E.mode == MODE_TABLE_EDIT || E.mode == MODE_MEM_INPUT) ? cols - 8
           : (E.mode == MODE_TABLE_EXPORT || E.mode == MODE_SAVE_DIALOG) ? 90 : 62;
    if (dw > 110) dw = 110;
    if (dw > cols) dw = cols;
    if (dw < 20) dw = cols;
    int dh = 3;
    int dy = rows / 2 - 1, dx = (cols - dw) / 2;
    if (dx < 0) dx = 0;
    WINDOW *dw2 = newwin(dh, dw, dy, dx);
    if (!dw2) return;
    wattron(dw2, COLOR_PAIR(COLOR_PAIR_STATUS) | A_BOLD);
    box(dw2, 0, 0);
    mvwprintw(dw2, 0, 2, " %.*s ", dw - 6, title);
    wattroff(dw2, A_BOLD | COLOR_PAIR(COLOR_PAIR_STATUS));

    const char *b = E.dialog_buf;
    size_t len = strlen(b);
    int inner = dw - 2;
    /* display column of the cursor */
    int ccol = 0;
    for (size_t i = 0; i < E.dialog_cursor && i < len; ) {
        uint32_t cp; int n = utf8_decode(b + i, len - i, &cp); if (n < 1) n = 1;
        ccol += utf8_cp_width(cp) > 0 ? utf8_cp_width(cp) : 1;
        i += (size_t)n;
    }
    int first = ccol >= inner - 1 ? ccol - inner + 2 : 0;    /* columns scrolled off */

    wattron(dw2, COLOR_PAIR(COLOR_PAIR_NORMAL));
    mvwhline(dw2, 1, 1, ' ', inner);
    int col = 0, x = 1;
    for (size_t i = 0; i <= len; ) {
        uint32_t cp = ' '; int n = 1;
        if (i < len) { n = utf8_decode(b + i, len - i, &cp); if (n < 1) n = 1; }
        int w = (i < len && utf8_cp_width(cp) > 0) ? utf8_cp_width(cp) : 1;
        if (col >= first) {
            if (x + w > dw - 1) break;
            bool at_cur = (i == E.dialog_cursor);
            if (at_cur) wattron(dw2, A_REVERSE);
            if (i < len) mvwaddnstr(dw2, 1, x, b + i, n);
            else         mvwaddch(dw2, 1, x, ' ');
            if (at_cur) wattroff(dw2, A_REVERSE);
            x += w;
        }
        col += w;
        if (i >= len) break;
        i += (size_t)n;
    }
    wattroff(dw2, COLOR_PAIR(COLOR_PAIR_NORMAL));
    wnoutrefresh(dw2);
    delwin(dw2);
}

/* ─── The output of each program ──────────────────────────────────
 * Every file run with ^B keeps its own output: ^X shows the one of the
 * file being looked at (the console of its program when it still runs).
 * run.c writes into the buffer given to run_start, so the slot of the
 * running program is never reused while it runs. */
#define OUT_SLOTS 8
typedef struct { char path[4096]; char *text; unsigned long used; } OutSlot;
static OutSlot       outs[OUT_SLOTS];
static int           out_run   = -1;    /* slot of the last run          */
static int           out_shown = -1;    /* slot E.out_text points to     */
static unsigned long out_tick;

static int out_find(const char *path) {
    if (!path || !path[0]) return -1;
    for (int i = 0; i < OUT_SLOTS; i++)
        if (outs[i].text && strcmp(outs[i].path, path) == 0) return i;
    return -1;
}

/* the slot of `path`, emptied, or a new one (the oldest not running) */
static int out_slot_for_run(const char *path) {
    int i = out_find(path);
    if (i < 0) {
        int best = -1;
        for (int k = 0; k < OUT_SLOTS; k++) {
            if (k == out_run && run_active()) continue;
            if (!outs[k].text) { best = k; break; }
            if (best < 0 || outs[k].used < outs[best].used) best = k;
        }
        if (best < 0) return -1;
        i = best;
        if (!outs[i].text) outs[i].text = malloc(RUN_OUT_CAP);
        if (!outs[i].text) return -1;
        snprintf(outs[i].path, sizeof outs[i].path, "%s", path);
    }
    outs[i].text[0] = '\0';
    outs[i].used = ++out_tick;
    return i;
}

/* the panel shows the program that is running right now */
static bool out_live(void) {
    return run_active() && out_shown >= 0 && out_shown == out_run;
}

static void out_show(int i) {
    out_shown  = i;
    E.out_text = i >= 0 ? outs[i].text : NULL;
    if (i >= 0) outs[i].used = ++out_tick;
}

static const char *out_name(void) {
    if (out_shown < 0) return "";
    const char *n = outs[out_shown].path;
    for (const char *c = n; *c; c++) if (*c == '/' || *c == '\\') n = c + 1;
    return n;
}

static bool pane_text_view(const Pane *p) {
    return !p->binary_view && !p->hex_mode && !p->table_mode && !p->mem_mode &&
           !p->dis_mode && !p->img_mode && !p->doc_mode;
}

/* ^X: the console of the file being looked at, as in VS Code: hidden ->
 * shown (and typed into when its program runs), shown -> hidden. */
static void console_toggle(void) {
    Pane *ap = E.panes[E.active];
    int i = out_find(ap->filename);
    if (E.out_docked && E.out_visible && out_live() && (i < 0 || i == out_shown)) {
        E.out_focus = !E.out_focus;           /* the docked console stays: ^X moves the keys */
        E.out_follow = true;
        return;
    }
    if (E.out_visible && (i < 0 || i == out_shown)) {
        if (out_live() && !E.out_focus) { E.out_focus = true; E.out_follow = true; return; }
        E.out_visible = false;
        E.out_docked  = false;
        E.out_focus   = false;
        layout_windows();
        force_full_dirty();
        return;
    }
    if (i < 0) {
        snprintf(E_notify, sizeof E_notify, "%s", ap->filename[0]
                 ? "No output yet for this file - ^B: build & run"
                 : "No output: the buffer has no file");
        return;
    }
    out_show(i);
    E.out_visible = true;
    E.out_scroll  = 0;
    E.out_follow  = true;
    E.out_focus   = out_live();
    layout_windows();
    force_full_dirty();
}

/* ─── Build & run (^B) ────────────────────────────────────────────
 * Saves first — the compiler reads the file from disk, not the buffer —
 * and waits for that save to be on disk. The build and the program then
 * run in the live console below (run.c): the editor keeps drawing, the
 * output arrives as it is printed, and typed keys reach the program. */
static void build_and_run(void) {
    Pane *ap = E.panes[E.active];
    if (run_active()) {                     /* still running: back to its console */
        out_show(out_run);
        E.out_visible = true;
        E.out_focus   = true;
        E.out_follow  = true;
        layout_windows();
        force_full_dirty();
        return;
    }
    if (!ap->filename[0]) return;
    if (ap->binary_view) {
        snprintf(E_notify, sizeof E_notify, "Nothing to run: this is a picture / document");
        return;
    }

    if (!pane_save_file_sync(ap) && !ap->hex_mode) return;   /* E_notify says why */
    int slot = out_slot_for_run(ap->filename);
    if (slot < 0) { snprintf(E_notify, sizeof E_notify, "Out of memory for the output"); return; }
    out_run = slot;
    out_show(slot);
    E.out_visible = true;
    E.out_scroll  = 0;
    E.out_follow  = true;
    layout_windows();

    if (build_has_menu(ap->lang)) {
        char flags[1024];
        build_flags_string(ap->lang, flags, sizeof flags);
        /* bounded: the notification area is one status-bar line */
        snprintf(E_notify, sizeof E_notify, "%.16s %.200s",
                 build_compiler_name(ap->lang), flags[0] ? flags : "...");
    }
    int ow = E.out_win ? getmaxx(E.out_win) : 80;
    int oh = E.out_win ? getmaxy(E.out_win) - 1 : 10;
    char msg[256];
    bool live = run_start(ap->filename, ap->lang, E.out_text, RUN_OUT_CAP, ow, oh, msg, sizeof msg);
    E.out_focus = live;
    if (!live && msg[0]) snprintf(E_notify, sizeof E_notify, "%s", msg);
}

/* Keys while the console has the focus: they go to the running program.
 * Esc gives the keys back to the editor (the program keeps running and
 * its output keeps coming), ^B returns to the console, ^Q still quits.
 * Returns false for keys the editor should handle itself. */
static bool console_key(int key) {
    if (E.out_visible && !E.out_docked && !out_live() && E.mode == MODE_NORMAL) {   /* the output of a finished run */
        switch (key) {
            case KEY_PPAGE:  out_scroll_by(-(out_text_rows - 1)); return true;
            case KEY_NPAGE:  out_scroll_by(out_text_rows - 1);    return true;
            case KEY_SR:     out_scroll_by(-1);                   return true;   /* Shift-Up */
            case KEY_SF:     out_scroll_by(1);                    return true;   /* Shift-Down */
            default:         return false;
        }
    }
    if (!(E.out_focus && E.out_visible && out_live() && E.mode == MODE_NORMAL)) return false;
    switch (key) {
        case 27:
            E.out_focus = false;
            snprintf(E_notify, sizeof E_notify, "Program still running - ^B: back to its console");
            return true;
        case 'c' & 0x1f: run_interrupt();       return true;
        case 'd' & 0x1f: run_input_eof();       return true;
        case '\n': case '\r': case KEY_ENTER:
            E.out_follow = true;
            run_input_enter();
            return true;
        case KEY_BACKSPACE: case 127: case 8:
            run_input_backspace();
            return true;
        case KEY_UP:    out_scroll_by(-1);                  return true;
        case KEY_DOWN:  out_scroll_by(1);                   return true;
        case KEY_PPAGE: out_scroll_by(-(out_text_rows - 1)); return true;
        case KEY_NPAGE: out_scroll_by(out_text_rows - 1);   return true;
        default:
            if (keycfg_translate(key) == ('b' & 0x1f) || keycfg_translate(key) == ('q' & 0x1f) ||
                keycfg_translate(key) == ('x' & 0x1f) || keycfg_translate(key) == ('l' & 0x1f))
                return false;               /* back to its console, quit, hide it, move it: as set in ^A */
            if (key == '\t' || (key >= 32 && key < 256)) {
                E.out_follow = true;
                run_input_char(key);
            }
            return true;                    /* other function keys: swallowed */
    }
}

static void build_menu_open(void) {
    Pane *ap = E.panes[E.active];
    if (ap->binary_view || !build_has_menu(ap->lang)) {
        snprintf(E_notify, sizeof E_notify,
                 "No build / run options for this file type");
        return;
    }
    E.mode         = MODE_BUILD_MENU;
    E.build_sel    = 0;
    E.build_scroll = 0;
}

/* Visible rows of the flag list, given the terminal height. */
static int build_menu_rows(int count) {
    int rows = getmaxy(stdscr);
    /* about two thirds of the screen; small terminals still get a usable
     * list (title, status, borders and preview take 6 rows) */
    int avail = rows * 2 / 3 - 4;
    if (avail > rows - 7) avail = rows - 7;
    if (avail < 3) avail = 3;
    return count < avail ? count : avail;
}

/* The dropdown itself: anchored at the bottom, just above the status bar. */
/* the ^B^B menu at its last draw, for the mouse: first screen row, height,
 * rows of options (they start one row below the top border) */
static int g_bm_y = -1, g_bm_h, g_bm_rows;

static void render_build_menu(void) {
    Pane *ap = E.panes[E.active];
    int count = 0;
    const BuildFlag *tbl = build_flag_table(ap->lang, &count);
    const bool *state    = build_flag_state(ap->lang);
    if (!tbl || !state) return;

    int rows, cols; getmaxyx(stdscr, rows, cols);
    int list_h = build_menu_rows(count);
    int mh = list_h + 4;                       /* borders + header + preview */
    int mw = cols;
    int my = rows - 1 - mh;
    if (my < 1) { my = 1; mh = rows - 2; if (mh < 4) return; list_h = mh - 4; }
    g_bm_y = my; g_bm_h = mh; g_bm_rows = list_h;

    WINDOW *mwin = newwin(mh, mw, my, 0);
    wbkgd(mwin, ' ' | COLOR_PAIR(COLOR_PAIR_NORMAL));
    wattron(mwin, COLOR_PAIR(COLOR_PAIR_ACTIVE_BORDER));
    box(mwin, 0, 0);
    wattroff(mwin, COLOR_PAIR(COLOR_PAIR_ACTIVE_BORDER));

    static const char *lang_label[] = {
        "C","C++","Python","Shell","JS","JSON","SQL","ASM",
        "HTML","CSS","PHP","C#","Rust","HEX","Plain"
    };
    wattron(mwin, COLOR_PAIR(COLOR_PAIR_TITLE) | A_BOLD);
    mvwprintw(mwin, 0, 2, " %s options - %s (%s) ",
              build_is_compiled(ap->lang) ? "Build" : "Run",
              lang_label[ap->lang <= LANG_NONE ? ap->lang : LANG_NONE],
              build_compiler_name(ap->lang));
    wattroff(mwin, COLOR_PAIR(COLOR_PAIR_TITLE) | A_BOLD);
    if (server_running()) {
        wattron(mwin, COLOR_PAIR(COLOR_PAIR_PREPROC) | A_BOLD);
        wprintw(mwin, " server up: %.60s  (k: stop) ", server_url());
        wattroff(mwin, COLOR_PAIR(COLOR_PAIR_PREPROC) | A_BOLD);
    }

    wattron(mwin, COLOR_PAIR(COLOR_PAIR_COMMENT));
    const char *help = " Space:toggle  Up/Down:move  Enter:build & run  k:stop server  Esc:close ";
    int hx = mw - (int)strlen(help) - 3;
    if (hx > 2) mvwaddstr(mwin, mh - 1, hx, help);
    wattroff(mwin, COLOR_PAIR(COLOR_PAIR_COMMENT));

    /* keep the cursor inside the visible window */
    if (E.build_sel < E.build_scroll) E.build_scroll = E.build_sel;
    if (E.build_sel >= E.build_scroll + list_h) E.build_scroll = E.build_sel - list_h + 1;
    if (E.build_scroll < 0) E.build_scroll = 0;

    for (int r = 0; r < list_h; r++) {
        int i = E.build_scroll + r;
        if (i >= count) break;
        bool sel = (i == E.build_sel);
        /* radio (exclusive group) vs checkbox (independent) */
        const char *mark = tbl[i].group
                         ? (state[i] ? "(*)" : "( )")
                         : (state[i] ? "[x]" : "[ ]");

        bool avail = build_flag_available(ap->lang, i);
        /* a separator line before each new block (compilers, outputs...) */
        if (sel) wattron(mwin, A_REVERSE);
        mvwprintw(mwin, 1 + r, 2, "%-*s", mw - 4, "");
        wattron(mwin, state[i] ? A_BOLD : A_NORMAL);
        if (!avail && !sel) wattron(mwin, A_DIM);
        mvwprintw(mwin, 1 + r, 2, "%s %-22.22s", mark, tbl[i].label);
        wattroff(mwin, A_BOLD | A_DIM);
        if (!sel) wattron(mwin, COLOR_PAIR(COLOR_PAIR_TYPE));
        wprintw(mwin, "%-18.18s", tbl[i].flag);
        if (!sel) {
            wattroff(mwin, COLOR_PAIR(COLOR_PAIR_TYPE));
            wattron(mwin, COLOR_PAIR(COLOR_PAIR_COMMENT));
        }
        /* mark+label is 26 columns, the flag column 18; whatever is left
         * inside the box goes to the hint, so it never eats the border. */
        int left = mw - 4 - 26 - 18;
        char hint[160];
        snprintf(hint, sizeof hint, "%s%s", avail ? "" : "(not installed) ", tbl[i].hint);
        if (left > 2) wprintw(mwin, "%-*.*s", left, left, hint);
        if (!sel) wattroff(mwin, COLOR_PAIR(COLOR_PAIR_COMMENT));
        if (sel) wattroff(mwin, A_REVERSE);
    }

    /* live preview of the command ^B would run */
    char preview[4096];
    build_preview(ap->lang, ap->filename, preview, sizeof preview);
    wattron(mwin, COLOR_PAIR(COLOR_PAIR_STRING));
    mvwprintw(mwin, mh - 2, 2, "%-*.*s", mw - 4, mw - 4, preview[0] ? preview : "(nothing to run)");
    wattroff(mwin, COLOR_PAIR(COLOR_PAIR_STRING));

    if (count > list_h) {
        wattron(mwin, COLOR_PAIR(COLOR_PAIR_COMMENT));
        mvwprintw(mwin, 0, mw - 12, " %d/%d ", E.build_sel + 1, count);
        wattroff(mwin, COLOR_PAIR(COLOR_PAIR_COMMENT));
    }

    wnoutrefresh(mwin);
    delwin(mwin);
}

static void handle_key_build_menu(int key) {
    Pane *ap = E.panes[E.active];
    int count = 0;
    build_flag_table(ap->lang, &count);
    if (count <= 0) { E.mode = MODE_NORMAL; return; }

    switch (key) {
        case KEY_UP:   if (E.build_sel > 0) E.build_sel--; break;
        case KEY_DOWN: if (E.build_sel + 1 < count) E.build_sel++; break;
        case KEY_HOME: E.build_sel = 0; break;
        case KEY_END:  E.build_sel = count - 1; break;
        case KEY_PPAGE: E.build_sel -= 5; if (E.build_sel < 0) E.build_sel = 0; break;
        case KEY_NPAGE: E.build_sel += 5; if (E.build_sel >= count) E.build_sel = count - 1; break;

        case ' ':
        case 'x': case 'X':
            build_flag_toggle(ap->lang, E.build_sel);
            break;

        case '\n': case '\r':
            E.mode = MODE_NORMAL;
            build_and_run();
            break;

        case 'k': case 'K':
            if (server_running()) {
                server_stop();
                snprintf(E_notify, sizeof E_notify, "Server stopped");
            } else {
                snprintf(E_notify, sizeof E_notify, "No server running");
            }
            break;

        case 27:
        case 'q' & 0x1f:
            E.mode = MODE_NORMAL;
            break;

        case KEY_F(5):
            E.mode = MODE_NORMAL;
            break;

        default: break;
    }
}

static void full_redraw(bool force) {
    int rows, cols;
    getmaxyx(stdscr, rows, cols);
    int title_h = 1, status_h = 1;
    int out_h   = (E.out_visible && !E.out_docked) ? (rows / 3) : 0;
    int edit_h  = rows - title_h - status_h - out_h;
    if (edit_h < 1) edit_h = 1;
    (void)cols;

    
    for (int i = 0; i < E.npanes; i++) {
        Pane *p = E.panes[i];
        if (p->dis_mode || p->mem_mode || p->img_mode || p->doc_mode)
            pane_render(p, force);                 /* these views take precedence */
        else if (p->table_mode && p->table)
            tbl_render(p->table, p->win, p->win_h, p->win_w);
        else if (p->hex_mode && p->hex)
            hex_render(p->hex, p->win, p->win_h, p->win_w);
        else
            pane_render(p, force);
    }

    
    if (E.tree && E.tree->visible && E.tree->win)
        ft_render(E.tree, E.tree->win, edit_h, E.tree->width, E.tree_focus);

    
    if (E.finfo && E.finfo->visible && E.finfo->win)
        fi_render(E.finfo, E.finfo->win, edit_h, getmaxx(E.finfo->win));

    
    if (E.hl && E.hl->visible && E.hl->win) {
        Pane *ap = E.panes[E.active];
        if (!ap->hex_mode && E.hl->dirty) {

            static size_t last_len  = (size_t)-1;
            static unsigned last_fp = 0;

            size_t len = gb_len(ap->buf);
            unsigned fp = (unsigned)len;
            if (len > 0) {
                fp ^= (unsigned char)gb_at(ap->buf, 0);
                fp ^= (unsigned char)gb_at(ap->buf, len / 2) << 8;
                fp ^= (unsigned char)gb_at(ap->buf, len - 1) << 16;
            }

            if (len != last_len || fp != last_fp) {
                if (len > HL_DEFER_BYTES && !hl_scan_forced) {
                    hl_scan_pending = true;
                } else {
                    hl_scan(E.hl, ap->buf);
                    last_len = len;
                    last_fp  = fp;
                    hl_scan_pending = false;
                }
            } else {
                E.hl->dirty = false;
                hl_scan_pending = false;
            }
            hl_scan_forced = false;
        } else if (ap->hex_mode) {
            hl_scan_pending = false;
        }
        int hl_w = getmaxx(E.hl->win);
        hl_render(E.hl, E.hl->win, edit_h, hl_w);
    } else {
        hl_scan_pending = false;
    }

    render_pane_borders();
    render_title();
    render_status();
    render_output();

    if (E.mode == MODE_BUILD_MENU) {
        render_build_menu();
    } else if (E.mode == MODE_KEYCFG) {
        keycfg_render();
    } else if (E.mode != MODE_NORMAL) {
        static const char *titles[] = {
            "",
            "Save As",
            "Search",
            "Open File",
            "Go to Line",
            "Jump to Offset  (decimal: 1024  hex: 0x400, 400h, 1F0, 0000400)",
            "Search ASCII",
            "",
            "Search table",
            "Edit cell",
            "Search document"
        };
        if (E.mode == MODE_MEM_INPUT) {
            render_dialog(mem_dialog_title);
        } else if (E.mode == MODE_TABLE_EXPORT) {
            Pane *ap = E.panes[E.active];
            const TableView *tv = ap->table;
            char t[200];
            size_t shown = (tv && tv->cur < tv->nsheets) ? tv->sheets[tv->cur].nview : 0;
            snprintf(t, sizeof t, "Save the %zu row%s shown%s as", shown, shown == 1 ? "" : "s",
                     tv && (tv->nsort || tv->nfilt) ? " (sorted / filtered)" : "");
            render_dialog(t);
        } else if (E.mode == MODE_TABLE_EDIT) {
            Pane *ap = E.panes[E.active];
            char t[256];
            const TableView *tv = ap->table;
            const char *col = (tv && tv->cur < tv->nsheets && tv->col < tv->sheets[tv->cur].ncols)
                              ? tv->sheets[tv->cur].hdr[tv->col] : "";
            snprintf(t, sizeof t, "Edit  %.60s  [row %zu]   Enter:write  Esc:cancel  ^U:clear%s",
                     col, tv ? tv->row + 1 : 0, edit_escaped ? "  \\n=newline" : "");
            render_dialog(t);
        } else {
            render_dialog(titles[E.mode]);
        }
    }
    doupdate();
}

static void dialog_insert(char c) {
    size_t len = strlen(E.dialog_buf);
    if (len >= sizeof(E.dialog_buf) - 1) return;
    memmove(E.dialog_buf + E.dialog_cursor + 1,
            E.dialog_buf + E.dialog_cursor,
            len - E.dialog_cursor + 1);
    E.dialog_buf[E.dialog_cursor++] = c;
}

static void dialog_backspace(void) {
    if (!E.dialog_cursor) return;
    size_t len = strlen(E.dialog_buf);
    size_t back = 1;                      /* a whole UTF-8 character */
    while (back < E.dialog_cursor &&
           utf8_is_continuation((unsigned char)E.dialog_buf[E.dialog_cursor - back])) back++;
    memmove(E.dialog_buf + E.dialog_cursor - back,
            E.dialog_buf + E.dialog_cursor,
            len - E.dialog_cursor + 1);
    E.dialog_cursor -= back;
}

static void force_full_dirty(void) {
    for (int i = 0; i < E.npanes; i++)
        syn_mark_dirty_from(E.panes[i]->syn, 0);
}

static void open_dialog(EditorMode m, const char *prefill) {
    E.mode = m;
    if (prefill) str_copy(E.dialog_buf, sizeof(E.dialog_buf), prefill);
    else E.dialog_buf[0] = '\0';
    E.dialog_cursor = strlen(E.dialog_buf);
}

/* The offset typed in the hex view's jump dialog. Hex: 0x400, $400, #400,
 * 400h, any a-f digit (1F0) or a leading zero (0000400, as the offset
 * column shows it, never octal); otherwise decimal (1024). Spaces around
 * are ignored. False: not a number, or past 64 bits. */
static bool parse_hex_offset(const char *s, unsigned long long *out) {
    char d[40];
    size_t n = 0;
    while (*s == ' ' || *s == '\t') s++;
    int base = 0;                                   /* 0: not decided yet */
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) { s += 2; base = 16; }
    else if (*s == '$' || *s == '#')                { s++;    base = 16; }
    for (; *s; s++) {
        if (n + 1 >= sizeof d) return false;
        d[n++] = *s;
    }
    while (n && (d[n - 1] == ' ' || d[n - 1] == '\t')) n--;
    if (n && !base && (d[n - 1] == 'h' || d[n - 1] == 'H')) { n--; base = 16; }
    d[n] = '\0';
    if (!n) return false;
    bool letters = false;
    for (size_t i = 0; i < n; i++) {
        if (!isxdigit((unsigned char)d[i])) return false;
        if (!isdigit((unsigned char)d[i])) letters = true;
    }
    if (!base) base = (letters || (d[0] == '0' && n > 1)) ? 16 : 10;
    if (base == 10 && letters) return false;
    errno = 0;
    char *end;
    unsigned long long v = strtoull(d, &end, base);
    if (errno || *end) return false;
    *out = v;
    return true;
}

static void dialog_confirm(void) {
    Pane *ap = E.panes[E.active];
    switch (E.mode) {

        case MODE_HEX_JUMP: {
            unsigned long long off;
            if (!ap->hex || !E.dialog_buf[0]) {
                /* nothing typed: just close */
            } else if (!parse_hex_offset(E.dialog_buf, &off)) {
                snprintf(E_notify, sizeof E_notify,
                         "Not an offset: \"%.40s\" (1024, 0x400, 400h, 1F0)", E.dialog_buf);
            } else if (off >= ap->hex->data_len) {
                snprintf(E_notify, sizeof E_notify, "Offset 0x%llX past the end (%zu bytes, last 0x%zX)",
                         off, ap->hex->data_len, ap->hex->data_len ? ap->hex->data_len - 1 : 0);
            } else {
                ap->hex->cursor = (size_t)off;
                ap->hex->nibble = 0;
                hex_scroll_to_cursor(ap->hex, ap->win_h);
            }
            E.mode = MODE_NORMAL;
            full_redraw(true);
            return;
        }

        case MODE_HEX_SEARCH: {
            if (!ap->hex) { E.mode = MODE_NORMAL; return; }
            HexPane *h = ap->hex;
            if (strcmp(E.dialog_buf, h->search_query) != 0) {
                hex_search_ascii(h, E.dialog_buf);
                if (h->search_count > 0) {
                    h->search_current = 0;
                    h->cursor = h->search_results[0];
                    hex_scroll_to_cursor(h, ap->win_h);
                }
            } else if (h->search_count > 0) {
                h->search_current = (h->search_current + 1) % h->search_count;
                h->cursor = h->search_results[h->search_current];
                hex_scroll_to_cursor(h, ap->win_h);
            }
            full_redraw(true);
            return;
        }

        case MODE_TABLE_SEARCH:
            if (ap->table && !tbl_search(ap->table, E.dialog_buf, true))
                snprintf(E_notify, sizeof E_notify, "Not found: %.200s", E.dialog_buf);
            break;

        case MODE_TABLE_EDIT:
            if (ap->table) {
                char val[sizeof E.dialog_buf];
                size_t o = 0;
                for (const char *c = E.dialog_buf; *c && o + 1 < sizeof val; c++) {
                    if (edit_escaped && c[0] == '\\' && c[1] == 'n')  { val[o++] = '\n'; c++; }
                    else if (edit_escaped && c[0] == '\\' && c[1] == '\\') { val[o++] = '\\'; c++; }
                    else val[o++] = *c;
                }
                val[o] = '\0';
                pane_table_edit(ap, val);
                if (E.hl && E.hl->visible) E.hl->dirty = true;
            }
            edit_escaped = false;
            break;

        case MODE_MEM_INPUT:
            E.mode = MODE_NORMAL;
            mem_ui_dialog_done(mem_dialog_kind, E.dialog_buf);
            return;

        case MODE_DOC_SEARCH:
            if (ap->doc && !doc_search(ap->doc, E.dialog_buf, true))
                snprintf(E_notify, sizeof E_notify, "Not found: %.200s", E.dialog_buf);
            break;

        case MODE_SAVE_DIALOG: {
            bool was_url = ap->url[0] != '\0';
            bool ok = pane_save_file(ap, E.dialog_buf);
            if (ok && was_url) {          /* the fetched page now lives in that file */
                if (ap->hex_mode && ap->hex)
                    snprintf(ap->hex->filename, sizeof ap->hex->filename, "%s", E.dialog_buf);
                ap->url[0] = ap->url_name[0] = '\0';
                if (E.tree) ft_reload(E.tree);
                snprintf(E_notify, sizeof E_notify, "Saved to %.200s", E.dialog_buf);
            } else if (!ok && !E_notify[0]) {
                snprintf(E_notify, sizeof E_notify, "Could not save to %.200s", E.dialog_buf);
            }
            force_full_dirty();
            break;
        }

        case MODE_TABLE_EXPORT:
            if (ap->table) {
                char msg[256];
                pane_table_export(ap, E.dialog_buf, msg, sizeof msg);
                snprintf(E_notify, sizeof E_notify, "%s", msg);
                if (E.tree) ft_reload(E.tree);
            }
            break;

        case MODE_OPEN_DIALOG:
            gb_free(ap->buf);  ap->buf = gb_new(GAP_DEFAULT);
            li_free(ap->li);   ap->li  = li_new();
            syn_free(ap->syn); ap->syn = syn_new(LANG_C);
            ap->cursor = 0;
            pane_open_file(ap, E.dialog_buf);
            if (E.finfo && E.finfo->visible)
                fi_analyze(E.finfo, ap->filename);
            if (E.hl && E.hl->visible)
                E.hl->dirty = true;
            layout_windows();
            force_full_dirty();
            break;

        case MODE_SEARCH_DIALOG:
            if (strcmp(E.dialog_buf, ap->search.query) != 0) {
                str_copy(ap->search.query, sizeof ap->search.query,     E.dialog_buf);
                search_find(&ap->search, ap->buf);
                if (ap->search.count > 0) {
                    ap->search.current = 0;
                    ap->cursor = ap->search.matches[0];
                    li_rebuild(ap->li, ap->buf);
                    pane_move_cursor(ap, 0, 0);
                }
            } else {
                pane_search_next(ap);
            }
            
            snprintf(ap->syn->search_word, sizeof ap->syn->search_word, "%s", ap->search.query);
            syn_mark_dirty_from(ap->syn, 0);
            full_redraw(true);
            return;

        case MODE_GOTO_LINE: {
            long l = atol(E.dialog_buf);
            if (l > 0) pane_move_to_line_col(ap, (size_t)(l - 1), 0);
            break;
        }

        default: break;
    }
    E.mode = MODE_NORMAL;
}

/* ─── F1 field: open a path, fetch a URL ──────────────────────────
 * A URL is downloaded with curl into a private temporary folder, only so
 * that the usual detection (extension, table, image, document...) applies.
 * Text lands in the buffer and the temporary file is removed at once: the
 * page has no file until ^S saves it. Pictures, PDFs, databases and hex
 * views need their bytes on disk: those stay in the folder until exit. */

static char url_tmp_dir[4096];
static int  url_tmp_seq = 0;

static const char *url_tmpdir(void) {
    if (url_tmp_dir[0]) return url_tmp_dir;
#ifdef _WIN32
    char sub[32];                                   /* %LOCALAPPDATA%\abyss\url-PID */
    snprintf(sub, sizeof sub, "url-%d", (int)getpid());
    if (!win_apppath(url_tmp_dir, sizeof url_tmp_dir, sub)) return NULL;
    if (mkdir(url_tmp_dir) != 0 && errno != EEXIST) { url_tmp_dir[0] = '\0'; return NULL; }
#else
    const char *t = getenv("TMPDIR");
    if (!t || !*t) t = "/tmp";
    snprintf(url_tmp_dir, sizeof url_tmp_dir, "%s/abyss-url-XXXXXX", t);
    if (!mkdtemp(url_tmp_dir)) { url_tmp_dir[0] = '\0'; return NULL; }
#endif
    return url_tmp_dir;
}

static void url_tmp_cleanup(void) {
    if (!url_tmp_dir[0]) return;
    DIR *d = opendir(url_tmp_dir);
    if (d) {
        struct dirent *de;
        while ((de = readdir(d))) {
            if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
            char f[4600];
            snprintf(f, sizeof f, "%s/%s", url_tmp_dir, de->d_name);
            unlink(f);
        }
        closedir(d);
    }
    rmdir(url_tmp_dir);
    url_tmp_dir[0] = '\0';
}

/* extension for a Content-Type, when the URL itself gives none */
static const char *ctype_ext(const char *ct) {
    static const struct { const char *t, *e; } map[] = {
        { "text/html", ".html" }, { "application/xhtml", ".html" },
        { "application/json", ".json" }, { "+json", ".json" },
        { "application/x-ndjson", ".jsonl" },
        { "text/csv", ".csv" }, { "text/tab-separated", ".tsv" },
        { "javascript", ".js" }, { "text/css", ".css" },
        { "text/markdown", ".md" }, { "application/sql", ".sql" },
        { "image/svg", ".svg" }, { "xml", ".xml" },
        { "image/png", ".png" }, { "image/jpeg", ".jpg" }, { "image/gif", ".gif" },
        { "image/webp", ".webp" }, { "image/bmp", ".bmp" }, { "image/x-icon", ".ico" },
        { "application/pdf", ".pdf" }, { "sqlite", ".db" },
        { "x-python", ".py" }, { "x-sh", ".sh" }, { "x-c", ".c" },
        { "text/plain", ".txt" },
        { NULL, NULL }
    };
    if (!ct) return "";
    for (int i = 0; map[i].t; i++) {
        size_t n = strlen(map[i].t);
        for (const char *c = ct; *c; c++)
            if (!strncasecmp(c, map[i].t, n)) return map[i].e;
    }
    return "";
}

/* local name for a URL: the last part of its path, without ?query */
static void url_basename(const char *url, char *out, size_t sz) {
    const char *p = strstr(url, "://");
    p = p ? p + 3 : url;
    const char *path = strchr(p, '/');
    char name[256] = "";
    if (path) {
        size_t n = strcspn(path, "?#");
        const char *end = path + n;
        const char *b = end;
        while (b > path && b[-1] != '/') b--;
        snprintf(name, sizeof name, "%.*s", (int)(end - b), b);
    }
    for (char *c = name; *c; c++)
        if (*c == '\\' || *c == ':' || *c == '*' || *c == '"' || *c == '<' ||
            *c == '>' || *c == '|' || (unsigned char)*c < 32) *c = '_';
    if (!name[0] || !strcmp(name, ".") || !strcmp(name, "..")) snprintf(name, sizeof name, "index");
    snprintf(out, sz, "%s", name);
}

static void status_flash(const char *msg) {
    if (!E.status_win) return;
    wbkgdset(E.status_win, ' ' | COLOR_PAIR(COLOR_PAIR_STATUS));
    werase(E.status_win);
    wattron(E.status_win, COLOR_PAIR(COLOR_PAIR_STATUS) | A_BOLD);
    mvwaddnstr(E.status_win, 0, 1, msg, getmaxx(E.status_win) - 2);
    wattroff(E.status_win, COLOR_PAIR(COLOR_PAIR_STATUS) | A_BOLD);
    wrefresh(E.status_win);
}

static void pane_reset_for_open(Pane *p) {
    gb_free(p->buf);  p->buf = gb_new(GAP_DEFAULT);
    li_free(p->li);   p->li  = li_new();
    syn_free(p->syn); p->syn = syn_new(LANG_C);
    p->cursor = 0;
}

static void after_open(const char *path) {
    if (E.finfo && E.finfo->visible) fi_analyze(E.finfo, path);
    if (E.hl && E.hl->visible) E.hl->dirty = true;
    layout_windows();
    force_full_dirty();
}

static bool fetch_url(Pane *ap, const char *url_in) {
    char url[2048];
    if (!strncasecmp(url_in, "www.", 4)) snprintf(url, sizeof url, "https://%s", url_in);
    else                                 snprintf(url, sizeof url, "%s", url_in);

    if (!proc_have("curl")) {
        snprintf(E_notify, sizeof E_notify, "curl not found: install it to open URLs");
        return false;
    }
    const char *dir = url_tmpdir();
    if (!dir) {
        snprintf(E_notify, sizeof E_notify, "Cannot create a temporary folder: %.150s", strerror(errno));
        return false;
    }
    char tmp[4600];
    snprintf(tmp, sizeof tmp, "%s/%d.download", dir, ++url_tmp_seq);

    char flash[300];
    snprintf(flash, sizeof flash, "Fetching %.250s ...", url);
    status_flash(flash);

    char *argv[] = { "curl", "-sSL", "--max-time", "60", "-o", tmp,
                     "-w", "%{http_code} %{content_type}", url, NULL };
    char *out = NULL; size_t olen = 0;
    int rc = proc_capture(argv, &out, &olen);
    int http = 0;
    char ctype[200] = "";
    if (out) sscanf(out, "%d %199[^\n]", &http, ctype);
    free(out);
    if (rc != 0) {
        unlink(tmp);
        const char *why = rc == 6 ? "could not resolve the host" : rc == 7 ? "could not connect"
                        : rc == 28 ? "timed out" : rc == 35 || rc == 60 ? "SSL / certificate error"
                        : rc == 3 ? "malformed URL" : rc == 127 ? "curl could not start" : NULL;
        if (why) snprintf(E_notify, sizeof E_notify, "curl: %s (%.180s)", why, url);
        else     snprintf(E_notify, sizeof E_notify, "curl failed (code %d): %.180s", rc, url);
        return false;
    }

    /* the name decides the view: the URL's own, or one from the Content-Type */
    char name[256];
    url_basename(url, name, sizeof name);
    const char *dot = strrchr(name, '.');
    const char *ce  = ctype_ext(ctype);
    bool html = !strcmp(ce, ".html");
    if (*ce && (!dot || (html && strcasecmp(dot, ".html") && strcasecmp(dot, ".htm")))) {
        size_t l = strlen(name);
        snprintf(name + l, sizeof name - l, "%s", ce);
    }
    char local[4900];
    snprintf(local, sizeof local, "%s/%d_%s", dir, url_tmp_seq, name);
    if (rename(tmp, local) != 0) snprintf(local, sizeof local, "%s", tmp);

    pane_reset_for_open(ap);
    pane_open_file(ap, local);
    E_notify[0] = '\0';
    snprintf(ap->url, sizeof ap->url, "%s", url);
    snprintf(ap->url_name, sizeof ap->url_name, "%s", name);

    bool on_disk = ap->binary_view || ap->hex_mode || (ap->table && ap->table->sqlite);
    if (!on_disk) {                   /* text: in memory only, no file behind it */
        unlink(local);
        ap->filename[0] = '\0';
        ap->modified    = true;
    }
    if (http >= 400)
        snprintf(E_notify, sizeof E_notify, "HTTP %d — page shown anyway  (^S to save it)", http);
    else
        snprintf(E_notify, sizeof E_notify, "%s%.150s  (%s%s)", on_disk ? "" : "Fetched ", url,
                 ctype[0] ? ctype : "unknown type",
                 on_disk ? ", read-only temporary copy" : ", not saved: ^S to keep it");
    after_open(ap->filename[0] ? ap->filename : "");
    return true;
}

/* Opens `path` from the tree in the active pane; the tree follows its folder. */
static void tree_open_path(const char *open_path) {
    Pane *ap2 = E.panes[E.active];
    pane_reset_for_open(ap2);
    pane_open_file(ap2, open_path);

    char tmp[4096];
    snprintf(tmp, sizeof tmp, "%s", open_path);
    char *slash = strrchr(tmp, '/');
#ifdef _WIN32
    char *bslash = strrchr(tmp, '\\');          /* path typed as C:\dir\file */
    if (bslash && (!slash || bslash > slash)) slash = bslash;
    if (slash == tmp + 2 && tmp[1] == ':') slash++;   /* keep "C:\" whole */
#endif
    if (slash && slash != tmp) {
        *slash = '\0';
        char resolved[4096];
        if (realpath(tmp, resolved))
            snprintf(E.tree->cwd, sizeof E.tree->cwd, "%s", resolved);
        E.tree->query[0] = '\0';
        ft_reload(E.tree);
    }
    E.tree_focus = false;
    after_open(open_path);
}

/* Enter in the tree field */
static void tree_query_submit(void) {
    FileTree *ft = E.tree;
    char q[2048];
    const char *b = ft->query;
    while (*b == ' ') b++;
    snprintf(q, sizeof q, "%s", b);
    size_t n = strlen(q);
    while (n && (q[n - 1] == ' ' || q[n - 1] == '\n' || q[n - 1] == '\r')) q[--n] = '\0';
    /* pasted / dragged paths often come quoted */
    if (n >= 2 && (q[0] == '\'' || q[0] == '"') && q[n - 1] == q[0]) {
        memmove(q, q + 1, n - 2); q[n - 2] = '\0'; n -= 2;
    }
    if (!n) { ft_query_set(ft, ""); return; }

    if (!strncasecmp(q, "http://", 7) || !strncasecmp(q, "https://", 8) ||
        !strncasecmp(q, "ftp://", 6) || !strncasecmp(q, "ftps://", 7) ||
        !strncasecmp(q, "www.", 4)) {
        if (fetch_url(E.panes[E.active], q)) {
            ft_query_set(ft, "");
            E.tree_focus = false;
        }
        return;
    }

    if (ft_query_is_filter(q)) {          /* filter: open what is selected */
        if (!ft->count) { snprintf(E_notify, sizeof E_notify, "No name matches \"%.200s\"", q); return; }
        FTEntry *e = &ft->entries[ft->selected];
        char full[4400];
        snprintf(full, sizeof full, "%s/%s", ft->cwd, e->name);
        bool dir = e->is_dir;
        ft_query_set(ft, "");
        if (dir) {
            char r[4096];
            if (realpath(full, r)) snprintf(ft->cwd, sizeof ft->cwd, "%s", r);
            ft->selected = 0; ft->scroll = 0;
            ft_reload(ft);
        } else {
            tree_open_path(full);
        }
        return;
    }

    /* a path: absolute, ~, relative to the folder shown, or file:// */
    char path[4400];
    const char *home = home_dir();
    if (!strncasecmp(q, "file://", 7)) {
        const char *fp = q + 7;
#ifdef _WIN32
        if (fp[0] == '/' && isalpha((unsigned char)fp[1]) && fp[2] == ':') fp++;  /* file:///C:/x */
#endif
        snprintf(path, sizeof path, "%s", fp);
    }
    else if (q[0] == '~' && home)      snprintf(path, sizeof path, "%s%s", home, q + 1);
    else if (q[0] == '/' || q[0] == '\\' || (isalpha((unsigned char)q[0]) && q[1] == ':'))
        snprintf(path, sizeof path, "%s", q);
    else snprintf(path, sizeof path, "%s/%s", ft->cwd, q);

    struct stat st;
    if (stat(path, &st) != 0) {
        snprintf(E_notify, sizeof E_notify, "Not found: %.220s", path);
        return;
    }
    ft_query_set(ft, "");
    if (S_ISDIR(st.st_mode)) {
        char r[4096];
        if (realpath(path, r)) str_copy(ft->cwd, sizeof ft->cwd, r);
        else                   str_copy(ft->cwd, sizeof ft->cwd, path);
        ft->selected = 0; ft->scroll = 0;
        ft_reload(ft);
    } else {
        tree_open_path(path);
    }
}

/* Keys for the tree field; true when the key was used. */
static bool tree_query_key(int key) {
    FileTree *ft = E.tree;
    size_t len = strlen(ft->query);
    if ((key >= 32 && key < 127) || (key >= 128 && key < 256)) {
        if (len + 1 < sizeof ft->query) {
            char q[sizeof ft->query];
            snprintf(q, sizeof q, "%s%c", ft->query, (char)key);
            ft_query_set(ft, q);
        }
        return true;
    }
    if (key == '\t') {                        /* path completion */
        if (len) ft_query_complete(ft);
        return len > 0;
    }
    if (!len) return false;
    switch (key) {
        case KEY_BACKSPACE: case 127: case '\b': {
            char q[sizeof ft->query];
            snprintf(q, sizeof q, "%s", ft->query);
            size_t k = len;
            do k--; while (k > 0 && ((unsigned char)q[k] & 0xC0) == 0x80);
            q[k] = '\0';
            ft_query_set(ft, q);
            return true;
        }
        case 27: case 'u' & 0x1f:
            ft_query_set(ft, "");
            return true;
        case '\n': case '\r': case KEY_ENTER:
            tree_query_submit();
            return true;
        default:
            return false;
    }
}

/* ^S / ^O on a buffer with no file yet (a fetched page): a name to start from */
static const char *save_suggestion(const Pane *p, char *out, size_t sz) {
    if (p->filename[0]) return p->filename;
    if (!p->url_name[0]) return NULL;
    char cwd[4096] = ".";
    if (E.tree) snprintf(cwd, sizeof cwd, "%s", E.tree->cwd);
    else if (!getcwd(cwd, sizeof cwd)) snprintf(cwd, sizeof cwd, ".");
    snprintf(out, sz, "%s/%s", cwd, p->url_name);
    return out;
}

/* F9: opens the static analysis view on the file behind the pane (the
 * bytes on disk, never the unsaved buffer), or closes it. The analysis
 * is kept while hidden, so F9 again shows it at once unless the file
 * changed on disk. */
static void dis_toggle(Pane *ap) {
    if (ap->dis_mode) { ap->dis_mode = false; force_full_dirty(); return; }
    const char *path = ap->hex_mode && ap->hex && ap->hex->filename[0] ? ap->hex->filename : ap->filename;
    if (ap->url[0]) path = "";                     /* fetched page: nothing on disk */
    char err[300] = "";
#ifdef HAVE_CAPSTONE
    if (path[0] && !ap->dis) {                     /* first analysis: may take a moment */
        snprintf(E_notify, sizeof E_notify, "Analysing %.200s...", path);
        render_status();
        doupdate();
    }
#endif
    if (!dis_open(&ap->dis, path, err, sizeof err)) {
        snprintf(E_notify, sizeof E_notify, "F9: %.240s", err);
        return;
    }
    E_notify[0] = '\0';
    ap->dis_mode = true;
    ap->mem_mode = false;
    if (ap->modified) snprintf(E_notify, sizeof E_notify, "F9: the file on disk is analysed, not the unsaved changes");
    force_full_dirty();
}

/* F9 toggle and the keys of the F9 view in pane p; false when the key is
 * not for it (p not in the view, or F8, which switches to the memory
 * editor) */
static bool dis_pane_key(Pane *p, int key) {
    if (key == KEY_F(9)) { dis_toggle(p); return true; }
    if (!p->dis_mode || key == KEY_F(8)) return false;
    if (key == ('q' & 0x1f)) { E.running = false; return true; }
    if (key == ('a' & 0x1f)) { keycfg_open(); return true; }
    if (key == ('e' & 0x1f)) { editor_focus_next(); return true; }
    if (!dis_key(p->dis, key, p->win_h) && key == 27) {
        p->dis_mode = false;
        force_full_dirty();
    }
    return true;
}

/* ^L: the console opens in its own column of the split (empty before any
 * run, else the output of this file or of the running program), where it
 * stays open (Enter and the end of the program no longer close it); ^L
 * typed in that console puts it back below. Once docked: split the pane. */
static void split_key(void) {
    if (!E.out_docked) {
        if (!E.out_visible) {
            int i = run_active() ? out_run : out_find(E.panes[E.active]->filename);
            if (i >= 0) out_show(i);
            E.out_scroll = 0;
        }
        E.out_visible = true;
        E.out_docked  = true;
        E.out_follow  = true;
    } else if (E.out_docked && E.out_focus) {
        E.out_docked = false;
    } else {
        editor_split();
        E.out_focus = false;
    }
    layout_windows();
    force_full_dirty();
}

static void handle_key_normal(int key) {
    /* ^A (shortcut settings), whatever the view */
    if (key == ('a' & 0x1f)) { keycfg_open(); return; }
    /* ^L with the console on screen or typed into: whatever the view */
    if (key == ('l' & 0x1f) && (!E.out_docked || E.out_focus)) { split_key(); return; }
    /* ^X: cuts a selection of the text; otherwise the console of this file */
    if (key == ('x' & 0x1f)) {
        Pane *xp = E.panes[E.active];
        bool cut = !E.tree_focus && !E.hl_focus && !finfo_focus && !E.out_focus &&
                   pane_text_view(xp) && xp->sel_active;
        if (!cut) { console_toggle(); return; }
    }

    if (key == KEY_F(1)) {
        if (E.tree) {
            E.tree->visible = !E.tree->visible;
            E.tree_focus    = E.tree->visible;
        }
        layout_windows();
        force_full_dirty();
        return;
    }

    if (key == KEY_F(3)) {
        if (E.finfo) {
            if (!E.finfo->visible) {
                E.finfo->visible = true;
                finfo_focus      = true;
                Pane *ap2  = E.panes[E.active];
                const char *fpath = ap2->hex_mode && ap2->hex
                                    ? ap2->hex->filename : ap2->filename;
                fi_analyze(E.finfo, fpath);
            } else {
                E.finfo->visible    = false;
                finfo_focus         = false;
                E.finfo->scroll_row = 0;
            }
        }
        layout_windows();
        force_full_dirty();
        return;
    }

    
    if (key == KEY_F(4)) {
        if (E.hl) {
            if (!E.hl->visible) {
                E.hl->visible = true;
                E.hl->dirty   = true;
                E.hl_focus    = true;
                Pane *ap2 = E.panes[E.active];
                if (!ap2->hex_mode)
                    hl_scan(E.hl, ap2->buf);
            } else {
                E.hl->visible = false;
                E.hl_focus    = false;
            }
        }
        layout_windows();
        force_full_dirty();
        return;
    }

    /* F9: static analysis of the file behind this pane (read-only). Taken
     * before the F3 / F4 panels, which would otherwise swallow its keys
     * (Tab cycles the F9 screens, j/k move in them). The file tree keeps
     * the keys while it has the focus (F1). F8 falls through to the
     * memory editor below. */
    if (!(E.tree_focus && E.tree && E.tree->visible) && dis_pane_key(E.panes[E.active], key))
        return;

    if (finfo_focus && E.finfo && E.finfo->visible) {
        if (key == KEY_DOWN || key == 'j') { E.finfo->scroll_row++;                        return; }
        if (key == KEY_UP   || key == 'k') { if (E.finfo->scroll_row > 0) E.finfo->scroll_row--; return; }
        if (key == '\t') { finfo_focus = false; return; }
    }
    if (!E.finfo || !E.finfo->visible) finfo_focus = false;

    
    if (E.hl_focus && E.hl && E.hl->visible) {
        if (key == KEY_DOWN || key == 'j') { E.hl->scroll++;                        return; }
        if (key == KEY_UP   || key == 'k') { if (E.hl->scroll > 0) E.hl->scroll--; return; }
        if (key == '\t') { E.hl_focus = false; return; }
        return;
    }
    if (!E.hl || !E.hl->visible) E.hl_focus = false;


    if (key == '\t' && E.hl && E.hl->visible && !E.hl_focus && !E.tree_focus) {
        E.hl_focus = true;
        return;
    }


    if (E.tree_focus && E.tree && E.tree->visible) {
        if (tree_query_key(key)) return;
        char open_path[4096] = "";
        bool consumed = ft_handle_key(E.tree, key, open_path, sizeof open_path);
        if (open_path[0]) tree_open_path(open_path);
        if (consumed) return;
    }

    Pane *ap = E.panes[E.active];

    /* F9 while the file tree has the focus: once the tree passed the key on */
    if (dis_pane_key(ap, key)) return;

    /* F8: memory editor in this pane (process list, then scans) */
    if (key == KEY_F(8)) {
        ap->mem_mode = !ap->mem_mode;
        if (ap->mem_mode) { mem_ui_enter(); ap->dis_mode = false; }
        force_full_dirty();
        return;
    }
    if (ap->mem_mode) {
        if (key == ('q' & 0x1f)) { E.running = false; return; }
        if (key == ('a' & 0x1f)) { keycfg_open(); return; }
        if (key == ('e' & 0x1f)) { editor_focus_next(); return; }
        if (!mem_ui_key(key, ap->win_h) && key == 27) {   /* Esc on an empty process list */
            ap->mem_mode = false;
            force_full_dirty();
            return;
        }
        char fill[256];
        int k = mem_ui_dialog(mem_dialog_title, sizeof mem_dialog_title, fill, sizeof fill);
        if (k) { mem_dialog_kind = k; open_dialog(MODE_MEM_INPUT, fill); }
        return;
    }

    /* Image view: nothing to edit; F2 opens the bytes in the hex view. */
    if (ap->img_mode && ap->img) {
        if (key == ('q' & 0x1f)) { E.running = false; return; }
        if (key == ('a' & 0x1f)) { keycfg_open(); return; }
        if (key == 'r' || key == 'R') { img_reload(ap->img); return; }
        if (key == 'd' || key == 'D') { img_toggle_dither(ap->img); return; }
        if (key == ('l' & 0x1f)) { split_key(); return; }
        if (key == ('e' & 0x1f)) { editor_focus_next(); return; }
        if (key == KEY_F(2)) {
            if (!ap->hex) ap->hex = hex_new();
            hex_load(ap->hex, ap->filename);
            ap->img_mode = false;
            ap->hex_mode = true;
            force_full_dirty();
        }
        return;
    }

    /* Document view (Markdown preview, PDF, Word...). */
    if (ap->doc_mode && ap->doc) {
        DocView *dv = ap->doc;
        if (key == ('q' & 0x1f)) { E.running = false; return; }
        if (key == ('a' & 0x1f)) { keycfg_open(); return; }
        if (key == ('l' & 0x1f)) { split_key(); return; }
        if (key == ('e' & 0x1f)) { editor_focus_next(); return; }
        if (key == KEY_F(7) && !ap->binary_view) { ap->doc_mode = false; force_full_dirty(); return; }
        if (key == ('s' & 0x1f) && !ap->binary_view) {      /* the Markdown text behind the view */
            if (ap->filename[0]) pane_save_file(ap, NULL);
            return;
        }
        if (key == KEY_F(2) && ap->binary_view) {
            if (!ap->hex) ap->hex = hex_new();
            hex_load(ap->hex, ap->filename);
            ap->doc_mode = false;
            ap->hex_mode = true;
            force_full_dirty();
            return;
        }
        if (key == ('f' & 0x1f)) {
            open_dialog(MODE_DOC_SEARCH, dv->search[0] ? dv->search : NULL);
            return;
        }
        if (key == ('n' & 0x1f) || key == ('p' & 0x1f)) {
            if (dv->search[0] && !doc_search(dv, dv->search, key == ('n' & 0x1f)))
                snprintf(E_notify, sizeof E_notify, "Not found: %.200s", dv->search);
            return;
        }
        doc_handle_key(dv, key, ap->win_h);
        return;
    }

    if (ap->table_mode && ap->table) {
        TableView *tv = ap->table;
        if (key == ('q' & 0x1f)) { E.running = false; return; }
        if (tv->menu.open) { tbl_filter_menu_key(tv, key, ap->win_h); return; }
        if (key == ('a' & 0x1f)) { keycfg_open(); return; }
        if (key == KEY_F(6))     { ap->table_mode = false; force_full_dirty(); return; }
        if (key == KEY_F(2)) {
            ap->table_mode = false;
            if (ap->hex_mode) { force_full_dirty(); return; }
        } else {
            if (key == ('s' & 0x1f)) {
                char sug[4400];
                if (ap->filename[0]) pane_save_file(ap, NULL);
                else if (!tv->sqlite) open_dialog(MODE_SAVE_DIALOG, save_suggestion(ap, sug, sizeof sug));
                return;
            }
            if (key == 'w') {                    /* the rows shown, as a new file */
                if (tv->nsheets == 0) return;
                char sug[4400];
                tbl_export_suggest(ap, E.tree ? E.tree->cwd : NULL, sug, sizeof sug);
                open_dialog(MODE_TABLE_EXPORT, sug);
                return;
            }
            if (key == ('f' & 0x1f)) {
                open_dialog(MODE_TABLE_SEARCH, tv->search[0] ? tv->search : NULL);
                return;
            }
            if (key == ('n' & 0x1f) || key == ('p' & 0x1f)) {
                if (tv->search[0] && !tbl_search(tv, tv->search, key == ('n' & 0x1f)))
                    snprintf(E_notify, sizeof E_notify, "Not found: %.200s", tv->search);
                return;
            }
            if (key == '\n' || key == '\r' || key == KEY_ENTER || key == 'e' || key == 'i') {
                char why[192];
                if (!tbl_cell_editable(tv, why, sizeof why)) {
                    snprintf(E_notify, sizeof E_notify, "%s", why);
                    return;
                }
                const char *c = tbl_cell(tv, tv->row, tv->col);
                if (!c) c = "";
                edit_escaped = strchr(c, '\n') != NULL;
                char pre[sizeof E.dialog_buf];
                size_t o = 0;
                for (const char *k = c; *k && o + 2 < sizeof pre; k++) {
                    if (edit_escaped && *k == '\n')      { pre[o++] = '\\'; pre[o++] = 'n'; }
                    else if (edit_escaped && *k == '\\') { pre[o++] = '\\'; pre[o++] = '\\'; }
                    else if (*k != '\r')                 pre[o++] = *k;
                }
                pre[o] = '\0';
                if (strlen(c) >= sizeof E.dialog_buf - 1) {
                    snprintf(E_notify, sizeof E_notify, "Cell too long to edit here (%zu bytes): edit it in the text", strlen(c));
                    return;
                }
                open_dialog(MODE_TABLE_EDIT, pre);
                return;
            }
            if (key == 'v' || key == ' ') {
                const char *c = tbl_cell(tv, tv->row, tv->col);
                snprintf(E_notify, sizeof E_notify, "%.250s", c ? c : "(empty)");
                for (char *q = E_notify; *q; q++) if (*q == '\n' || *q == '\t') *q = ' ';
                return;
            }
            if (key == ('z' & 0x1f) || key == ('y' & 0x1f)) {
                if (tv->sqlite || tv->from_hex) {
                    snprintf(E_notify, sizeof E_notify, "Nothing to undo here");
                    return;
                }
                if (key == ('z' & 0x1f)) pane_undo(ap); else pane_redo(ap);
                pane_table_enter(ap);
                return;
            }
            tbl_handle_key(tv, key, ap->win_h);
            return;
        }
    }


    if (ap->hex_mode && ap->hex) {
        if (key == ('q' & 0x1f)) { E.running = false; return; }
        if (key == ('a' & 0x1f)) { keycfg_open(); return; }
        if (key == KEY_F(2)) {
            ap->hex_mode = false;
            if (ap->binary_view) {               /* back to the picture / document */
                if (ap->img) { ap->img_mode = true; img_reload(ap->img); }
                else         pane_doc_enter(ap);
            }
            force_full_dirty();
            return;
        }
        if (key == KEY_F(6))     { pane_table_enter(ap); return; }
        if (key == ('s' & 0x1f) && !ap->url[0]) { hex_save(ap->hex, NULL); return; }
        if (key == ('o' & 0x1f) || key == ('s' & 0x1f)) {
            char sug[4400];
            open_dialog(MODE_SAVE_DIALOG, ap->url[0] ? save_suggestion(ap, sug, sizeof sug)
                        : ap->hex->filename[0] ? ap->hex->filename : NULL);
            return;
        }
        if (key == ('j' & 0x1f)) { open_dialog(MODE_HEX_JUMP, NULL); return; }
        if (key == ('f' & 0x1f)) {
            open_dialog(MODE_HEX_SEARCH, ap->hex->search_query[0] ? ap->hex->search_query : NULL);
            return;
        }
        hex_handle_key(ap->hex, key, ap->win_h);
        return;
    }

    
    switch (key) {
        case KEY_UP:    pane_move_cursor(ap, -1,  0); break;
        case KEY_DOWN:  pane_move_cursor(ap,  1,  0); break;
        case KEY_LEFT:  pane_move_cursor(ap,  0, -1); break;
        case KEY_RIGHT: pane_move_cursor(ap,  0,  1); break;
        case KEY_PPAGE: pane_move_cursor(ap, -(ap->win_h > 2 ? ap->win_h - 1 : 1), 0); break;
        case KEY_NPAGE: pane_move_cursor(ap,  (ap->win_h > 2 ? ap->win_h - 1 : 1), 0); break;

        case KEY_HOME: {
            size_t ls = li_line_start(ap->li, ap->cursor_line);
            ap->cursor     = ls;
            ap->scroll_col = 0;
            pane_move_cursor(ap, 0, 0);
            break;
        }
        case KEY_END: {
            size_t nl = li_line_count(ap->li);
            size_t le = (ap->cursor_line + 1 < nl)
                        ? li_line_start(ap->li, ap->cursor_line + 1) - 1
                        : gb_len(ap->buf);
            ap->cursor = le;
            pane_move_cursor(ap, 0, 0);
            break;
        }

        case KEY_BACKSPACE: case 127: case '\b': pane_delete_char(ap);    break;
        case KEY_DC:
            if (ap->syn->search_word[0]) pane_search_prev(ap);
            else                         pane_delete_forward(ap);
            break;
        case '\n': case '\r':                    pane_insert_char(ap, '\n'); break;
        case '\t': {                     /* spaces up to the next INDENT_W stop */
            size_t n = INDENT_W - ap->cursor_col % INDENT_W;
            pane_insert_str(ap, "        ", n);
            break;
        }

        case 'o' & 0x1f: {
            char sug[4400];
            open_dialog(MODE_SAVE_DIALOG, save_suggestion(ap, sug, sizeof sug));
            break;
        }
        case 's' & 0x1f:
            if (ap->filename[0]) pane_save_file(ap, NULL);
            else {
                char sug[4400];
                open_dialog(MODE_SAVE_DIALOG, save_suggestion(ap, sug, sizeof sug));
            }
            break;
        case 'z' & 0x1f: pane_undo(ap);  break;
        case 'y' & 0x1f: pane_redo(ap);  break;
        case 'c' & 0x1f: pane_copy(ap);  break;
        case 'x' & 0x1f: pane_cut(ap);   break;
        case 'v' & 0x1f: pane_paste(ap); break;
        case 'k' & 0x1f: pane_kill_whole_line(ap); break;
        case 't' & 0x1f: pane_kill_whole_line(ap); break;
        case 'f' & 0x1f:
            open_dialog(MODE_SEARCH_DIALOG, ap->search.query[0] ? ap->search.query : NULL);
            break;
        case 'n' & 0x1f: pane_search_next(ap); break;
        case 'p' & 0x1f: pane_search_prev(ap); break;
        case 'b' & 0x1f:
            build_tap_pending = true;          /* resolved by the main loop */
            break;

        case KEY_F(5):
            build_menu_open();
            break;
        case KEY_F(6):
            pane_table_enter(ap);
            break;
        case KEY_F(7):
            pane_doc_enter(ap);
            break;
        case 'r' & 0x1f:
            ap->show_line_numbers = !ap->show_line_numbers;
            pane_set_window(ap, ap->win, ap->win_y, ap->win_x, ap->win_h, ap->win_w);
            pane_scroll_to_cursor(ap);
            break;
        case 'w' & 0x1f:
            pane_wipe_file(ap);
            if (E.hl && E.hl->visible) E.hl->dirty = true;
            break;
        case 'l' & 0x1f: split_key(); break;
        case 'e' & 0x1f: editor_focus_next(); break;
        case 'g' & 0x1f: open_dialog(MODE_GOTO_LINE, NULL); break;
        case 'a' & 0x1f: keycfg_open(); break;

        case 'd' & 0x1f:
            pane_beautify(ap);
            force_full_dirty();
            break;

        case KEY_F(2):
            if (!ap->hex) ap->hex = hex_new();
            if (ap->filename[0]) hex_load(ap->hex, ap->filename);
            ap->hex_mode = true;
            force_full_dirty();
            break;

        case 'q' & 0x1f: E.running = false; break;

        case KEY_SLEFT:
            if (!ap->sel_active) { ap->sel_active = true; ap->sel_anchor = ap->cursor; }
            pane_move_cursor(ap, 0, -1); break;
        case KEY_SRIGHT:
            if (!ap->sel_active) { ap->sel_active = true; ap->sel_anchor = ap->cursor; }
            pane_move_cursor(ap, 0,  1); break;
        case KEY_SR:
            if (!ap->sel_active) { ap->sel_active = true; ap->sel_anchor = ap->cursor; }
            pane_move_cursor(ap, -1, 0); break;
        case KEY_SF:
            if (!ap->sel_active) { ap->sel_active = true; ap->sel_anchor = ap->cursor; }
            pane_move_cursor(ap,  1, 0); break;


        case 27:
            ap->sel_active = false;
            if (ap->search.query[0]) {
                ap->syn->search_word[0] = '\0';
                syn_mark_dirty_from(ap->syn, 0);
            }
            break;

        default:
            if (key >= 32 && key < 127)          pane_insert_char(ap, (char)key);
            else if (key >= 128 && key < 256)    pane_insert_char(ap, (char)key);
            
            if (E.hl && E.hl->visible) E.hl->dirty = true;
            break;
    }
}

static void handle_key_dialog(int key) {
    switch (key) {
        case '\n': case '\r': dialog_confirm(); break;
        case 27:
            if (E.mode == MODE_SEARCH_DIALOG) {
                Pane *ap = E.panes[E.active];
                ap->syn->search_word[0] = '\0';
                syn_mark_dirty_from(ap->syn, 0);
            }
            E.mode = MODE_NORMAL;
            break;
        case KEY_BACKSPACE: case 127: case '\b': dialog_backspace(); break;
        case KEY_DC:
            if (E.mode == MODE_SEARCH_DIALOG) {
                Pane *ap = E.panes[E.active];
                if (strcmp(E.dialog_buf, ap->search.query) != 0) {
                    str_copy(ap->search.query, sizeof ap->search.query, E.dialog_buf);
                    search_find(&ap->search, ap->buf);
                }
                snprintf(ap->syn->search_word, sizeof ap->syn->search_word, "%s", ap->search.query);
                syn_mark_dirty_from(ap->syn, 0);
                if (ap->search.count > 0) {
                    int idx = (int)ap->search.count - 1;
                    for (int i = (int)ap->search.count - 1; i >= 0; i--) {
                        if (ap->search.matches[i] < ap->cursor) { idx = i; break; }
                    }
                    ap->search.current = (idx + 1) % (int)ap->search.count;
                }
                pane_search_prev(ap);
                full_redraw(true);
            }
            break;
        case KEY_LEFT:
            if (E.dialog_cursor > 0) E.dialog_cursor--;
            while (E.dialog_cursor > 0 &&
                   utf8_is_continuation((unsigned char)E.dialog_buf[E.dialog_cursor])) E.dialog_cursor--;
            break;
        case KEY_RIGHT:
            if (E.dialog_cursor < strlen(E.dialog_buf)) E.dialog_cursor++;
            while (E.dialog_buf[E.dialog_cursor] &&
                   utf8_is_continuation((unsigned char)E.dialog_buf[E.dialog_cursor])) E.dialog_cursor++;
            break;
        case KEY_HOME:
            E.dialog_cursor = 0;
            break;
        case KEY_END:
            E.dialog_cursor = strlen(E.dialog_buf);
            break;
        case 'u' & 0x1f:                 /* clear the field */
            E.dialog_buf[0] = '\0';
            E.dialog_cursor = 0;
            break;
        case 'n' & 0x1f:
            if (E.mode == MODE_SEARCH_DIALOG) {
                dialog_confirm();
            }
            break;
        case 'p' & 0x1f:
            if (E.mode == MODE_SEARCH_DIALOG) {
                Pane *ap = E.panes[E.active];
                if (strcmp(E.dialog_buf, ap->search.query) != 0) {
                    snprintf(ap->search.query, sizeof ap->search.query, "%s", E.dialog_buf);
                    search_find(&ap->search, ap->buf);
                }
                snprintf(ap->syn->search_word, sizeof ap->syn->search_word, "%s", ap->search.query);
                syn_mark_dirty_from(ap->syn, 0);
                
                if (ap->search.count > 0) {
                    int idx = (int)ap->search.count - 1;
                    for (int i = (int)ap->search.count - 1; i >= 0; i--) {
                        if (ap->search.matches[i] < ap->cursor) { idx = i; break; }
                    }
                    

                    ap->search.current = (idx + 1) % (int)ap->search.count;
                }
                pane_search_prev(ap);
                full_redraw(true);
            }
            break;
        default:
            /* printable ASCII, and the bytes of UTF-8 characters */
            if ((key >= 32 && key < 127) || (key >= 128 && key < 256)) dialog_insert((char)key);
            break;
    }
}

void editor_init(void) {
    memset(&E, 0, sizeof E);
    pthread_mutex_init(&E.save_mutex, NULL);
    E.panes[0]   = pane_new();
    E.npanes     = 1;
    E.active     = 0;
    E.running    = true;
    keycfg_init();                  /* ^A: the shortcuts saved in the executable */
    E.tree       = ft_new();
    E.tree_focus = false;
    E.finfo      = fi_new();
    E.hl         = hl_new();
    E.hl_focus   = false;
    hl_progress_fn = hl_spinner_tick;
    mem_progress   = mem_scan_progress;
}

void editor_split(void) {
    if (E.npanes >= MAX_PANES) return;
    Pane *np = pane_new();
    Pane *ap = E.panes[E.active];
    if (ap->filename[0]) {
        pane_open_file(np, ap->filename);
        np->cursor      = ap->cursor;
        np->cursor_line = ap->cursor_line;
        np->cursor_col  = ap->cursor_col;
        np->scroll_line = ap->scroll_line;
    }
    E.panes[E.npanes++] = np;
    E.active = E.npanes - 1;
}

void editor_close_split(void) {
    if (E.npanes <= 1) return;
    if (E.panes[E.active]->win) {
        delwin(E.panes[E.active]->win);
        E.panes[E.active]->win = NULL;
    }
    pane_free(E.panes[E.active]);
    for (int i = E.active; i < E.npanes - 1; i++) E.panes[i] = E.panes[i + 1];
    E.npanes--;
    if (E.active >= E.npanes) E.active = E.npanes - 1;
}

void editor_focus_next(void)   { E.active = (E.active + 1) % E.npanes; }
void editor_resize_panes(void) { layout_windows(); }

void editor_cleanup(void) {
    for (int i = 0; i < E.npanes; i++) {
        if (E.panes[i]->win) delwin(E.panes[i]->win);
        pane_free(E.panes[i]);
    }
    if (E.title_win)  delwin(E.title_win);
    if (E.status_win) delwin(E.status_win);
    if (E.out_win)    delwin(E.out_win);
    if (E.out_div)    delwin(E.out_div);
    if (E.tree) {
        if (E.tree->win) delwin(E.tree->win);
        ft_free(E.tree);
    }
    if (E.finfo) fi_free(E.finfo);         /* fi_free deletes its window */
    if (E.hl)    hl_free(E.hl);            /* hl_free too                */
    E.finfo = NULL;
    E.hl    = NULL;
    run_stop();
    for (int i = 0; i < OUT_SLOTS; i++) { free(outs[i].text); outs[i].text = NULL; }
    E.out_text = NULL;
    pthread_mutex_destroy(&E.save_mutex);
    server_stop();
    mem_ui_shutdown();                     /* F8: detach, free the scans */
    url_tmp_cleanup();
}

#ifndef _WIN32
/* initscr() without its exit on a terminal it does not know. TERM unset, empty, or
 * found neither in the terminfo databases nor among the entries built into ncurses
 * (static build, static/build.sh): xterm-256color instead, said on stderr (seen after
 * the quit) and in the status bar, and passed on to the programs Abyss starts.
 * Otherwise exactly what initscr() does.
 * The entry is looked up with setupterm() first: a newterm() that fails loses the screen
 * it allocated (LeakSanitizer, ncurses 6.6). Declared here rather than through <term.h>,
 * whose capability macros (lines, columns...) would reach the whole file. */
struct term;
extern int setupterm(const char *, int, int *);
extern struct term *set_curterm(struct term *);
extern int del_curterm(struct term *);
static char term_note[96];            /* put in E_notify once the first file is open */
static void curses_start(void) {
    const char *t = getenv("TERM");
    int err = 0;
    bool known = t && *t && setupterm(t, fileno(stdout), &err) == OK;
    if (known) del_curterm(set_curterm(NULL));     /* only a lookup: newterm() reads it again */
    if (known && newterm(t, stdout, stdin)) { def_prog_mode(); return; }
    char was[64];
    snprintf(was, sizeof was, "%s", t && *t ? t : "(unset)");
    fprintf(stderr, "abyss: terminal type \"%s\" unknown (no terminfo entry): using xterm-256color\n", was);
    if (!newterm("xterm-256color", stdout, stdin)) {
        fprintf(stderr, "Error opening terminal: %s.\n", t && *t ? t : "unknown");
        exit(EXIT_FAILURE);
    }
    setenv("TERM", "xterm-256color", 1);
    def_prog_mode();
    snprintf(term_note, sizeof term_note, "Terminal \"%.40s\" unknown: shown as xterm-256color", was);
}
#endif

#ifdef _WIN32
/* wgetch() as on Linux: a typed character beyond ASCII comes as its UTF-8 bytes, one per
 * call (the console driver gives WIN_KEY_CHAR | its UTF-16 unit: winsize.c) */
static unsigned char key_q[4];
static int key_qn, key_qi;
static bool key_queued(void) { return key_qi < key_qn; }    /* the rest of a character, no wait */
static int key_read(WINDOW *w) {
    if (key_qi < key_qn) return key_q[key_qi++];
    for (;;) {
        int k = wgetch(w), n = win_key_utf8(k, key_q);
        if (n < 0) return k;
        if (n > 0) { key_qn = n; key_qi = 1; return key_q[0]; }
    }
}
#else
#  define key_read(w) wgetch(w)
#endif

#if !defined(_WIN32) && defined(NCURSES_VERSION)
/* Register common CSI and SS3 key encodings not already in this TERM's
 * terminfo (never overwriting or prefix-colliding with existing entries).
 * Under Kitty keyboard protocol (CSI > 1 u), terminals send CSI forms
 * (\033[A.., \033[H/F, \033[P/Q/13~/S) even when ncurses enables DECCKM
 * (smkx), while most terminfos only define SS3 (\033OA..). Registering
 * both CSI and SS3 variants also keeps arrow/navigation/function keys
 * working across terminals with mismatched TERM, tmux/screen, rxvt, st,
 * Linux console, macOS Terminal, Windows Terminal, and SSH. */
static void term_register_keys(void) {
    static const struct { const char *seq; int code; } map[] = {
        /* Arrows: CSI, SS3, and explicit param-1 forms */
        { "\033[A",     KEY_UP },     { "\033[B",     KEY_DOWN },
        { "\033[C",     KEY_RIGHT },  { "\033[D",     KEY_LEFT },
        { "\033OA",     KEY_UP },     { "\033OB",     KEY_DOWN },
        { "\033OC",     KEY_RIGHT },  { "\033OD",     KEY_LEFT },
        { "\033[1A",    KEY_UP },     { "\033[1B",    KEY_DOWN },
        { "\033[1C",    KEY_RIGHT },  { "\033[1D",    KEY_LEFT },
        { "\033[1;1A",  KEY_UP },     { "\033[1;1B",  KEY_DOWN },
        { "\033[1;1C",  KEY_RIGHT },  { "\033[1;1D",  KEY_LEFT },
        /* Shift + Arrows: xterm/Kitty/VTE, legacy xterm, SS3, rxvt */
        { "\033[1;2A",  KEY_SR },     { "\033[1;2B",  KEY_SF },
        { "\033[1;2C",  KEY_SRIGHT }, { "\033[1;2D",  KEY_SLEFT },
        { "\033[2A",    KEY_SR },     { "\033[2B",    KEY_SF },
        { "\033[2C",    KEY_SRIGHT }, { "\033[2D",    KEY_SLEFT },
        { "\033O2A",    KEY_SR },     { "\033O2B",    KEY_SF },
        { "\033O2C",    KEY_SRIGHT }, { "\033O2D",    KEY_SLEFT },
        { "\033O1;2A",  KEY_SR },     { "\033O1;2B",  KEY_SF },
        { "\033O1;2C",  KEY_SRIGHT }, { "\033O1;2D",  KEY_SLEFT },
        { "\033[a",     KEY_SR },     { "\033[b",     KEY_SF },
        { "\033[c",     KEY_SRIGHT }, { "\033[d",     KEY_SLEFT },
        /* Home / End / Insert / Delete / PgUp / PgDn / Backtab */
        { "\033[H",     KEY_HOME },   { "\033[F",     KEY_END },
        { "\033OH",     KEY_HOME },   { "\033OF",     KEY_END },
        { "\033[1~",    KEY_HOME },   { "\033[4~",    KEY_END },
        { "\033[7~",    KEY_HOME },   { "\033[8~",    KEY_END },
        { "\033[1;1H",  KEY_HOME },   { "\033[1;1F",  KEY_END },
        { "\033[2~",    KEY_IC },     { "\033[3~",    KEY_DC },
        { "\033[5~",    KEY_PPAGE },  { "\033[6~",    KEY_NPAGE },
        { "\033[Z",     KEY_BTAB },
        /* F1-F12: SS3, CSI (Kitty/xterm), VT220/rxvt, Linux console */
        { "\033OP",     KEY_F(1) },   { "\033OQ",     KEY_F(2) },
        { "\033OR",     KEY_F(3) },   { "\033OS",     KEY_F(4) },
        { "\033[P",     KEY_F(1) },   { "\033[Q",     KEY_F(2) },
        { "\033[R",     KEY_F(3) },   { "\033[S",     KEY_F(4) },
        { "\033[11~",   KEY_F(1) },   { "\033[12~",   KEY_F(2) },
        { "\033[13~",   KEY_F(3) },   { "\033[14~",   KEY_F(4) },
        { "\033[15~",   KEY_F(5) },   { "\033[17~",   KEY_F(6) },
        { "\033[18~",   KEY_F(7) },   { "\033[19~",   KEY_F(8) },
        { "\033[20~",   KEY_F(9) },   { "\033[21~",   KEY_F(10) },
        { "\033[23~",   KEY_F(11) },  { "\033[24~",   KEY_F(12) },
        { "\033[[A",    KEY_F(1) },   { "\033[[B",    KEY_F(2) },
        { "\033[[C",    KEY_F(3) },   { "\033[[D",    KEY_F(4) },
        { "\033[[E",    KEY_F(5) },
        /* Shift + F1-F12 (KEY_F(13)..KEY_F(24)) */
        { "\033[1;2P",  KEY_F(13) },  { "\033[1;2Q",  KEY_F(14) },
        { "\033[1;2R",  KEY_F(15) },  { "\033[13;2~", KEY_F(15) },
        { "\033[1;2S",  KEY_F(16) },
        { "\033O2P",    KEY_F(13) },  { "\033O2Q",    KEY_F(14) },
        { "\033O2R",    KEY_F(15) },  { "\033O2S",    KEY_F(16) },
        { "\033O1;2P",  KEY_F(13) },  { "\033O1;2Q",  KEY_F(14) },
        { "\033O1;2R",  KEY_F(15) },  { "\033O1;2S",  KEY_F(16) },
        { "\033[15;2~", KEY_F(17) },  { "\033[17;2~", KEY_F(18) },
        { "\033[18;2~", KEY_F(19) },  { "\033[19;2~", KEY_F(20) },
        { "\033[20;2~", KEY_F(21) },  { "\033[21;2~", KEY_F(22) },
        { "\033[23;2~", KEY_F(23) },  { "\033[24;2~", KEY_F(24) },
    };
    for (size_t i = 0; i < sizeof map / sizeof *map; i++)
        if (key_defined(map[i].seq) == 0) define_key(map[i].seq, map[i].code);
}
#endif

/* ─── Escape-sequence decoder (CSI / SS3 / Kitty / modifyOtherKeys) ── */

enum {
    ESC_LITERAL = 0,    /* bare Esc (27) */
    ESC_KEY,            /* decoded into *out_key */
    ESC_IGNORE,         /* complete sequence with no editor action */
    ESC_PASTE_START,    /* CSI 200~ */
    ESC_PASTE_END,      /* CSI 201~ */
};

/* xterm / Kitty modifier parameter (1 + bitmask) -> active modifier bits,
 * stripping Kitty lock bits (64: CapsLock, 128: NumLock). */
static int esc_mod_bits(int mod) {
    if (mod <= 1) return 0;
    return (mod - 1) & ~(64 | 128);
}

static int esc_arrow_key(char dir, int m) {
    if (m == 0) {
        switch (dir) {
            case 'A': return KEY_UP;
            case 'B': return KEY_DOWN;
            case 'C': return KEY_RIGHT;
            case 'D': return KEY_LEFT;
        }
    } else if (m == 1) {
        switch (dir) {
            case 'A': return KEY_SR;
            case 'B': return KEY_SF;
            case 'C': return KEY_SRIGHT;
            case 'D': return KEY_SLEFT;
        }
    }
    return 0;
}

/* Decode a Kitty CSI u or xterm modifyOtherKeys codepoint + modifier. */
static int esc_decode_codepoint(int cp, int shifted, int mod) {
    int  m     = esc_mod_bits(mod);
    bool shift = (m & 1) != 0;
    bool alt   = (m & 2) != 0;
    bool ctrl  = (m & 4) != 0;
    bool other = (m & ~7) != 0;

    /* Kitty functional / numpad PUA codepoints (57344..63743). */
    if (cp >= 57344 && cp <= 63743) {
        if (ctrl || alt || other) return 0;
        if (cp >= 57399 && cp <= 57408) return '0' + (cp - 57399);
        switch (cp) {
            case 57409: return '.';
            case 57410: return '/';
            case 57411: return '*';
            case 57412: return '-';
            case 57413: return '+';
            case 57414: return '\n';
            case 57415: return '=';
            case 57416: return ',';
            case 57417: return shift ? KEY_SLEFT  : KEY_LEFT;
            case 57418: return shift ? KEY_SRIGHT : KEY_RIGHT;
            case 57419: return shift ? KEY_SR     : KEY_UP;
            case 57420: return shift ? KEY_SF     : KEY_DOWN;
            case 57421: return shift ? 0 : KEY_PPAGE;
            case 57422: return shift ? 0 : KEY_NPAGE;
            case 57423: return shift ? 0 : KEY_HOME;
            case 57424: return shift ? 0 : KEY_END;
            case 57425: return shift ? 0 : KEY_IC;
            case 57426: return shift ? 0 : KEY_DC;
            default:    return 0;
        }
    }

    if (ctrl && !alt && !other) {
        if (cp == 9) return KEY_BTAB;
        if (cp == '[') return 27;
        if (cp >= 0 && cp < 128 && isalpha(cp)) return tolower(cp) & 0x1f;
        return 0;
    }
    if (alt || other) return 0;

    if (cp == 13) return '\n';
    if (cp == 9)  return shift ? KEY_BTAB : '\t';
    if (cp == 27) return 27;
    if (cp == 127 || cp == 8) return KEY_BACKSPACE;

    int ch = (shift && shifted > 0) ? shifted : cp;
    if (ch >= 32 && ch < 127)
        return (shift && shifted <= 0 && isalpha(ch)) ? toupper(ch) : ch;
    if (ch >= 128 && ch <= 0x10FFFF && !(ch >= 0xD800 && ch <= 0xDFFF)) {
        unsigned char u[4];
        int n = 0;
        if (ch < 0x800) {
            u[n++] = (unsigned char)(0xC0 | (ch >> 6));
            u[n++] = (unsigned char)(0x80 | (ch & 0x3F));
        } else if (ch < 0x10000) {
            u[n++] = (unsigned char)(0xE0 | (ch >> 12));
            u[n++] = (unsigned char)(0x80 | ((ch >> 6) & 0x3F));
            u[n++] = (unsigned char)(0x80 | (ch & 0x3F));
        } else {
            u[n++] = (unsigned char)(0xF0 | (ch >> 18));
            u[n++] = (unsigned char)(0x80 | ((ch >> 12) & 0x3F));
            u[n++] = (unsigned char)(0x80 | ((ch >> 6) & 0x3F));
            u[n++] = (unsigned char)(0x80 | (ch & 0x3F));
        }
        for (int i = n - 1; i >= 1; i--) ungetch(u[i]);
        return u[0];
    }
    return 0;
}

static int esc_decode_csi(const char *buf, int len, int *out_key) {
    char fin = buf[len - 1];

    /* Linux console F1-F5: ESC [ [ A .. ESC [ [ E */
    if (len == 2 && buf[0] == '[' && fin >= 'A' && fin <= 'E') {
        *out_key = KEY_F(fin - 'A' + 1);
        return ESC_KEY;
    }
    /* rxvt / urxvt Shift + Arrows */
    if (len == 1 && fin >= 'a' && fin <= 'd') {
        static const int rk[4] = { KEY_SR, KEY_SF, KEY_SRIGHT, KEY_SLEFT };
        *out_key = rk[fin - 'a'];
        return ESC_KEY;
    }
    /* Private-prefix CSI (?, >, <, =): device/mode/mouse reports, not keys */
    if (buf[0] == '?' || buf[0] == '>' || buf[0] == '<' || buf[0] == '=')
        return ESC_IGNORE;

    /* Numeric parameters p[0..3] with optional colon subparameters sub[0..3]
     * (e.g. "1;2:1", "97:65;6:2", "27;5;9"). */
    int  p[4]   = { 0, 0, 0, 0 };
    int  sub[4] = { 0, 0, 0, 0 };
    bool has[4] = { false, false, false, false };
    int  np     = 0;
    const char *q   = buf;
    const char *end = buf + len - 1;
    if (q < end) {
        np = 1;
        while (q < end) {
            if (isdigit((unsigned char)*q)) {
                int idx = np - 1;
                has[idx] = true;
                if (p[idx] < 10000000) p[idx] = p[idx] * 10 + (*q - '0');
                q++;
            } else if (*q == ':') {
                int idx = np - 1;
                q++;
                int val = 0;
                bool got = false;
                while (q < end && isdigit((unsigned char)*q)) {
                    got = true;
                    if (val < 10000000) val = val * 10 + (*q - '0');
                    q++;
                }
                if (got && !sub[idx]) sub[idx] = val;
                while (q < end && *q != ';') q++;
            } else if (*q == ';') {
                q++;
                if (np < 4) np++;
                else while (q < end) q++;
            } else {
                return ESC_IGNORE;
            }
        }
    }

    /* Kitty key release event (event type 3): never act on key-up. */
    if (sub[1] == 3) return ESC_IGNORE;

    int mapped = 0;
    if (fin >= 'A' && fin <= 'D') {
        int mod = 1;
        if (np == 1)      mod = p[0] <= 1 ? 1 : p[0];
        else if (np >= 2) { if (has[0] && p[0] != 1) return ESC_IGNORE; mod = p[1] ? p[1] : 1; }
        mapped = esc_arrow_key(fin, esc_mod_bits(mod));
    } else if (fin == 'H' || fin == 'F') {
        int mod = 1;
        if (np == 1)      mod = p[0] <= 1 ? 1 : p[0];
        else if (np >= 2) { if (has[0] && p[0] != 1) return ESC_IGNORE; mod = p[1] ? p[1] : 1; }
        if (esc_mod_bits(mod) == 0) mapped = (fin == 'H') ? KEY_HOME : KEY_END;
    } else if (fin == 'Z') {
        mapped = KEY_BTAB;
    } else if (fin == 'I') {
        if (np >= 2 && p[0] == 1 && (esc_mod_bits(p[1]) & 4)) mapped = KEY_BTAB;
    } else if (fin >= 'P' && fin <= 'S') {
        int mod = 1;
        if (np == 1) {
            if (p[0] <= 1) mod = 1;
            else if (fin != 'R') mod = p[0];
            else return ESC_IGNORE;
        } else if (np >= 2) {
            if (has[0] && p[0] != 1) return ESC_IGNORE;
            mod = p[1] ? p[1] : 1;
        }
        int m = esc_mod_bits(mod);
        int fk = fin - 'P' + 1;
        if (m == 0)      mapped = KEY_F(fk);
        else if (m == 1) mapped = KEY_F(fk + 12);
    } else if (fin == '~') {
        if (p[0] == 27 && np >= 3) {
            /* xterm modifyOtherKeys: CSI 27 ; <mod> ; <code> ~ */
            mapped = esc_decode_codepoint(p[2], 0, p[1] ? p[1] : 1);
        } else if (np >= 1 && has[0]) {
            int m = esc_mod_bits((np >= 2 && p[1] > 0) ? p[1] : 1);
            int fk = 0;
            switch (p[0]) {
                case 1: case 7: if (m == 0) mapped = KEY_HOME;  break;
                case 4: case 8: if (m == 0) mapped = KEY_END;   break;
                case 2:         if (m == 0) mapped = KEY_IC;    break;
                case 3:         if (m == 0) mapped = KEY_DC;    break;
                case 5:         if (m == 0) mapped = KEY_PPAGE; break;
                case 6:         if (m == 0) mapped = KEY_NPAGE; break;
                case 11: fk = 1;  break;
                case 12: fk = 2;  break;
                case 13: fk = 3;  break;
                case 14: fk = 4;  break;
                case 15: fk = 5;  break;
                case 17: fk = 6;  break;
                case 18: fk = 7;  break;
                case 19: fk = 8;  break;
                case 20: fk = 9;  break;
                case 21: fk = 10; break;
                case 23: fk = 11; break;
                case 24: fk = 12; break;
                default: break;
            }
            if (fk) {
                if (m == 0)      mapped = KEY_F(fk);
                else if (m == 1) mapped = KEY_F(fk + 12);
            }
        }
    } else if (fin == 'u' && np >= 1 && has[0]) {
        mapped = esc_decode_codepoint(p[0], sub[0], (np >= 2 && p[1] > 0) ? p[1] : 1);
    }

    if (mapped) { *out_key = mapped; return ESC_KEY; }
    return ESC_IGNORE;
}

static int esc_decode_ss3(const char *buf, int len, int *out_key) {
    char fin = buf[len - 1];
    int mod = 1;
    if (len > 1) {
        /* Optional modifier prefix: e.g. O2A, O1;2A, O2P, O1;2P */
        int p1 = 0, p2 = 0;
        bool semi = false;
        for (int i = 0; i < len - 1; i++) {
            unsigned char c = (unsigned char)buf[i];
            if (isdigit(c)) {
                if (!semi) { if (p1 < 10000) p1 = p1 * 10 + (c - '0'); }
                else       { if (p2 < 10000) p2 = p2 * 10 + (c - '0'); }
            } else if (c == ';' && !semi) {
                semi = true;
            } else {
                return ESC_IGNORE;
            }
        }
        if (semi) { if (p1 && p1 != 1) return ESC_IGNORE; mod = p2 ? p2 : 1; }
        else      { mod = p1 <= 1 ? 1 : p1; }
    }
    int m = esc_mod_bits(mod);
    int mapped = 0;
    if (fin >= 'A' && fin <= 'D') {
        mapped = esc_arrow_key(fin, m);
    } else if (fin == 'H' || fin == 'F') {
        if (m == 0) mapped = (fin == 'H') ? KEY_HOME : KEY_END;
    } else if (fin >= 'P' && fin <= 'S') {
        int fk = fin - 'P' + 1;
        if (m == 0)      mapped = KEY_F(fk);
        else if (m == 1) mapped = KEY_F(fk + 12);
    } else if (len == 1) {
        if (fin == 'M')                 mapped = '\n';
        else if (fin >= 'p' && fin <= 'y') mapped = '0' + (fin - 'p');
        else if (fin == 'X')            mapped = '=';
        else if (fin == 'j')            mapped = '*';
        else if (fin == 'k')            mapped = '+';
        else if (fin == 'l')            mapped = ',';
        else if (fin == 'm')            mapped = '-';
        else if (fin == 'n')            mapped = '.';
        else if (fin == 'o')            mapped = '/';
    }
    if (mapped) { *out_key = mapped; return ESC_KEY; }
    return ESC_IGNORE;
}

static int read_esc_seq(WINDOW *ew, int *out_key, bool in_paste) {
    wtimeout(ew, 10);
    int b0 = key_read(ew);
    if (b0 == ERR) {
        wtimeout(ew, -1);
        return ESC_LITERAL;
    }
    if (b0 != '[' && b0 != 'O') {
        wtimeout(ew, -1);
        ungetch(b0);
        return ESC_LITERAL;
    }

    /* Read strictly up to the sequence's final byte (0x40..0x7E) so any
     * following keystroke (key repeat, pasted text after 200~, ...) stays
     * intact in the input queue with zero post-sequence timeout. */
    char buf[64];
    int  len = 0;
    bool complete = false;
    wtimeout(ew, 25);

    while (len < (int)sizeof buf - 1) {
        int c = key_read(ew);
        if (c == ERR) break;
        if (c < 0x20 || c > 0x7E) { ungetch(c); break; }
        buf[len++] = (char)c;
        /* Linux console F1-F5: ESC [ [ A .. ESC [ [ E */
        if (b0 == '[' && len == 1 && c == '[') continue;
        if (c >= 0x40 && c <= 0x7E) { complete = true; break; }
    }
    wtimeout(ew, -1);

    if (!complete) {
        for (int i = len - 1; i >= 0; i--) ungetch((unsigned char)buf[i]);
        ungetch(b0);
        return ESC_LITERAL;
    }
    buf[len] = '\0';

    if (b0 == '[') {
        if (strcmp(buf, "201~") == 0) return ESC_PASTE_END;
        if (in_paste) {
            for (int i = len - 1; i >= 0; i--) ungetch((unsigned char)buf[i]);
            ungetch(b0);
            return ESC_LITERAL;
        }
        if (strcmp(buf, "200~") == 0) return ESC_PASTE_START;
        return esc_decode_csi(buf, len, out_key);
    }

    if (in_paste) {
        for (int i = len - 1; i >= 0; i--) ungetch((unsigned char)buf[i]);
        ungetch(b0);
        return ESC_LITERAL;
    }
    return esc_decode_ss3(buf, len, out_key);
}

/* ─── Mouse ────────────────────────────────────────────────────── */

/* The key a hint names: "F5", "Shift-F5", "^S", "Esc", "Tab", "Enter",
 * "Space", "Backspace", "PgUp" / "PgDn", "Home" / "End", "'x'" or one
 * character; 0: none. */
static int hint_key(const char *s, size_t n) {
    while (n && *s == ' ') { s++; n--; }
    while (n && s[n - 1] == ' ') n--;
    if (!n) return 0;
    if (n > 2 && (unsigned char)s[0] <= 6 && s[1] == ' ') { s += 2; n -= 2; }   /* a mark before the key: "→ Enter" */
    if (n == 3 && s[0] == '\'' && s[2] == '\'') return (unsigned char)s[1];
    if (n == 1 && s[0] == '\x03') return KEY_LEFT;
    if (n == 1 && s[0] == '\x04') return KEY_RIGHT;
    if (n == 1 && s[0] == '\x05') return KEY_UP;
    if (n == 1 && s[0] == '\x06') return KEY_DOWN;
    if (n == 1) return s[0] > 32 && s[0] < 127 ? (unsigned char)s[0] : 0;
    if (n == 2 && s[0] == '^' && ((s[1] >= '@' && s[1] <= '_') || (s[1] >= 'a' && s[1] <= 'z'))) return s[1] & 0x1f;
    int shift = 0;
    if (n > 6 && !strncmp(s, "Shift-", 6)) { shift = 12; s += 6; n -= 6; }
    if ((n == 2 || n == 3) && s[0] == 'F' && isdigit((unsigned char)s[1]) && (n == 2 || isdigit((unsigned char)s[2]))) {
        int k = s[1] - '0';
        if (n == 3) k = k * 10 + (s[2] - '0');
        return k >= 1 && k <= 12 ? KEY_F(k + shift) : 0;
    }
    if (shift) return 0;
    static const struct { const char *name; int key; } names[] = {
        { "Esc", 27 }, { "Tab", '\t' }, { "Enter", '\n' }, { "Space", ' ' }, { "Backspace", KEY_BACKSPACE },
        { "PgUp", KEY_PPAGE }, { "PgDn", KEY_NPAGE }, { "Home", KEY_HOME }, { "End", KEY_END } };
    for (size_t i = 0; i < sizeof names / sizeof *names; i++)
        if (strlen(names[i].name) == n && !strncmp(s, names[i].name, n)) return names[i].key;
    return 0;
}

/* The key of the hint under the screen cell (y, x), read back from the
 * screen: a hint is "KEY: what" or "KEY:What", hints are apart by a '·',
 * a '│' or two spaces, and "A / B: what" or "A/B:What" give the
 * alternative clicked, else the first one that names a key (← → ↑ ↓ are
 * the arrows; a mark and a blank before a key are skipped: "→ Enter"). printable: a key that types a character
 * is taken too (on a row that is only hints, not where a file name or a
 * command line shows). 0: none there. */
static int hint_at(int y, int x, bool printable) {
    int cols = getmaxx(curscr);
    if (y < 0 || y >= getmaxy(curscr) || x < 0 || x >= cols) return 0;
    char row[1024];
    int n = cols < (int)sizeof row - 1 ? cols : (int)sizeof row - 1;
    for (int i = 0; i < n; i++) {                    /* one byte per cell, other characters as marks */
        cchar_t cc;
        wchar_t wc[CCHARW_MAX + 1] = { 0 };
        attr_t at; short cp;
        row[i] = ' ';
        if (mvwin_wch(curscr, y, i, &cc) == ERR || getcchar(&cc, wc, &at, &cp, NULL) == ERR) continue;
        row[i] = wc[0] == 0xB7 || wc[0] == 0x2502 ? '\x01' : wc[0] == 0x2190 ? '\x03' : wc[0] == 0x2192 ? '\x04'
               : wc[0] == 0x2191 ? '\x05' : wc[0] == 0x2193 ? '\x06'
               : wc[0] >= 32 && wc[0] < 127 ? (char)wc[0] : wc[0] ? '\x02' : ' ';
    }
    row[n] = '\0';
    if (x >= n || row[x] == '\x01' || (row[x] == ' ' && (x == 0 || row[x - 1] == ' ' || row[x + 1] == ' '))) return 0;
    int l = x, r = x;
    while (l > 0 && row[l - 1] != '\x01' && !(row[l - 1] == ' ' && l >= 2 && row[l - 2] == ' ')) l--;
    while (r < n && row[r] != '\x01' && !(row[r] == ' ' && row[r + 1] == ' ')) r++;
    while (l < r && row[l] == ' ') l++;
    const char *s = row + l;
    size_t len = (size_t)(r - l);
    size_t c;                                        /* the colon after the key */
    if (len >= 2 && s[0] == ':' && s[1] == ':') c = 1;
    else if (len >= 4 && s[0] == '\'' && s[2] == '\'' && s[3] == ':') c = 3;
    else { const char *q = memchr(s, ':', len); if (!q || q == s) return 0; c = (size_t)(q - s); }
    int first = 0;                                   /* the alternatives, A / B: the one clicked, */
    for (size_t a = 0; a < c; ) {                    /* else the first that names a key */
        size_t b = a;
        while (b < c && s[b] != '/') b++;
        int k = c == 1 && s[0] == ':' ? ':' : hint_key(s + a, b - a);
        if (k && !(printable || k < 32 || k > 126)) k = 0;
        if (k && (size_t)(x - l) >= a && (size_t)(x - l) < b) return k;
        if (k && !first) first = k;
        a = b + 1;
    }
    return first;
}

static bool mouse_in(WINDOW *w, int y, int x, int *wy, int *wx) {
    if (!w || !wenclose(w, y, x)) return false;
    int by, bx;
    getbegyx(w, by, bx);
    *wy = y - by; *wx = x - bx;
    return true;
}

/* the key goes in as if typed: the main loop reads it next */
static void mouse_key(int k) { if (k) ungetch(k); }

static void focus_pane(int i) {
    E.active = i;
    E.tree_focus = E.hl_focus = finfo_focus = E.out_focus = false;
}

/* the wheel over pane p (focused or not): what Up / Down x3 do in its view */
static void pane_wheel(Pane *p, int dir, int wy, int wx, unsigned long b) {
    int key = dir < 0 ? KEY_UP : KEY_DOWN;
    if (p->dis_mode && p->dis)            dis_mouse(p->dis, wy, wx, b, p->win_h);
    else if (p->mem_mode)                 mem_ui_mouse(wy, wx, b, p->win_h);
    else if (p->img_mode)                 ;
    else if (p->doc_mode && p->doc)       for (int i = 0; i < 3; i++) doc_handle_key(p->doc, key, p->win_h);
    else if (p->table_mode && p->table && p->table->menu.open)   /* the f dropdown, over the grid */
        for (int i = 0; i < 3; i++) tbl_filter_menu_key(p->table, key, p->win_h);
    else if (p->table_mode && p->table)   for (int i = 0; i < 3; i++) tbl_handle_key(p->table, key, p->win_h);
    else if (p->hex_mode && p->hex)       for (int i = 0; i < 3; i++) hex_handle_key(p->hex, key, p->win_h);
    else if (!p->doc_mode && !p->table_mode && !p->hex_mode) pane_move_cursor(p, 3 * dir, 0);
}

/* A mouse event (KEY_MOUSE), by what lies under it: the wheel scrolls the
 * view or panel under the pointer, focused or not; a click gives it the
 * focus and acts on what it hits (text: the cursor, held and released
 * elsewhere: a selection; a row of the tree / F8 / F9 / table: selects it,
 * a second click on the selected one is Enter; a key named on a hint bar:
 * that key). Dialogs keep the keyboard only. */
/* the drag in a text pane: the pane pressed (-1: none), where the press put
 * the cursor, the last pointer position (screen) */
static int    press_pane = -1;
static size_t press_at;
static int    drag_y, drag_x;

/* the pane of the drag, if it is still a text view */
static Pane *drag_pane(void) {
    int i = press_pane;
    if (i < 0 || i >= E.npanes || E.mode != MODE_NORMAL) return NULL;
    Pane *p = E.panes[i];
    if (p->dis_mode || p->mem_mode || p->img_mode || p->doc_mode || p->table_mode || p->hex_mode || !p->win) return NULL;
    return p;
}

/* the selection to the pointer at (y, x) of the screen; past the edges:
 * the nearest cell (pane_click scrolls the cursor into view) */
static void drag_to(Pane *p, int y, int x) {
    int by, bx;
    getbegyx(p->win, by, bx);
    int wy = y - by, wx = x - bx;
    if (wy < 0) wy = 0;
    if (wy >= p->win_h) wy = p->win_h - 1;
    if (wx < 0) wx = 0;
    if (wx >= p->win_w) wx = p->win_w - 1;
    p->cursor = press_at;                            /* the anchor stays where pressed */
    p->sel_active = false;
    pane_click(p, wy, wx, true);
}

/* the pointer held on or past the top / bottom row of the pane: scroll */
static bool drag_edge(void) {
    Pane *p = drag_pane();
    if (!p) return false;
    int by = getbegy(p->win);
    return drag_y <= by || drag_y >= by + p->win_h - 1;
}

/* a tick while the pointer is held at an edge: one line further */
static void drag_tick(void) {
    Pane *p = drag_pane();
    if (!p) { press_pane = -1; return; }
    int by = getbegy(p->win);
    if (drag_y <= by && p->scroll_line > 0) p->scroll_line--;
    else if (drag_y >= by + p->win_h - 1) {
        if (p->li->dirty) li_rebuild(p->li, p->buf);
        if (p->scroll_line + (size_t)p->win_h < li_line_count(p->li)) p->scroll_line++;
    }
    drag_to(p, drag_y, drag_x);
}

static void mouse_at(int y, int x, unsigned long b) {
    int dir = b & BUTTON4_PRESSED ? -1 : (b & MOUSE_WHEEL_DOWN) ? 1 : 0;
    bool click = b & BUTTON1_PRESSED, release = b & BUTTON1_RELEASED;
    bool motion = (b & REPORT_MOUSE_POSITION) && !click && !release && !dir;
    int wy, wx;

    if (motion) {                                    /* the drag: the selection follows */
        Pane *p = drag_pane();
        if (!p) return;
        drag_y = y; drag_x = x;
        drag_to(p, y, x);
        return;
    }
    if (release) {                                   /* end of a drag in the text */
        Pane *p = drag_pane();
        press_pane = -1;
        if (!p) return;
        drag_to(p, y, x);
        if (p->cursor == press_at) p->sel_active = false;  /* released where pressed: a click */
        return;
    }
    if (!dir && !click) return;
    E_notify[0] = '\0';                             /* as a key does (not the release after it) */

    if (E.mode == MODE_BUILD_MENU) {
        if (g_bm_y < 0 || y < g_bm_y || y >= g_bm_y + g_bm_h) return;
        int count = 0;
        build_flag_table(E.panes[E.active]->lang, &count);
        if (dir) {
            E.build_sel += dir;
            if (E.build_sel >= count) E.build_sel = count - 1;
            if (E.build_sel < 0) E.build_sel = 0;
        } else if (y == g_bm_y + g_bm_h - 1) mouse_key(hint_at(y, x, true));
        else if (y > g_bm_y && y <= g_bm_y + g_bm_rows) {
            int i = E.build_scroll + (y - g_bm_y - 1);
            if (i < count) { E.build_sel = i; mouse_key(' '); }   /* a click ticks it */
        }
        return;
    }
    if (E.mode != MODE_NORMAL) return;

    if (mouse_in(E.title_win, y, x, &wy, &wx)) {    /* its hints: ^A, the shortcuts */
        if (click) mouse_key(hint_at(y, x, false));
        return;
    }
    if (E.out_visible && mouse_in(E.out_win, y, x, &wy, &wx)) {
        if (dir) out_scroll_by(3 * dir);
        else if (wy == 0) mouse_key(hint_at(y, x, false));      /* the header: what keys do */
        else if (out_live()) { focus_pane(E.active); E.out_focus = true; }
        return;
    }
    if (E.tree && E.tree->visible && mouse_in(E.tree->win, y, x, &wy, &wx)) {
        FileTree *ft = E.tree;
        if (dir) {
            for (int i = 0; i < 3; i++) {
                if (dir < 0 && ft->selected > 0) ft->selected--;
                if (dir > 0 && ft->selected + 1 < ft->count) ft->selected++;
            }
            return;
        }
        bool had = E.tree_focus;
        focus_pane(E.active);
        E.tree_focus = true;
        size_t idx = ft->scroll + (size_t)(wy - 2);
        if (wy < 2 || idx >= ft->count) return;    /* the folder, the field */
        if (had && idx == ft->selected) {            /* second click: open it */
            char open_path[4096] = "";
            ft_handle_key(ft, '\n', open_path, sizeof open_path);
            if (open_path[0]) tree_open_path(open_path);
        } else ft->selected = idx;
        return;
    }
    if (E.hl && E.hl->visible && mouse_in(E.hl->win, y, x, &wy, &wx)) {
        if (dir < 0) { E.hl->scroll -= 3; if (E.hl->scroll < 0) E.hl->scroll = 0; }
        else if (dir > 0) E.hl->scroll += 3;
        else { focus_pane(E.active); E.hl_focus = true; }
        return;
    }
    if (E.finfo && E.finfo->visible && mouse_in(E.finfo->win, y, x, &wy, &wx)) {
        if (dir < 0) { E.finfo->scroll_row -= 3; if (E.finfo->scroll_row < 0) E.finfo->scroll_row = 0; }
        else if (dir > 0) E.finfo->scroll_row += 3;
        else { focus_pane(E.active); finfo_focus = true; }
        return;
    }
    for (int i = 0; i < E.npanes; i++) {
        Pane *p = E.panes[i];
        if (!mouse_in(p->win, y, x, &wy, &wx)) continue;
        if (dir) { pane_wheel(p, dir, wy, wx, b); return; }
        bool was = E.active == i && !E.tree_focus && !E.hl_focus && !finfo_focus && !E.out_focus;
        focus_pane(i);
        if (p->dis_mode && p->dis) {
            if (!dis_mouse(p->dis, wy, wx, b, p->win_h) && wy == p->win_h - 1) mouse_key(hint_at(y, x, true));
        } else if (p->mem_mode) {
            if (!mem_ui_mouse(wy, wx, b, p->win_h) && wy == p->win_h - 1) mouse_key(hint_at(y, x, true));
        } else if (p->img_mode || p->doc_mode) {
            ;                                        /* the focus only */
        } else if (p->table_mode && p->table && p->table->menu.open) {
            ;                                        /* the f dropdown: keyboard */
        } else if (p->table_mode && p->table) {
            int r = tbl_click(p->table, wy, wx, p->win_h, p->win_w);
            if (r == 2 && was) mouse_key('\n');                         /* edit the cell */
            else if (!r && wy == p->win_h - 1) mouse_key(hint_at(y, x, true));   /* its legend */
        } else if (p->hex_mode && p->hex) {
            hex_click(p->hex, wy, wx);
        } else {
            pane_click(p, wy, wx, false);
            press_pane = i;
            press_at = p->cursor;
            drag_y = y; drag_x = x;
        }
        return;
    }
}

static void mouse_event(void) {
    MEVENT ev;
    if (getmouse(&ev) == OK) mouse_at(ev.y, ev.x, (unsigned long)ev.bstate);
}

/* The text a paste brings (bracketed paste on Linux, a burst of keys on
 * Windows), as one insertion: no auto-indent, no auto-closed pairs. */
static void paste_flush(char *s, int n) {
    if (n <= 0 || E.mode != MODE_NORMAL) return;
    s[n] = '\0';
    if (E.out_focus && run_active()) {
        run_input_str(s, (size_t)n);
    } else if (E.tree_focus && E.tree && E.tree->visible) {
        /* a path / URL pasted into the tree field: one line */
        char q[sizeof E.tree->query];
        size_t o = strlen(E.tree->query);
        memcpy(q, E.tree->query, o);
        for (int pi = 0; pi < n && o + 1 < sizeof q; pi++) {
            char c = s[pi];
            if (c == '\n' || c == '\r') { if (o) break; continue; }
            if (c == '\t') c = ' ';
            q[o++] = c;
        }
        q[o] = '\0';
        ft_query_set(E.tree, q);
    } else {
        Pane *ap2 = E.panes[E.active];
        if (!ap2->hex_mode && !ap2->table_mode && !ap2->mem_mode && !ap2->dis_mode &&
            !ap2->img_mode && !ap2->doc_mode) {
            pane_insert_str(ap2, s, (size_t)n);
            if (E.hl && E.hl->visible) E.hl->dirty = true;
        }
    }
}

#ifdef _WIN32
/* A paste on Windows: the console has no bracketed paste, the text comes as
 * keys, all already waiting when the first one is read. A key with others
 * behind it starts a batch, taken while keys keep coming (a long paste can
 * arrive in pieces); a key that is not text ends it and is read next. Two
 * keys or fewer go the usual way, as typed. true when key was consumed. */
static bool win_paste_burst(WINDOW *w, int key, char *buf, int cap) {
    bool text = key == '\t' || key == '\n' || key == '\r' || (key >= 32 && key < 256 && key != 127);
    Pane *p = E.panes[E.active];
    if (!text || E.mode != MODE_NORMAL || E.tree_focus || E.hl_focus || finfo_focus ||
        (E.out_focus && run_active()) || p->hex_mode || p->table_mode || p->mem_mode ||
        p->dis_mode || p->img_mode || p->doc_mode || !win_input_pending())
        return false;                                /* only the text: elsewhere keys are commands */
    int n = 0, pend = -1;
    buf[n++] = (char)key;
    wtimeout(w, 15);
    for (;;) {
        int c = key_read(w);
        if (c == ERR) break;
        if (!(c == '\t' || c == '\n' || c == '\r' || (c >= 32 && c < 256 && c != 127))) { pend = c; break; }
        if (n < cap - 1) buf[n++] = (char)c;
    }
    wtimeout(w, -1);
    if (n <= 2) {                                    /* typed fast, not pasted */
        if (pend != -1) ungetch(pend);
        for (int i = n - 1; i >= 1; i--) ungetch((unsigned char)buf[i]);
        return false;
    }
    int m = 0;                                       /* the console sends Enter as \r */
    for (int i = 0; i < n; i++) {
        if (buf[i] == '\r') { if (i + 1 < n && buf[i + 1] == '\n') continue; buf[m++] = '\n'; }
        else buf[m++] = buf[i];
    }
    paste_flush(buf, m);
    if (pend != -1) ungetch(pend);
    return true;
}
#endif

void editor_run(const char *initial_file) {
    #ifdef _WIN32
    win_init_utf8();
    setlocale(LC_ALL, ".UTF-8");   /* "" donnerait French_France.1252 → UTF-8 mal décodé */
    initscr();
#else
    setlocale(LC_ALL, "");
    curses_start();
#endif
    raw(); noecho();
    keypad(stdscr, TRUE);
    set_escdelay(25);
#if !defined(_WIN32) && defined(NCURSES_VERSION)
    term_register_keys();
#endif
    mouseinterval(0);                       /* a press is a click, no wait */
    /* the mouse in every view (see mouse_event); the terminal's own
     * selection then takes Shift + drag */
    mousemask(BUTTON1_PRESSED | BUTTON1_RELEASED | BUTTON4_PRESSED | MOUSE_WHEEL_DOWN | REPORT_MOUSE_POSITION, NULL);
#ifndef _WIN32
    printf("\033[?1002h");                 /* motion while a button is held: the drag */
    fflush(stdout);
#endif
    curs_set(0);

    colors_init();
    use_default_colors();
    hex_colors_init();
    fi_colors_init();
    hl_colors_init();
    ft_init_color_pairs();          /* fixed pairs first: the image view allocates the rest */
    colors_win_polish();

#ifndef _WIN32
    /* (not on Windows: the console driver of ncurses reads key events, never these
     * sequences, and a terminal behind the console that took the kitty push would send
     * keys nothing there decodes) */
    printf("\033[?2004h");
    /* Kitty keyboard protocol, level 1 ("disambiguate escape codes"): makes
     * the terminal report modifiers for keys the legacy encoding folds
     * together (Ctrl+I vs Tab, Ctrl+M vs Enter, ...).
     * Only ambiguous keys change shape (plain text is untouched), and those
     * are decoded back below; terminals without support ignore the push. */
    printf("\033[>1u");
    fflush(stdout);
#endif
    layout_windows();

    if (initial_file) {
        pane_open_file(E.panes[0], initial_file);
        layout_windows();
    }
#ifndef _WIN32
    if (term_note[0] && !E_notify[0]) snprintf(E_notify, sizeof E_notify, "%s", term_note);
#else
    if (win_console_note() && !E_notify[0]) snprintf(E_notify, sizeof E_notify, "%s", win_console_note());
#endif
    full_redraw(true);

    {
#ifndef _WIN32
        struct termios t;
        tcgetattr(STDIN_FILENO, &t);
        t.c_iflag &= ~(IXON | IXOFF);
        tcsetattr(STDIN_FILENO, TCSANOW, &t);
#endif
        def_prog_mode();
    }

    bool in_paste   = false;
    char paste_batch[1 << 18];
    int  paste_len  = 0;

    while (E.running) {
#ifdef _WIN32
        {
            int nr, nc, cr, cc;
            getmaxyx(stdscr, cr, cc);
            if (win_console_size(&nr, &nc) && (nr != cr || nc != cc)) {
                resize_term(nr, nc);
                clearok(curscr, TRUE);
                layout_windows();
                full_redraw(true);
            }
        }
#endif
        WINDOW *iw  = E.panes[E.active]->win;
        WINDOW *kw  = iw ? iw : stdscr;

        int tmo = build_tap_pending ? BUILD_DOUBLE_TAP_MS
        	: hl_scan_pending   ? 300 : -1;
        {                                           /* memory editor: live values, freezes */
            int mt = mem_ui_timeout(mem_visible());
            if (mt > 0 && (tmo < 0 || mt < tmo)) tmo = mt;
            int dt = dbg_ui_timeout();              /* F9 debugger: dbg_poll while it runs */
            if (dt > 0 && (tmo < 0 || dt < tmo)) tmo = dt;
        }
        if (run_active() && (tmo < 0 || tmo > 25)) tmo = 25;   /* live console */
        if (drag_edge() && (tmo < 0 || tmo > 40)) tmo = 40;   /* drag held at an edge: scroll */
	#ifdef _WIN32
    		if (tmo < 0) tmo = 100;   /* pas de SIGWINCH sous Windows : on sonde la taille toutes les 100 ms */
	#endif
#ifdef _WIN32
        /* the wheel is taken before ncurses, which drops it (winsize.c): first what is
         * there now (keys pushed back included), then the wait */
        int key = ERR, wd = 0, wy = 0, wx = 0;
        if (key_queued()) key = key_read(kw);
        else {
            int wr = win_wait_input(0, &wd, &wy, &wx);
            if (wr != 2) {
                wtimeout(kw, 0);
                key = key_read(kw);
                if (key == ERR) {
                    wr = win_wait_input(tmo, &wd, &wy, &wx);
                    if (wr == 1) { wtimeout(kw, tmo); key = key_read(kw); }
                }
                wtimeout(kw, -1);
            }
            if (wr == 2) {
                mouse_at(wy, wx, wd < 0 ? (unsigned long)BUTTON4_PRESSED : (unsigned long)MOUSE_WHEEL_DOWN);
                force_full_dirty();
                full_redraw(false);
                continue;
            }
        }
#else
        if (tmo >= 0) wtimeout(kw, tmo);
        int key = key_read(kw);
        if (tmo >= 0) wtimeout(kw, -1);
#endif
        {                                           /* live console: new output, end */
            int ev = run_poll();
            if (ev & RUN_EV_DONE) {
                E.out_focus = false;
                snprintf(E_notify, sizeof E_notify, "%s", run_timing());
            }
            if (ev) full_redraw(false);
        }
	        if (build_tap_pending && key == ERR) {      /* single ^B */
            build_tap_pending = false;
            build_and_run();
            full_redraw(true);
            continue;
        }
        if (hl_scan_pending) {
            if (key == ERR) {
                hl_scan_forced = true;
                full_redraw(false);
                continue;
            }
        }

        if (key == ERR && drag_edge()) { drag_tick(); force_full_dirty(); full_redraw(false); continue; }
        mem_ui_tick();                              /* frozen addresses */
        if (key == ERR && dis_ui_poll()) { full_redraw(false); continue; }   /* F9 debuggee stopped */
        if (key == ERR && mem_visible()) {          /* live values: once a second, F8 only */
            if (mem_ui_refresh_due()) full_redraw(false);
            continue;
        }
#ifdef _WIN32
        if (key == 0x16) continue;
#endif
        if (key == 0 || key == ERR) continue;

        if (key == KEY_MOUSE && !in_paste) {       /* every view, see mouse_event */
            mouse_event();                          /* (it clears E_notify on a press only) */
            force_full_dirty();
            full_redraw(false);
            continue;
        }
        E_notify[0] = '\0';

        if (key == KEY_RESIZE) {
#ifdef _WIN32
            int nr = 0, nc = 0;
            int ok = win_console_size(&nr, &nc);
            if (ok) resize_term(nr, nc);   /* force la taille réelle de la fenêtre visible */
            else    resize_term(0, 0);
#endif
            clearok(curscr, TRUE);
            layout_windows(); full_redraw(true);
            continue;
        }

        if (key == 27) {
            int r = read_esc_seq(kw, &key, in_paste);
            if (r == ESC_PASTE_START) {
                in_paste = true; paste_len = 0;
                continue;
            }
            if (r == ESC_PASTE_END) {
                if (in_paste) paste_flush(paste_batch, paste_len);
                in_paste = false; paste_len = 0;
                full_redraw(true);
                continue;
            }
            if (r == ESC_IGNORE) continue;
        }

        if (in_paste) {
            if (key > 0 && key < 256 && paste_len < (int)sizeof(paste_batch) - 1)
                paste_batch[paste_len++] = (char)key;
            continue;
        }

        /* Normalize keypad / terminal-specific aliases across terminfos */
        switch (key) {
            case KEY_ENTER:  key = '\n';      break;
            case KEY_FIND:
            case KEY_A1:     key = KEY_HOME;  break;
            case KEY_SELECT:
            case KEY_C1:     key = KEY_END;   break;
            case KEY_A3:     key = KEY_PPAGE; break;
            case KEY_C3:     key = KEY_NPAGE; break;
            default: break;
        }

        /* Enter closes the output panel (only outside dialogs and menus,
         * where Enter has its own meaning) */
        if (E.out_visible && !E.out_docked && E.mode == MODE_NORMAL && !(E.out_focus && run_active()) &&
            (key == '\n' || key == '\r')) {
            E.out_visible = false;
            layout_windows();
            full_redraw(true);
            continue;
        }

        if (build_tap_pending) {
            build_tap_pending = false;
            if (keycfg_translate(key) == ('b' & 0x1f) && E.mode == MODE_NORMAL) {
                build_menu_open();                  /* ^B ^B */
                full_redraw(true);
                continue;
            }
            build_and_run();                        /* ^B then another key */
            full_redraw(true);
        }

#ifdef _WIN32
        if (win_paste_burst(kw, key, paste_batch, (int)sizeof paste_batch)) { full_redraw(true); continue; }
#endif
        if (console_key(key)) { full_redraw(false); continue; }

        /* the shortcuts as set in ^A: the chosen key becomes the default
         * one the handlers test for (dialogs and menus keep their keys) */
        if (E.mode == MODE_NORMAL && !(key = keycfg_translate(key))) { full_redraw(false); continue; }

        EditorMode prev_mode = E.mode;
        if (E.mode == MODE_NORMAL)           handle_key_normal(key);
        else if (E.mode == MODE_BUILD_MENU)  handle_key_build_menu(key);
        else if (E.mode == MODE_KEYCFG)      keycfg_key(key);
        else                                 handle_key_dialog(key);

        if ((prev_mode == MODE_BUILD_MENU || prev_mode == MODE_KEYCFG)
            && E.mode == MODE_NORMAL) force_full_dirty();

        bool force = (prev_mode != MODE_NORMAL && E.mode == MODE_NORMAL);
        full_redraw(force);
    }

    mousemask(0, NULL);
#ifndef _WIN32
    printf("\033[?1002l");
    printf("\033[?2004l");
    printf("\033[<u");      /* pop the keyboard-protocol flags */
    fflush(stdout);
#endif
    endwin();
}

int main(int argc, char *argv[]) {
#ifdef _WIN32
    _fmode = _O_BINARY;
#endif
    /* ... le code existant continue ici ... */
    editor_init();
    editor_run(argc > 1 ? argv[1] : NULL);
    editor_cleanup();
    return 0;
}