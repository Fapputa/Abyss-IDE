/* keycfg.c: ^A, the shortcut settings.
 *
 * Every configurable action is known by its default key (its "logical"
 * key: what the rest of the editor tests for). The user gives it another
 * "physical" key; the main loop runs each key of the normal mode through
 * keycfg_translate(), which turns a physical key back into the logical one
 * the handlers expect, and swallows a default key whose action moved
 * elsewhere. The settings are saved inside the executable (kcstore.c). */
#include "abyss.h"

extern char E_notify[256];
#include "kcstore.h"

typedef struct {
    int         def;        /* default (logical) key */
    const char *name;       /* what it does */
    const char *where;      /* the views it acts in */
} KcAct;

#define C(k) ((k) & 0x1f)

static const KcAct acts[] = {
    { C('a'),      "Shortcut settings (this window)", "everywhere" },
    { C('q'),      "Quit",                            "everywhere" },
    { C('s'),      "Save",                            "text, hex, table" },
    { C('o'),      "Save as",                         "text, hex" },
    { C('z'),      "Undo",                            "text, table" },
    { C('y'),      "Redo",                            "text, table" },
    { C('c'),      "Copy",                            "text" },
    { C('x'),      "Cut selection / program console", "everywhere" },
    { C('v'),      "Paste (internal clipboard)",      "text" },
    { C('k'),      "Delete line",                     "text" },
    { C('t'),      "Delete line (second key)",        "text" },
    { C('f'),      "Find",                            "text, hex, table, doc" },
    { C('n'),      "Next match",                      "text, table, doc" },
    { C('p'),      "Previous match",                  "text, table, doc" },
    { C('b'),      "Build & run  (twice: options)",   "text" },
    { C('r'),      "Line numbers on / off",           "text" },
    { C('w'),      "Wipe the file",                   "text" },
    { C('d'),      "Format (beautify)",               "text" },
    { C('g'),      "Go to line",                      "text" },
    { C('l'),      "Split the pane",                  "text, image, doc" },
    { C('e'),      "Next pane",                       "everywhere" },
    { KEY_F(1),    "File tree",                       "everywhere" },
    { KEY_F(2),    "Hex view",                        "text, image, doc" },
    { KEY_F(3),    "File info panel",                 "everywhere" },
    { KEY_F(4),    "Highlights panel",                "everywhere" },
    { KEY_F(5),    "Build / run options",             "text" },
    { KEY_F(6),    "Table view",                      "text, hex" },
    { KEY_F(7),    "Document view",                   "text" },
    { KEY_F(8),    "Memory editor",                   "everywhere" },
    { KEY_F(9),    "Static analysis / debugger",      "everywhere" },
};
#define NACTS ((int)(sizeof acts / sizeof *acts))

static int  phys[NACTS];          /* the key each action answers to now */
static int  saved[NACTS];         /* as stored in the executable */
static int  sel, scroll_top;
static bool capturing;
static char msg[320];

void keycfg_init(void) {
    kcstore_init();
    for (int i = 0; i < NACTS; i++) phys[i] = acts[i].def;
    int pairs[KCSTORE_SLOTS][2];
    int n = kcstore_load(pairs, KCSTORE_SLOTS);
    for (int k = 0; k < n; k++)
        for (int i = 0; i < NACTS; i++)
            if (acts[i].def == pairs[k][0] && keycfg_bindable(pairs[k][1])) phys[i] = pairs[k][1];
    /* a damaged block could bind one key twice: the first action keeps it */
    for (int i = 0; i < NACTS; i++)
        for (int j = 0; j < i; j++)
            if (phys[j] == phys[i]) { phys[i] = acts[i].def; break; }
    memcpy(saved, phys, sizeof phys);
}

/* keys an action can take: Ctrl + a letter, except those a terminal folds
 * into another key (^H Backspace, ^I Tab, ^J / ^M Enter) or keeps for itself
 * (^V, taken by the paste of the terminal), and F1-F12 (Shift too) */
bool keycfg_bindable(int k) {
    if (k >= 1 && k <= 26) return k != 8 && k != 9 && k != 10 && k != 13 && k != 0x16;
    return k >= KEY_F(1) && k <= KEY_F(24);
}

int keycfg_translate(int key) {
    for (int i = 0; i < NACTS; i++)
        if (phys[i] == key) return acts[i].def;
    for (int i = 0; i < NACTS; i++)
        if (acts[i].def == key) return 0;            /* its action moved to another key */
    return key;
}

int keycfg_physical(int logical) {
    for (int i = 0; i < NACTS; i++)
        if (acts[i].def == logical) return phys[i];
    return logical;
}

const char *keycfg_key_name(int k, char *buf, size_t n) {
    if (k >= 1 && k <= 26)                       snprintf(buf, n, "^%c", 'A' + k - 1);
    else if (k >= KEY_F(13) && k <= KEY_F(24))   snprintf(buf, n, "Shift-F%d", k - KEY_F(12));
    else if (k >= KEY_F(1) && k <= KEY_F(12))    snprintf(buf, n, "F%d", k - KEY_F(0));
    else if (k == 0)                             snprintf(buf, n, "-");
    else                                         snprintf(buf, n, "#%d", k);
    return buf;
}

static bool unsaved(void) { return memcmp(saved, phys, sizeof phys) != 0; }

void keycfg_open(void) {
    E.mode    = MODE_KEYCFG;
    capturing = false;
    msg[0]    = '\0';
    if (sel < 0 || sel >= NACTS) sel = 0;
}

static void keycfg_save(void) {
    int pairs[KCSTORE_SLOTS][2], n = 0;
    for (int i = 0; i < NACTS && n < KCSTORE_SLOTS; i++)
        if (phys[i] != acts[i].def) { pairs[n][0] = acts[i].def; pairs[n][1] = phys[i]; n++; }
    char err[400];
    if (kcstore_save(pairs, n, err, sizeof err)) {
        memcpy(saved, phys, sizeof phys);
        snprintf(msg, sizeof msg, "Saved inside %.280s", kcstore_path());
    } else {
        snprintf(msg, sizeof msg, "Not saved: %.290s", err);
    }
}

/* the action at i takes key k; whichever action had k takes i's old key */
static void bind(int i, int k) {
    char a[16], b[16];
    int old = phys[i];
    for (int j = 0; j < NACTS; j++)
        if (j != i && phys[j] == k) {
            phys[j] = old;
            snprintf(msg, sizeof msg, "%s now %s, \"%s\" moved to %s",
                     acts[i].name, keycfg_key_name(k, a, sizeof a), acts[j].name, keycfg_key_name(old, b, sizeof b));
            phys[i] = k;
            return;
        }
    phys[i] = k;
    snprintf(msg, sizeof msg, "%s now %s", acts[i].name, keycfg_key_name(k, a, sizeof a));
}

void keycfg_key(int key) {
    char a[16];
    if (capturing) {
        capturing = false;
        if (key == 27) { snprintf(msg, sizeof msg, "Unchanged"); return; }
        if (!keycfg_bindable(key)) {
            snprintf(msg, sizeof msg, "%s cannot be used: Ctrl + a letter or F1-F12 only",
                     key >= 32 && key < 127 ? (snprintf(a, sizeof a, "'%c'", key), a) : keycfg_key_name(key, a, sizeof a));
            return;
        }
        bind(sel, key);
        return;
    }
    msg[0] = '\0';
    switch (key) {
        case KEY_UP:    case 'k': if (sel > 0) sel--;              break;
        case KEY_DOWN:  case 'j': if (sel + 1 < NACTS) sel++;      break;
        case KEY_HOME:  case 'g': sel = 0;                         break;
        case KEY_END:   case 'G': sel = NACTS - 1;                 break;
        case KEY_PPAGE: sel -= 8; if (sel < 0) sel = 0;            break;
        case KEY_NPAGE: sel += 8; if (sel >= NACTS) sel = NACTS - 1; break;
        case '\n': case '\r': case KEY_ENTER: case ' ':
            capturing = true;
            break;
        case KEY_DC: case KEY_BACKSPACE: case 127: case 'd':
            bind(sel, acts[sel].def);
            break;
        case 'R':
            for (int i = 0; i < NACTS; i++) phys[i] = acts[i].def;
            snprintf(msg, sizeof msg, "All shortcuts back to their defaults (s: save)");
            break;
        case 's': case C('s'):
            keycfg_save();
            break;
        case 27: case 'q':
            E.mode = MODE_NORMAL;
            if (unsaved()) snprintf(E_notify, sizeof E_notify, "Shortcuts changed for this session only (%s, s: save them)",
                                    keycfg_key_name(keycfg_physical(C('a')), a, sizeof a));
            break;
        default: break;
    }
}

void keycfg_render(void) {
    int rows, cols;
    getmaxyx(stdscr, rows, cols);
    int mw = cols - 4 < 84 ? cols - 4 : 84;
    int mh = rows - 4 < NACTS + 6 ? rows - 4 : NACTS + 6;
    if (mw < 30 || mh < 8) return;
    int my = (rows - mh) / 2, mx = (cols - mw) / 2;
    int list_h = mh - 5;

    if (sel < scroll_top) scroll_top = sel;
    if (sel >= scroll_top + list_h) scroll_top = sel - list_h + 1;
    if (scroll_top < 0) scroll_top = 0;

    WINDOW *w = newwin(mh, mw, my, mx);
    wbkgd(w, ' ' | COLOR_PAIR(COLOR_PAIR_NORMAL));
    wattron(w, COLOR_PAIR(COLOR_PAIR_ACTIVE_BORDER));
    box(w, 0, 0);
    wattroff(w, COLOR_PAIR(COLOR_PAIR_ACTIVE_BORDER));

    wattron(w, COLOR_PAIR(COLOR_PAIR_TITLE) | A_BOLD);
    mvwprintw(w, 0, 2, " Shortcuts%s ", unsaved() ? "  (not saved)" : "");
    wattroff(w, COLOR_PAIR(COLOR_PAIR_TITLE) | A_BOLD);

    int kw = 10, dw = 10;
    int nw = mw - 4 - kw - dw - 2;
    int ww = nw > 52 ? 20 : 0;                        /* the "where" column, if there is room */
    nw -= ww;
    wattron(w, COLOR_PAIR(COLOR_PAIR_COMMENT) | A_BOLD);
    mvwprintw(w, 1, 2, "%-*.*s %-*s %-*s %-*.*s", nw, nw, "Action", kw, "Key", dw, "Default", ww, ww, ww ? "In" : "");
    wattroff(w, COLOR_PAIR(COLOR_PAIR_COMMENT) | A_BOLD);

    for (int r = 0; r < list_h; r++) {
        int i = scroll_top + r;
        if (i >= NACTS) break;
        char k[16], d[16];
        keycfg_key_name(phys[i], k, sizeof k);
        keycfg_key_name(acts[i].def, d, sizeof d);
        bool on = i == sel, moved = phys[i] != acts[i].def;
        if (on) wattron(w, A_REVERSE);
        mvwprintw(w, 2 + r, 2, "%-*.*s ", nw, nw, acts[i].name);
        if (on && capturing) wattron(w, A_BLINK | A_BOLD);
        else if (moved) wattron(w, COLOR_PAIR(COLOR_PAIR_STRING) | A_BOLD);
        else wattron(w, COLOR_PAIR(COLOR_PAIR_TYPE));
        wprintw(w, "%-*s ", kw, on && capturing ? "<press>" : k);
        wattroff(w, A_BLINK | A_BOLD | COLOR_PAIR(COLOR_PAIR_STRING) | COLOR_PAIR(COLOR_PAIR_TYPE));
        if (on) wattron(w, A_REVERSE);
        if (!on) wattron(w, COLOR_PAIR(COLOR_PAIR_COMMENT));
        wprintw(w, "%-*s %-*.*s", dw, d, ww, ww, ww ? acts[i].where : "");
        if (!on) wattroff(w, COLOR_PAIR(COLOR_PAIR_COMMENT));
        if (on) wattroff(w, A_REVERSE);
    }

    const char *line = msg;
    char tmp[400];
    if (capturing) {
        snprintf(tmp, sizeof tmp, "Press the new key for \"%s\"  (Esc: cancel)", acts[sel].name);
        line = tmp;
    } else if (!msg[0]) {
        snprintf(tmp, sizeof tmp, "Kept inside the program: %s", kcstore_path()[0] ? kcstore_path() : "?");
        line = tmp;
    }
    wattron(w, COLOR_PAIR(COLOR_PAIR_STRING));
    mvwprintw(w, mh - 3, 2, "%-*.*s", mw - 4, mw - 4, line);
    wattroff(w, COLOR_PAIR(COLOR_PAIR_STRING));

    wattron(w, COLOR_PAIR(COLOR_PAIR_COMMENT));
    mvwprintw(w, mh - 2, 2, "%-*.*s", mw - 4, mw - 4,
              "Enter:Change  Del:Default  R:Reset all  s:Save  Esc:Close");
    if (NACTS > list_h) mvwprintw(w, mh - 1, mw - 10, " %d/%d ", sel + 1, NACTS);
    wattroff(w, COLOR_PAIR(COLOR_PAIR_COMMENT));

    wnoutrefresh(w);
    delwin(w);
}
