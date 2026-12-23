/*
 * The keyboard description for graphical programs: the system's current layout
 * written out in the XKB text format their keyboard libraries read. Key codes
 * are the event codes plus 8, as usual.
 */
#include <kernel.h>
#include <mm.h>
#include <input.h>
#include <sys.h>
#include "sv.h"

#define KEYS 128

/* keys that are not text, by event code */
static const struct { uint8_t key; const char *sym; } named[] = {
    { 1, "Escape" }, { 14, "BackSpace" }, { 15, "Tab, ISO_Left_Tab" }, { 28, "Return" }, { 29, "Control_L" },
    { 42, "Shift_L" }, { 54, "Shift_R" }, { 55, "KP_Multiply" }, { 56, "Alt_L" }, { 57, "space" }, { 58, "Caps_Lock" },
    { 59, "F1" }, { 60, "F2" }, { 61, "F3" }, { 62, "F4" }, { 63, "F5" }, { 64, "F6" }, { 65, "F7" }, { 66, "F8" },
    { 67, "F9" }, { 68, "F10" }, { 69, "Num_Lock" }, { 70, "Scroll_Lock" }, { 71, "KP_7" }, { 72, "KP_8" },
    { 73, "KP_9" }, { 74, "KP_Subtract" }, { 75, "KP_4" }, { 76, "KP_5" }, { 77, "KP_6" }, { 78, "KP_Add" },
    { 79, "KP_1" }, { 80, "KP_2" }, { 81, "KP_3" }, { 82, "KP_0" }, { 83, "KP_Decimal" }, { 87, "F11" }, { 88, "F12" },
    { 96, "KP_Enter" }, { 97, "Control_R" }, { 98, "KP_Divide" }, { 99, "Print" }, { 102, "Home" }, { 103, "Up" },
    { 104, "Prior" }, { 105, "Left" }, { 106, "Right" }, { 107, "End" }, { 108, "Down" }, { 109, "Next" },
    { 110, "Insert" }, { 111, "Delete" }, { 125, "Super_L" }, { 126, "Super_R" }, { 127, "Menu" },
};

struct text { char *b; size_t n, cap; };

__attribute__((format(printf, 2, 3))) static void add(struct text *t, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int r = vsnprintf(t->b + t->n, t->cap - t->n, fmt, ap);
    va_end(ap);
    t->n += MIN((size_t)MAX(r, 0), t->cap - t->n - 1);
}

static void symbol(uint32_t cp, char *out, size_t n)
{
    static const char *dead[] = { "NoSymbol", "dead_acute", "dead_grave", "dead_circumflex", "dead_diaeresis", "dead_tilde" };
    if (cp & KEYMAP_DEAD) strlcpy(out, dead[MIN(cp & ~KEYMAP_DEAD, 5u)], n);
    else if (cp >= 32 && cp != 127) snprintf(out, n, "U%04X", cp);
    else strlcpy(out, "NoSymbol", n);
}

char *wl_keymap_text(size_t *len)
{
    struct text t = { kmalloc(32768), 0, 32768 };
    if (!t.b) return NULL;
    bool altgr = keymap_has_altgr();

    add(&t, "xkb_keymap {\nxkb_keycodes \"zenith\" {\n minimum = 8;\n maximum = 255;\n");
    for (int k = 1; k < KEYS; k++) add(&t, " <K%03d> = %d;\n", k, k + 8);
    add(&t, "};\nxkb_types \"zenith\" {\n virtual_modifiers LevelThree;\n"
            " type \"ONE_LEVEL\" { modifiers = none; level_name[1] = \"Any\"; };\n"
            " type \"TWO_LEVEL\" { modifiers = Shift; map[Shift] = 2; };\n"
            " type \"ALPHABETIC\" { modifiers = Shift+Lock; map[Shift] = 2; map[Lock] = 2; };\n"
            " type \"FOUR_LEVEL\" { modifiers = Shift+LevelThree; map[Shift] = 2; map[LevelThree] = 3; map[Shift+LevelThree] = 4; };\n"
            " type \"FOUR_LEVEL_ALPHABETIC\" { modifiers = Shift+Lock+LevelThree; map[Shift] = 2; map[Lock] = 2;\n"
            "  map[LevelThree] = 3; map[Shift+LevelThree] = 4; map[Lock+LevelThree] = 3; map[Shift+Lock+LevelThree] = 3; };\n"
            "};\nxkb_compatibility \"zenith\" {\n virtual_modifiers LevelThree;\n"
            " interpret ISO_Level3_Shift { virtualModifier = LevelThree; action = SetMods(modifiers = LevelThree); };\n"
            " interpret Shift_L { action = SetMods(modifiers = Shift); };\n"
            " interpret Shift_R { action = SetMods(modifiers = Shift); };\n"
            " interpret Control_L { action = SetMods(modifiers = Control); };\n"
            " interpret Control_R { action = SetMods(modifiers = Control); };\n"
            " interpret Alt_L { action = SetMods(modifiers = Mod1); };\n"
            " interpret Super_L { action = SetMods(modifiers = Mod4); };\n"
            " interpret Caps_Lock { action = LockMods(modifiers = Lock); };\n"
            "};\nxkb_symbols \"zenith\" {\n name[Group1] = \"%s\";\n", keymap_current());

    for (int k = 1; k < KEYS; k++) {
        const char *fixed = NULL;
        for (unsigned i = 0; i < ARRAY_SIZE(named); i++)
            if (named[i].key == k) fixed = named[i].sym;
        if (k == 100) fixed = altgr ? "ISO_Level3_Shift" : "Alt_R";
        if (fixed) {
            add(&t, " key <K%03d> { type = \"%s\", [ %s ] };\n", k, k == 15 ? "TWO_LEVEL" : "ONE_LEVEL", fixed);
            continue;
        }
        uint32_t l[4];
        for (int i = 0; i < 4; i++) l[i] = keymap_level(k, i);
        if (!l[0]) continue;
        bool letter = (l[0] >= 'a' && l[0] <= 'z') || (l[0] >= 0xE0 && l[0] <= 0xFE && l[0] != 0xF7);
        char s[4][24];
        for (int i = 0; i < 4; i++) symbol(l[i], s[i], sizeof(s[i]));
        if (!l[1]) strlcpy(s[1], s[0], sizeof(s[1]));
        if (altgr && (l[2] || l[3]))
            add(&t, " key <K%03d> { type = \"%s\", [ %s, %s, %s, %s ] };\n", k, letter ? "FOUR_LEVEL_ALPHABETIC" : "FOUR_LEVEL",
                s[0], s[1], s[2], s[3]);
        else
            add(&t, " key <K%03d> { type = \"%s\", [ %s, %s ] };\n", k, letter ? "ALPHABETIC" : "TWO_LEVEL", s[0], s[1]);
    }
    add(&t, " modifier_map Shift { <K042>, <K054> };\n modifier_map Lock { <K058> };\n"
            " modifier_map Control { <K029>, <K097> };\n modifier_map Mod1 { <K056>%s };\n"
            " modifier_map Mod4 { <K125>, <K126> };\n%s};\n};\n",
        altgr ? "" : ", <K100>", altgr ? " modifier_map Mod5 { <K100> };\n" : "");
    *len = t.n;
    return t.b;
}
