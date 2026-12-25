/*
 * text_input.c -- see text_input.h.
 *
 * Both windows edit a text object (the window's owner) that does the typing:
 * 0x00267AC0 puts a character in (esi = text, eax = character), and each
 * editing key is a function of the text (ecx = text), the same ones the chat
 * window's keys and the on-screen keyboard's EXIT, BS, arrows and so on call.
 */
#include "text_input.h"

#include "platform/xbox_winnt.h"     /* SRWLOCK: windows.h, or the SDK's */
#include "platform/win32_compat.h"  /* POSIX version of it */
#include "usb/usb_keyboard.h"
#include "gen/recomp_types.h"

#include <string.h>

extern void sub_00268230(void);     /* TWindowKeyBoardHard: update */
extern void sub_002682B0(void);     /* TWindowKeyBoardHard: render */
extern void sub_0025C520(void);     /* text in a window (eax text; point, colour, width, 0) */
extern void sub_00268EC0(void);     /* TWindowKeyBoardSoft: update */
extern void sub_002676B0(void);     /* text: show the chat window's text (esi) */
extern void sub_00267AC0(void);     /* text: put in a character (esi, eax) */
extern void sub_00268050(void);     /* is eax a character a name may have */
extern void sub_00267BB0(void);     /* text: Enter, the soft keyboard's OK */
extern void sub_00267C30(void);     /* text: Esc */
extern void sub_00267CA0(void);     /* text: Backspace */
extern void sub_00267D50(void);     /* text: Delete */
extern void sub_00267DB0(void);     /* text: cursor right */
extern void sub_00267DF0(void);     /* text: cursor left */

#define LANGUAGE        0x006344F8u /* 0: Japanese */
#define KEYBOARD_LAYOUT 0x00634441u /* 0 Japanese, 1 US, 2 French, 3 German, 4 Spanish */
#define KEYS_DOWN       0x006344D0u /* a bit for each of 128 keys, as the chat window has them this frame */

/* TWindowKeyBoardHard */
#define HARD_FLAGS      0x60        /* 0x100 hidden, 0x200 chat not allowed */
#define HARD_SHOWN_FOR  0x68
#define HARD_DEAD_KEYS  0x70        /* 0 to 2: an accent waits for its letter, 3: it doesn't */
#define HARD_TEXT       0x74
/* TWindowKeyBoardSoft */
#define SOFT_STATE      0x2C        /* 1 open, 4 closing */
#define SOFT_FLAGS      0x60        /* 0x10 busy; 0x20 capitals, 0x40 name characters, 0x80 digits only */
#define SOFT_TEXT       0x6C
/* the text */
#define TEXT_FLAGS      0x60        /* 1: not taking input */
#define TEXT_INSERT     0x64        /* how the next character goes in: 2 as the soft keyboard's */
#define TEXT_VIEW       0x1C0

/* A window that hasn't been updated for this long is gone. */
#define SEEN_MS 250u

static volatile LONG s_japanese, s_chat_seen, s_chat_open, s_soft_seen, s_open_chat, s_chat_typing;

/* The on-screen keyboard's queue: a character, or 0x100 + a TextKey. */
#define QUEUE 256
static uint16_t s_queue[QUEUE];
static unsigned s_head, s_tail;
static SRWLOCK s_lock = SRWLOCK_INIT;

static int seen(LONG when)
{
    return when && GetTickCount() - (DWORD)when < SEEN_MS;
}

TextTarget text_input_target(void)
{
    if (seen(s_soft_seen))
        return TEXT_SOFT;
    if (seen(s_chat_seen))
        return s_chat_open ? TEXT_CHAT_OPEN : TEXT_CHAT_READY;
    return TEXT_NONE;
}

void text_input_open_chat(void)
{
    InterlockedExchange(&s_open_chat, 1);
}

void text_input_chat_typing(int on)
{
    InterlockedExchange(&s_chat_typing, on != 0);
}

static void push(uint16_t item)
{
    AcquireSRWLockExclusive(&s_lock);
    if ((s_head + 1) % QUEUE != s_tail) {
        s_queue[s_head] = item;
        s_head = (s_head + 1) % QUEUE;
    }
    ReleaseSRWLockExclusive(&s_lock);
}

/* The accented letters and signs of Windows-1252, as PSO's Western text has them. */
static int is_western(unsigned ch)
{
    return ch > 0xA0 && ch <= 0xFF;
}

/* Our USB keyboard has a US keyboard's keys, and PSO reads them as such outside
 * Japanese. What those don't make goes straight into the text, in its turn. The
 * Japanese game keeps its own layout, as its kana input needs it. */
int text_input_chat_char(unsigned ch)
{
    static const char keys[] = "!\"#$%&'()-=^~@`[{;+:*]}";
    static const struct { uint8_t usage, shift; } japanese[] = {
        { 0x1E, 1 }, { 0x1F, 1 }, { 0x20, 1 }, { 0x21, 1 }, { 0x22, 1 }, { 0x23, 1 },
        { 0x24, 1 }, { 0x25, 1 }, { 0x26, 1 }, { 0x2D, 0 }, { 0x2D, 1 }, { 0x2E, 0 },
        { 0x2E, 1 }, { 0x2F, 0 }, { 0x35, 0 }, { 0x30, 0 }, { 0x30, 1 }, { 0x33, 0 },
        { 0x33, 1 }, { 0x34, 0 }, { 0x34, 1 }, { 0x32, 0 }, { 0x32, 1 },
    };
    const char *p;

    if (InterlockedCompareExchange(&s_japanese, 0, 0)) {
        if (ch == '\\' || ch == '|' || ch == '_') {     /* keys only a Japanese keyboard has */
            usb_keyboard_queue_char((uint8_t)ch);
            return 1;
        }
        if (ch && ch < 0x80 && (p = strchr(keys, (int)ch)) != NULL) {
            usb_keyboard_tap(japanese[p - keys].usage, japanese[p - keys].shift ? USB_KB_LSHIFT : 0);
            return 1;
        }
        return usb_keyboard_type_char(ch);
    }
    if (is_western(ch) || ch == '\\' || ch == '|' || ch == '~') {
        usb_keyboard_queue_char((uint8_t)ch);
        return 1;
    }
    return usb_keyboard_type_char(ch);
}

void text_input_soft_char(unsigned ch)
{
    if ((ch >= 0x20 && ch < 0x7F) || is_western(ch))
        push((uint16_t)ch);
}

void text_input_soft_key(TextKey key)
{
    push((uint16_t)(0x100 + key));
}

/* Call a game function that takes its arguments in registers, keeping the
 * caller's registers as the calling convention promises them. */
static uint32_t call_regs(void (*fn)(void), uint32_t eax, uint32_t ecx, uint32_t esi)
{
    const uint32_t sp = g_esp, ebx = g_ebx, edi = g_edi, rsi = g_esi;
    const uint32_t reax = g_eax, recx = g_ecx, redx = g_edx;
    uint32_t result;

    g_eax = eax;
    g_ecx = ecx;
    g_esi = esi;
    g_esp = sp - 4;                             /* a return address */
    MEM32(g_esp) = 0;
    fn();
    result = g_eax;
    g_esp = sp;
    g_ebx = ebx; g_edi = edi; g_esi = rsi;
    g_eax = reax; g_ecx = recx; g_edx = redx;
    return result;
}

/* The chat window has taken this frame's keys: the USB keyboard may go on. */
static void keys_seen(void)
{
    static const uint32_t modifiers = 0x00F00000u;      /* keys 0x54 to 0x57 */
    const uint32_t shift = MEM32(KEYS_DOWN + 8) & 0x00300000u;
    unsigned key, down = 0;

    for (key = 0; key < 128 && !down; key++) {
        const uint32_t bits = MEM32(KEYS_DOWN + key / 32 * 4) & (key / 32 == 2 ? ~modifiers : ~0u);
        if (bits >> (key % 32) & 1)
            down = key;
    }
    usb_keyboard_seen((uint8_t)down, shift != 0);
}

/* The chat window opens itself when a letter is typed into it; Enter opens it
 * here the same way, with nothing typed yet. Until it has first been closed it
 * isn't marked hidden, though nothing shows. */
static void hard_update(void)
{
    const uint32_t win = g_ecx, text = MEM32(win + HARD_TEXT);
    const uint8_t ch = usb_keyboard_take_char();

    InterlockedExchange(&s_japanese, !MEM32(LANGUAGE));
    /* PSO leaves the layout Japanese, so that most symbols come out as others.
     * Ours has a US keyboard's keys, whatever the host's (usb_keyboard.c). */
    if (MEM32(LANGUAGE)) {
        MEM8(KEYBOARD_LAYOUT) = 1;
        MEM32(win + HARD_DEAD_KEYS) = 3;        /* the host's keyboard has put them together */
    }
    if (text && !(MEM32(win + HARD_FLAGS) & 0x200) && !(MEM8(text + TEXT_FLAGS) & 1)) {
        if (InterlockedExchange(&s_open_chat, 0) || ch) {
            if (!MEM32(LANGUAGE))
                MEM32(win + HARD_SHOWN_FOR) = 0x3C;
            MEM32(win + HARD_FLAGS) &= ~0x100u;
            MEM32(text + TEXT_VIEW) &= ~0x40u;
            if (!(MEM32(win + HARD_FLAGS) & 0x40))
                call_regs(sub_002676B0, g_eax, g_ecx, text);
        }
        sub_00268230();
        if (ch) {
            MEM8(text + TEXT_INSERT) = 1;       /* as a key's */
            call_regs(sub_00267AC0, ch, g_ecx, text);
        }
        keys_seen();
        InterlockedExchange(&s_chat_open, !(MEM32(win + HARD_FLAGS) & 0x100));
        InterlockedExchange(&s_chat_seen, (LONG)GetTickCount());
        return;
    }
    sub_00268230();
    keys_seen();
}

static void soft_type(uint32_t win, uint32_t text, uint16_t item)
{
    static void (*const keys[])(void) = {
        [TEXT_KEY_ENTER] = sub_00267BB0, [TEXT_KEY_ESC] = sub_00267C30,
        [TEXT_KEY_BACKSPACE] = sub_00267CA0, [TEXT_KEY_DELETE] = sub_00267D50,
        [TEXT_KEY_LEFT] = sub_00267DF0, [TEXT_KEY_RIGHT] = sub_00267DB0,
    };
    const uint32_t flags = MEM32(win + SOFT_FLAGS);

    if (item >= 0x100) {
        call_regs(keys[item - 0x100], g_eax, text, g_esi);
        return;
    }
    /* What the on-screen keyboard's own keys may type here. */
    if ((flags & 0x20) && (item < 'A' || item > 'Z'))
        return;
    if ((flags & 0x40) && !call_regs(sub_00268050, item, g_ecx, g_esi))
        return;
    if ((flags & 0x80) && (item < '0' || item > '9'))
        return;
    MEM8(text + TEXT_INSERT) = 2;
    call_regs(sub_00267AC0, item, g_ecx, text);
}

/* "Say:" over the chat window's text, drawn as the Japanese game draws its
 * input mode there (GC draw_status_text): the text parameters (no clipping),
 * then the text, at the chat window's own position, which is the corner of the
 * first line's row above the text. */
#define TEXT_PARAMS     0x00633524u     /* depth, right limit, clip, mode, draw context */
#define HARD_DEPTH      0x1Cu           /* float */
#define HARD_POS        0x30u           /* float x, y */

static void draw_say(uint32_t win)
{
    const uint32_t sp = g_esp, ebx = g_ebx, edi = g_edi, esi = g_esi;
    const uint32_t eax = g_eax, ecx = g_ecx, edx = g_edx;
    const uint32_t point = sp - 0x40, say = point + 8;
    const float depth = MEMF(win + HARD_DEPTH);
    uint32_t params[4];
    int i;

    for (i = 0; i < 4; i++)
        params[i] = MEM32(TEXT_PARAMS + 4 * i);
    MEMF(TEXT_PARAMS) = depth > 0.0f ? -1.0f / depth : -1.0f / 50000.0f;
    MEMF(TEXT_PARAMS + 4) = 100000.0f;
    MEM32(TEXT_PARAMS + 8) = 0;
    MEM32(TEXT_PARAMS + 12) = 0;
    MEM32(point) = MEM32(win + HARD_POS);
    MEM32(point + 4) = MEM32(win + HARD_POS + 4);
    memcpy((void *)XBOX_PTR(say), "Say:", 5);
    g_esp = point - 0x14;
    MEM32(g_esp) = 0;                           /* a return address */
    MEM32(g_esp + 4) = point;
    MEM32(g_esp + 8) = 0xFFFFFFFFu;             /* white */
    MEMF(g_esp + 12) = 1000000.0f;              /* width */
    MEM32(g_esp + 16) = 0;
    g_eax = say;
    sub_0025C520();
    for (i = 0; i < 4; i++)
        MEM32(TEXT_PARAMS + 4 * i) = params[i];
    g_esp = sp;
    g_ebx = ebx; g_edi = edi; g_esi = esi;
    g_eax = eax; g_ecx = ecx; g_edx = edx;
}

/* Only the Japanese game labels the open chat window. While the host keyboard
 * types into chat, the others show "Say:" there for as long as it is open. */
static void hard_render(void)
{
    const uint32_t win = g_ecx;

    sub_002682B0();
    if (InterlockedCompareExchange(&s_chat_typing, 0, 0) && MEM32(LANGUAGE)
            && MEM32(win + HARD_TEXT) && !(MEM32(win + HARD_FLAGS) & 0x300))
        draw_say(win);
}

static void soft_update(void)
{
    const uint32_t win = g_ecx;
    uint32_t text, state;

    sub_00268EC0();
    text = MEM32(win + SOFT_TEXT);
    state = MEM32(win + SOFT_STATE);
    if (!text || !(state & 1) || (state & 4) || (MEM8(text + TEXT_FLAGS) & 1))
        return;
    InterlockedExchange(&s_soft_seen, (LONG)GetTickCount());
    for (;;) {
        uint16_t item;
        AcquireSRWLockExclusive(&s_lock);
        if (s_tail == s_head || (MEM32(win + SOFT_FLAGS) & 0x10)) {
            ReleaseSRWLockExclusive(&s_lock);
            break;
        }
        item = s_queue[s_tail];
        s_tail = (s_tail + 1) % QUEUE;
        ReleaseSRWLockExclusive(&s_lock);
        soft_type(win, text, item);
        if (item == 0x100 + TEXT_KEY_ENTER || item == 0x100 + TEXT_KEY_ESC)
            break;                  /* the window may be done; the rest waits */
    }
}

text_input_fn text_input_lookup(uint32_t xbox_va)
{
    switch (xbox_va) {
    case 0x00268230: return hard_update;
    case 0x002682B0: return hard_render;
    case 0x00268EC0: return soft_update;
    }
    return 0;
}
