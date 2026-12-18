#if defined(_MSC_VER)
#define _CRT_SECURE_NO_WARNINGS
#endif
#include <stdio.h>
#include <string.h>

#include "controls.h"
#include "ini.h"

const char *const g_control_labels[CONTROL_COUNT] = {
    "Up", "Down", "Left", "Right", "Start", "Back", "Left stick click", "Right stick click",
    "A", "B", "X", "Y", "Black", "White", "Left trigger", "Right trigger",
    "Up", "Down", "Left", "Right", "Up", "Down", "Left", "Right",
};

/* In pso.ini. */
static const char *const s_keys[CONTROL_COUNT] = {
    "DpadUp", "DpadDown", "DpadLeft", "DpadRight", "Start", "Back", "LeftStickClick", "RightStickClick",
    "A", "B", "X", "Y", "Black", "White", "LeftTrigger", "RightTrigger",
    "LeftStickUp", "LeftStickDown", "LeftStickLeft", "LeftStickRight",
    "RightStickUp", "RightStickDown", "RightStickLeft", "RightStickRight",
};

static const char *const s_pad_names[CONTROL_COUNT] = {
    "D-pad up", "D-pad down", "D-pad left", "D-pad right", "Start", "Back", "Left stick click", "Right stick click",
    "A", "B", "X", "Y", "Left shoulder", "Right shoulder", "Left trigger", "Right trigger",
    "Left stick up", "Left stick down", "Left stick left", "Left stick right",
    "Right stick up", "Right stick down", "Right stick left", "Right stick right",
};

/* Windows virtual keys. Letters and digits are their own names. The
 * punctuation is where a US keyboard has it. Left out: Esc and F11, which are
 * the window's, and Alt and F10, which Windows takes for menus. */
static const char *const s_key_names[KEY_CODES] = {
    [0x01] = "Mouse 1", [0x02] = "Mouse 2", [0x04] = "Mouse 3", [0x05] = "Mouse 4", [0x06] = "Mouse 5",
    [0x08] = "Backspace", [0x09] = "Tab", [0x0D] = "Enter", [0x10] = "Shift", [0x11] = "Ctrl",
    [0x14] = "Caps Lock", [0x20] = "Space",
    [0x21] = "Page Up", [0x22] = "Page Down", [0x23] = "End", [0x24] = "Home",
    [0x25] = "Left", [0x26] = "Up", [0x27] = "Right", [0x28] = "Down", [0x2D] = "Insert", [0x2E] = "Delete",
    ['0'] = "0", ['1'] = "1", ['2'] = "2", ['3'] = "3", ['4'] = "4",
    ['5'] = "5", ['6'] = "6", ['7'] = "7", ['8'] = "8", ['9'] = "9",
    ['A'] = "A", ['B'] = "B", ['C'] = "C", ['D'] = "D", ['E'] = "E", ['F'] = "F", ['G'] = "G",
    ['H'] = "H", ['I'] = "I", ['J'] = "J", ['K'] = "K", ['L'] = "L", ['M'] = "M", ['N'] = "N",
    ['O'] = "O", ['P'] = "P", ['Q'] = "Q", ['R'] = "R", ['S'] = "S", ['T'] = "T", ['U'] = "U",
    ['V'] = "V", ['W'] = "W", ['X'] = "X", ['Y'] = "Y", ['Z'] = "Z",
    [0x60] = "Numpad 0", [0x61] = "Numpad 1", [0x62] = "Numpad 2", [0x63] = "Numpad 3", [0x64] = "Numpad 4",
    [0x65] = "Numpad 5", [0x66] = "Numpad 6", [0x67] = "Numpad 7", [0x68] = "Numpad 8", [0x69] = "Numpad 9",
    [0x6A] = "Numpad *", [0x6B] = "Numpad +", [0x6D] = "Numpad -", [0x6E] = "Numpad .", [0x6F] = "Numpad /",
    [0x70] = "F1", [0x71] = "F2", [0x72] = "F3", [0x73] = "F4", [0x74] = "F5",
    [0x75] = "F6", [0x76] = "F7", [0x77] = "F8", [0x78] = "F9", [0x7B] = "F12",
    [0xA0] = "Left Shift", [0xA1] = "Right Shift", [0xA2] = "Left Ctrl", [0xA3] = "Right Ctrl",
    [0xBA] = "Semicolon", [0xBB] = "Equals", [0xBC] = "Comma", [0xBD] = "Minus", [0xBE] = "Period",
    [0xBF] = "Slash", [0xC0] = "Grave", [0xDB] = "Left bracket", [0xDC] = "Backslash",
    [0xDD] = "Right bracket", [0xDE] = "Quote",
};

/* As the SDK's own keyboard pad (keyboard.c). */
static const Layout s_default_keys = { {
    [CTL_UP] = { 0x26 }, [CTL_DOWN] = { 0x28 }, [CTL_LEFT] = { 0x25 }, [CTL_RIGHT] = { 0x27 },
    [CTL_START] = { 0x0D, 0x09 }, [CTL_BACK] = { 0x08 }, [CTL_LEFT_THUMB] = { 0x10 }, [CTL_RIGHT_THUMB] = { 0x11 },
    [CTL_A] = { 'Z' }, [CTL_B] = { 'X' }, [CTL_X] = { 'C' }, [CTL_Y] = { 'V' },
    [CTL_BLACK] = { 'E' }, [CTL_WHITE] = { 'Q' }, [CTL_LEFT_TRIGGER] = { '1' }, [CTL_RIGHT_TRIGGER] = { '3' },
    [CTL_LS_UP] = { 'W', 0x68 }, [CTL_LS_DOWN] = { 'S', 0x62 },
    [CTL_LS_LEFT] = { 'A', 0x64 }, [CTL_LS_RIGHT] = { 'D', 0x66 },
    [CTL_RS_UP] = { 'I' }, [CTL_RS_DOWN] = { 'K' }, [CTL_RS_LEFT] = { 'J' }, [CTL_RS_RIGHT] = { 'L' },
} };

static const struct {
    const char *section, *comment;
    int keyboard;
} s_layouts[LAYOUT_COUNT] = {
    [LAYOUT_KEYBOARD] = { "Keyboard", "The key for each control, or two: W, Numpad 8", 1 },
    [LAYOUT_PAD] = { "Controller", "The controller button for each control, or two", 0 },
};

/* The game's thread reads these while the screen changes them. A byte at a
 * time is enough: at worst one poll sees half a swap. */
static Layout s_layout[LAYOUT_COUNT];

static const char *code_name(int layout, int code)
{
    if (s_layouts[layout].keyboard)
        return code > 0 && code < KEY_CODES ? s_key_names[code] : NULL;
    return code > 0 && code < PAD_CODES ? s_pad_names[code - 1] : NULL;
}

void layout_defaults(int layout)
{
    int c;

    if (s_layouts[layout].keyboard) {
        s_layout[layout] = s_default_keys;
        return;
    }
    memset(&s_layout[layout], 0, sizeof s_layout[layout]);
    for (c = 0; c < CONTROL_COUNT; c++)
        s_layout[layout].code[c][0] = (uint8_t)PAD_CODE(c);
}

int layout_save(int layout)
{
    char text[64];
    int c, ok = 1;

    for (c = 0; c < CONTROL_COUNT && ok; c++)
        ok = ini_write(s_layouts[layout].section, s_keys[c], layout_text(layout, c, text, sizeof text),
                       c ? NULL : s_layouts[layout].comment);
    return ok;
}

int layout_read(const char *section, const char *key, const char *value)
{
    uint8_t code[LAYOUT_SLOTS] = { 0 };
    int layout, c, slot = 0, i;

    for (layout = 0; layout < LAYOUT_COUNT && !ini_same(section, s_layouts[layout].section); layout++)
        ;
    if (layout == LAYOUT_COUNT)
        return 0;
    for (c = 0; c < CONTROL_COUNT && !ini_same(key, s_keys[c]); c++)
        ;
    if (c == CONTROL_COUNT)
        return 0;
    while (*value) {
        char name[32];
        int n = (int)strcspn(value, ",");

        snprintf(name, sizeof name, "%.*s", n, value);
        value += n + (value[n] != 0);
        value += strspn(value, " \t");
        for (i = (int)strlen(name); i && (name[i - 1] == ' ' || name[i - 1] == '\t'); i--)
            name[i - 1] = 0;
        if (ini_same(name, "none"))
            continue;
        for (i = 1; i < KEY_CODES; i++)
            if (code_name(layout, i) && ini_same(name, code_name(layout, i)))
                break;
        if (i == KEY_CODES || slot == LAYOUT_SLOTS)
            fprintf(stderr, "[SETTINGS] %s: [%s] %s: %s: %s\n", INI_FILE, section, key,
                    i == KEY_CODES ? "no such key or button" : "one too many", name);
        else
            code[slot++] = (uint8_t)i;
    }
    memcpy(s_layout[layout].code[c], code, sizeof code);
    return 1;
}

const char *layout_text(int layout, int control, char *buf, int size)
{
    const uint8_t *code = s_layout[layout].code[control];

    if (code[0] && code[1])
        snprintf(buf, (size_t)size, "%s, %s", code_name(layout, code[0]), code_name(layout, code[1]));
    else
        snprintf(buf, (size_t)size, "%s", code[0] ? code_name(layout, code[0]) : "none");
    return buf;
}

int layout_can_bind(int layout, int code)
{
    return code_name(layout, code) != NULL;
}

int layout_bind(int layout, int control, int code)
{
    uint8_t (*codes)[LAYOUT_SLOTS] = s_layout[layout].code;
    const uint8_t had = codes[control][0];
    int c, slot;

    for (c = 0; c < CONTROL_COUNT; c++)
        for (slot = 0; slot < LAYOUT_SLOTS; slot++)
            if (codes[c][slot] == code)
                codes[c][slot] = had;
    codes[control][0] = (uint8_t)code;
    for (c = 0; c < CONTROL_COUNT; c++)         /* had may be nothing */
        if (!codes[c][0]) {
            codes[c][0] = codes[c][1];
            codes[c][1] = 0;
        }
    return layout_save(layout);
}

void layout_resolve(int layout, const int *pressed, int out[CONTROL_COUNT])
{
    int c, slot;

    for (c = 0; c < CONTROL_COUNT; c++)
        for (slot = 0; slot < LAYOUT_SLOTS; slot++) {
            const int code = s_layout[layout].code[c][slot];
            if (code && pressed[code] > out[c])
                out[c] = pressed[code];
        }
}

void pad_pressed(int pressed[PAD_CODES], unsigned buttons, int lt, int rt, int lx, int ly, int rx, int ry)
{
    static const unsigned bits[] = {    /* from CTL_UP to CTL_WHITE */
        0x0001, 0x0002, 0x0004, 0x0008, 0x0010, 0x0020, 0x0040, 0x0080,
        0x1000, 0x2000, 0x4000, 0x8000, 0x0100, 0x0200,
    };
    int c;

    memset(pressed, 0, PAD_CODES * sizeof *pressed);
    for (c = CTL_UP; c <= CTL_WHITE; c++)
        pressed[PAD_CODE(c)] = buttons & bits[c] ? PRESS_FULL : 0;
    pressed[PAD_CODE(CTL_LEFT_TRIGGER)] = lt * 128;
    pressed[PAD_CODE(CTL_RIGHT_TRIGGER)] = rt * 128;
    pressed[PAD_CODE(CTL_LS_UP)] = ly > 0 ? ly : 0;
    pressed[PAD_CODE(CTL_LS_DOWN)] = ly < 0 ? -ly : 0;
    pressed[PAD_CODE(CTL_LS_LEFT)] = lx < 0 ? -lx : 0;
    pressed[PAD_CODE(CTL_LS_RIGHT)] = lx > 0 ? lx : 0;
    pressed[PAD_CODE(CTL_RS_UP)] = ry > 0 ? ry : 0;
    pressed[PAD_CODE(CTL_RS_DOWN)] = ry < 0 ? -ry : 0;
    pressed[PAD_CODE(CTL_RS_LEFT)] = rx < 0 ? -rx : 0;
    pressed[PAD_CODE(CTL_RS_RIGHT)] = rx > 0 ? rx : 0;
}
