/**
 * Windows host: the process entry point and the crash handler.
 *
 * Everything the game needs on any system is in main.c. A port adds its own
 * file like this one instead of adding to that one.
 */

#include <windows.h>
#include <dbghelp.h>
#include <xinput.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <xbox/xboxrecomp.h>

#include "input/keyboard.h"
#include "input/mkb_input.h"
#include "usb/usb_gamepad.h"
#include "usb/usb_keyboard.h"
#include "platform/host_time.h"
#include "platform/recomp_exit_hook.h"
#include "controls.h"
#include "settings.h"
#include "window.h"

#include "guest_frame.h"
#include "host.h"
#include "rooms.h"
#include "text_input.h"
#include "analog_move.h"
#include "hud_font.h"
#include "analog_camera.h"

/* Request discrete high-performance GPU on Optimus / PowerXpress laptops. */
__declspec(dllexport) DWORD NvOptimusEnablement = 0x00000001;
__declspec(dllexport) int AmdPowerXpressRequestHighPerformance = 1;

/* Guest registers, for the crash report. RECOMP_TLS is not optional: see the
 * register block in main.c. */
extern RECOMP_TLS uint32_t g_eax, g_ecx, g_edx, g_esp;
extern RECOMP_TLS uint32_t g_ebx, g_esi, g_edi;
extern ptrdiff_t g_xbox_mem_offset;

/* ── VEH crash handler ─────────────────────────────────────── */

/*
 * Vectored Exception Handler for crash diagnostics.
 *
 * When the recompiled game hits an access violation, this handler prints
 * the faulting address, all Xbox register values, and a native stack trace.
 * This is your primary debugging tool during bring-up.
 *
 * Customize this for your game:
 *   - Add game-specific address checks (GPU register probes, etc.)
 *   - Add dumps of game-specific globals (heap handles, state flags)
 *   - Add SEH simulation if your game uses __try/__except
 */
/* Name the guest function a fault happened in, and recover the call chain.
 *
 * Recompiled code faults as ordinary native code, so the exception record
 * carries a host RIP and nothing else -- there is no guest program counter to
 * report, and the host address changes every build. Two things recover the
 * guest view:
 *
 *   - every generated function is a real symbol in the image (sub_005A03C0
 *     and so on), so the linker's PDB already maps host address back to guest
 *     function. dbghelp turns an anonymous RIP into that name.
 *
 *   - every lifted call pushes its guest return address onto the guest stack
 *     before jumping, so the stack still holds the chain. Scanning up from esp
 *     for values inside the code sections recovers it.
 *
 * ponytail: the stack scan is a scan, not a frame walk -- these are FPO frames
 * with no reliable ebp chain, so there is nothing to walk. It over-reports,
 * since addresses from returned-from calls linger below esp, but naming the
 * guest function is the whole question at a fault.
 *
 * Requires linking dbghelp and keeping the .pdb beside the .exe.
 */
static void print_guest_context(void *rip)
{
    /* SYMBOL_INFO is variable-length: the name is written past the struct, so
     * it must be over-allocated with MaxNameLen set to the slack. */
    char buf[sizeof(SYMBOL_INFO) + 256];
    SYMBOL_INFO *sym = (SYMBOL_INFO *)buf;
    DWORD64 disp = 0;

    memset(buf, 0, sizeof(buf));
    sym->SizeOfStruct = sizeof(SYMBOL_INFO);
    sym->MaxNameLen = 255;
    if (SymFromAddr(GetCurrentProcess(), (DWORD64)(uintptr_t)rip, &disp, sym))
        fprintf(stderr, "  in %s+0x%llX\n",
                sym->Name, (unsigned long long)disp);

    if (g_xbox_mem_offset && g_esp) {
        const uint32_t *sp =
            (const uint32_t *)((uintptr_t)g_xbox_mem_offset + g_esp);
        int shown = 0, i;
        fprintf(stderr, "  guest stack (return addresses, innermost first):\n");
        for (i = 0; i < 256 && shown < 24; i++) {
            uint32_t v = sp[i];
            if (v > g_xbox_code_lo && v < g_xbox_code_hi) {
                fprintf(stderr, "    [esp+%-4d] 0x%08X\n", i * 4, v);
                shown++;
            }
        }
        /* When the frame is gone, say so, and fall back on what is left.
         *
         * A fault inside a block copy leaves no return address in range: the
         * copy is a host memmove and its caller's frame is further up than
         * this reaches. Worse, a copy that ran past its buffer overwrites the
         * stack itself, so the list comes out empty exactly when it is most
         * needed -- and an empty list under a promising heading reads like
         * "nothing to see" rather than "the evidence is destroyed". */
        if (!shown)
            fprintf(stderr, "    (no return addresses in range)\n");

        /* Everything below only pays for itself when the scan came back
         * empty. A crash where the chain was recovered already says what
         * happened, and burying that under another twenty lines makes the
         * common report worse to read. */
        if (!shown) {
            uint32_t k;

            /* The indirect-call history, which the stack cannot overwrite.
             * recomp_manual.c prints this too, but only from
             * recomp_icall_fail_log -- a page fault inside a block copy
             * never reaches that path, and this is the same information by
             * the route the fault actually took.
             *
             * Declared here rather than included: main.c does not pull in
             * recomp_types.h, and recomp_manual.c spells it the same way. */
            extern volatile uint32_t g_icall_trace[16];
            extern volatile uint32_t g_icall_trace_idx;

            fprintf(stderr, "  recent ICALL targets:");
            for (k = 0; k < 16; k++)
                fprintf(stderr, " %08X",
                        g_icall_trace[(g_icall_trace_idx + k) & 15]);
            fprintf(stderr, "\n");

            /* The frame unfiltered. The pointers and lengths handed to
             * whatever faulted live here and look nothing like code, so the
             * filter above drops exactly what is wanted. On the crash this
             * was written for, one of these words was the end of the mapped
             * RAM mirror -- which is what identified the fault as a copy
             * running off its buffer rather than a stray pointer. */
            for (i = 0; i < 20; i++)
                fprintf(stderr, "    raw[esp+%-4d] 0x%08X\n", i * 4, sp[i]);
        }
    }
}

static LONG CALLBACK veh_handler(PEXCEPTION_POINTERS ep)
{
    if (ep->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION) {
        uintptr_t fault_addr = ep->ExceptionRecord->ExceptionInformation[1];

        /*
         * GPU register probe at 0xFD000000 range.
         * Some games probe NV2A registers directly. On real hardware this
         * returns GPU state; here we just skip the instruction.
         * TODO: Implement mini x86-64 decoder for instruction skipping,
         * or connect to the xbox_nv2a library for proper handling.
         */
        if (fault_addr >= 0xFD000000 && fault_addr < 0xFE000000) {
            return EXCEPTION_CONTINUE_SEARCH;
        }

        /* Trapped hardware registers (APU, USB OHCI) -> their models.
         *
         * The other half of RECOMP_AC97_READY: reporting the codec ready is
         * what lets DirectSoundCreate past its first gate, and from there it
         * drives the APU directly, so the registers have to fault to be seen.
         * "Handled" means the access was decoded and the instruction stepped
         * over, so execution resumes instead of unwinding. */
        if (xbox_VehMmioFault(ep))
            return EXCEPTION_CONTINUE_EXECUTION;

        fprintf(stderr, "[CRASH] Access violation at RIP=0x%llX, fault addr=0x%llX (%s)\n",
            (unsigned long long)ep->ContextRecord->Rip,
            (unsigned long long)fault_addr,
            ep->ExceptionRecord->ExceptionInformation[0] ? "write" : "read");
        fprintf(stderr, "  Xbox regs: eax=0x%08X ecx=0x%08X edx=0x%08X esp=0x%08X\n",
            g_eax, g_ecx, g_edx, g_esp);
        fprintf(stderr, "  Xbox regs: ebx=0x%08X esi=0x%08X edi=0x%08X\n",
            g_ebx, g_esi, g_edi);
        fprintf(stderr, "  Xbox VA of fault: 0x%08X\n",
            (uint32_t)(fault_addr - (uintptr_t)g_xbox_mem_offset));
        print_guest_context((void *)ep->ContextRecord->Rip);

        /*
         * TODO: Add game-specific diagnostics here. Examples:
         *
         * Dump CRT heap handle:
         *   uint32_t heap = *(uint32_t *)((uint8_t *)g_xbox_mem_offset + HEAP_HANDLE_VA);
         *   fprintf(stderr, "  CRT heap handle: 0x%08X\n", heap);
         *
         * Dump game state:
         *   uint32_t state = *(uint32_t *)((uint8_t *)g_xbox_mem_offset + GAME_STATE_VA);
         *   fprintf(stderr, "  Game state: %u\n", state);
         */

        /* Print native stack return addresses for debugging */
        {
            uintptr_t *sp = (uintptr_t *)ep->ContextRecord->Rsp;
            fprintf(stderr, "  Native stack (first 8 return addrs):\n");
            for (int i = 0; i < 64 && sp[i]; i++) {
                if (sp[i] >= 0x140000000ULL && sp[i] < 0x150000000ULL) {
                    fprintf(stderr, "    [%d] 0x%llX\n", i, (unsigned long long)sp[i]);
                }
            }
        }
        fflush(stderr);
    }

    return EXCEPTION_CONTINUE_SEARCH;
}

/* ── The window's game ─────────────────────────────────────── */

/* ── Typing ────────────────────────────────────────────────── */

/* Chat: Enter opens PSO's chat window, and the keys type into it through the
 * USB keyboard PSO reads (usb_keyboard.c) until PSO closes it.
 * With the keyboard not playing as a controller, typing a character opens it
 * too, as on the Xbox. An on-screen keyboard (names and the like): while one
 * is up, the keys type into it (text_input.c). Either way the keyboard plays
 * no pad while it types. */
#define CHAT_OPEN_MS 1000       /* give up on a chat window that doesn't open */
static volatile LONG s_chat, s_chat_opened;
static DWORD s_chat_since;

static void chat_start(void)
{
    s_chat_since = GetTickCount();
    InterlockedExchange(&s_chat_opened, 0);
    InterlockedExchange(&s_chat, 1);
    text_input_chat_typing(1);
}

/* Whether the keys are typing. Ends chat typing when the chat window has gone,
 * whoever closed it. */
static int typing(void)
{
    const TextTarget target = text_input_target();

    if (target == TEXT_SOFT)
        return 1;
    if (!s_chat)
        return 0;
    if (target == TEXT_CHAT_OPEN)
        InterlockedExchange(&s_chat_opened, 1);
    else if (target == TEXT_NONE || s_chat_opened
             || GetTickCount() - s_chat_since > CHAT_OPEN_MS) {
        InterlockedExchange(&s_chat, 0);
        text_input_chat_typing(0);
    }
    return s_chat != 0;
}

static int window_typing(void)
{
    return typing();
}

/* The keys PSO's chat window knows, as USB keyboard usages. */
static uint8_t chat_usage(WPARAM vk)
{
    switch (vk) {
    case VK_RETURN: return 0x28;
    case VK_ESCAPE: return 0x29;
    case VK_BACK:   return 0x2A;
    case VK_DELETE: return 0x4C;
    case VK_RIGHT:  return 0x4F;
    case VK_LEFT:   return 0x50;
    case VK_DOWN:   return 0x51;
    case VK_UP:     return 0x52;
    }
    return 0;
}

/* 1: the message was typing. */
static int typing_input(UINT m, WPARAM w, LPARAM l)
{
    const int was_typing = typing();
    const TextTarget target = text_input_target();
    const int pad_keys = *setting_value(SET_KEYBOARD) != '0';
    const int repeat = m == WM_KEYDOWN && (l & (1 << 30))
                       && (w == VK_RETURN || w == VK_ESCAPE);  /* one send, one close */

    if (target == TEXT_SOFT) {
        static const struct { WPARAM vk; TextKey key; } keys[] = {
            { VK_RETURN, TEXT_KEY_ENTER }, { VK_ESCAPE, TEXT_KEY_ESC },
            { VK_BACK, TEXT_KEY_BACKSPACE }, { VK_DELETE, TEXT_KEY_DELETE },
            { VK_LEFT, TEXT_KEY_LEFT }, { VK_RIGHT, TEXT_KEY_RIGHT },
        };
        size_t i;
        if (m == WM_CHAR) {
            text_input_soft_char((unsigned)w);
            return 1;
        }
        if (m != WM_KEYDOWN)
            return 0;
        for (i = 0; !repeat && i < sizeof keys / sizeof keys[0]; i++)
            if (keys[i].vk == w)
                text_input_soft_key(keys[i].key);
        return 1;
    }

    if (!was_typing) {
        if (target != TEXT_CHAT_READY && target != TEXT_CHAT_OPEN)
            return 0;
        if (m == WM_KEYDOWN && w == VK_RETURN && !repeat) {
            chat_start();
            text_input_open_chat();
            xbox_InputKeysClear();          /* a held key stops walking */
            return 1;
        }
        if (m == WM_CHAR && !pad_keys && text_input_chat_char((unsigned)w)) {
            chat_start();
            return 1;
        }
        return 0;
    }

    if (m == WM_CHAR) {
        text_input_chat_char((unsigned)w);
        return 1;
    }
    if (m != WM_KEYDOWN)
        return 0;
    if (chat_usage(w) && !repeat)
        usb_keyboard_tap(chat_usage(w), 0);
    return 1;           /* typing ends when PSO closes the window: Enter sends,
                           Esc empties it and Esc again closes it */
}

/* RECOMP_TYPE_LIVE=<file>: in a run without a window, whatever is appended to
 * the file is typed as if on the window's keyboard, through typing_input.
 * {enter} {esc} {bs} {left} {right} name keys; line breaks are ignored. */
static DWORD WINAPI headless_type_thread(LPVOID param)
{
    static const struct { const char *name; WPARAM vk; } keys[] = {
        { "enter", VK_RETURN }, { "esc", VK_ESCAPE }, { "bs", VK_BACK },
        { "left", VK_LEFT }, { "right", VK_RIGHT },
    };
    const char *path = (const char *)param;
    long consumed = -1;
    char name[16];
    int naming = -1, c;

    for (;; Sleep(100)) {
        typing();       /* no window or pad asks here */
        FILE *f = fopen(path, "rb");
        if (!f)
            continue;
        fseek(f, 0, SEEK_END);
        if (consumed < 0 || ftell(f) < consumed)    /* skip an earlier run's */
            consumed = ftell(f);
        if (fseek(f, consumed, SEEK_SET) == 0)
            while ((c = fgetc(f)) != EOF) {
                consumed++;
                if (c == '\n' || c == '\r')
                    continue;
                if (naming < 0 && c == '{') {
                    naming = 0;
                    continue;
                }
                if (naming >= 0 && c != '}') {
                    if (naming < (int)sizeof name - 1)
                        name[naming++] = (char)c;
                    continue;
                }
                if (naming >= 0) {
                    size_t i;
                    name[naming] = 0;
                    naming = -1;
                    for (i = 0; i < sizeof keys / sizeof keys[0]; i++)
                        if (!strcmp(name, keys[i].name))
                            typing_input(WM_KEYDOWN, keys[i].vk, 0);
                } else {
                    typing_input(WM_CHAR, (WPARAM)c, 0);
                }
                Sleep(60);              /* a quick typist */
            }
        fclose(f);
    }
    return 0;
}

/* A screen has the input: the game sees pads nobody touches. */
static volatile LONG s_blocked;

/* Mouselook ([Input] MouseCamera): while the game window is in front and no
 * screen is up, the cursor is hidden and held in the middle of the window, and
 * the mouse's raw movement turns the camera (analog_camera.c). Esc (the
 * settings screen) or another window lets the mouse go; moving it over the
 * window takes it back. */
static int s_mouse_held;
static double s_mouse_rest;             /* the turn not yet passed on, under a yaw unit */

static double mouse_speed(void)         /* yaw units a count, 0: off */
{
    const char *v = setting_value(SET_MOUSE_CAMERA);
    const double degrees = (*v | 32) == 's' ? 0.04 : (*v | 32) == 'm' ? 0.08 : (*v | 32) == 'f' ? 0.15 : 0.0;
    return degrees * 65536.0 / 360.0;
}

static void mouse_clip(HWND h)
{
    RECT r;
    POINT c;

    GetClientRect(h, &r);
    c.x = (r.left + r.right) / 2;
    c.y = (r.top + r.bottom) / 2;
    ClientToScreen(h, &c);
    r.left = c.x; r.top = c.y; r.right = c.x + 1; r.bottom = c.y + 1;
    ClipCursor(&r);
}

static void mouse_release(void)
{
    if (s_mouse_held) {
        s_mouse_held = 0;
        ClipCursor(NULL);
    }
}

/* Hold the mouse if mouselook is on and the game has the window. */
static void mouse_take(HWND h)
{
    static int registered;

    if (s_mouse_held || s_blocked || mouse_speed() == 0.0 || GetForegroundWindow() != h)
        return;
    if (!registered) {
        RAWINPUTDEVICE mouse = { 0x01, 0x02, 0, h };     /* generic desktop, mouse */
        registered = RegisterRawInputDevices(&mouse, 1, sizeof mouse);
        if (!registered)
            return;
    }
    s_mouse_held = 1;
    s_mouse_rest = 0.0;
    mouse_clip(h);
}

static void mouse_moved(HRAWINPUT input)
{
    RAWINPUT raw;
    UINT size = sizeof raw;
    double turn;
    int32_t whole;

    if (!s_mouse_held || GetRawInputData(input, RID_INPUT, &raw, &size, sizeof raw.header) == (UINT)-1
            || raw.header.dwType != RIM_TYPEMOUSE || (raw.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE))
        return;
    turn = raw.data.mouse.lLastX * mouse_speed() + s_mouse_rest;
    whole = (int32_t)turn;
    s_mouse_rest = turn - whole;
    if (whole)
        analog_camera_mouse(whole);
}

/* Keys and mouse buttons go in the SDK's key table, which its keyboard pad
 * reads, the way its own window (fb_present.c) puts them there. */
static int game_input(HWND h, UINT m, WPARAM w, LPARAM l, LRESULT *result)
{
    int side, vk, down = 0;

    if (typing_input(m, w, l))
        return 1;
    switch (m) {
    case WM_INPUT:
        mouse_moved((HRAWINPUT)l);
        return 0;                       /* DefWindowProc cleans up after it */

    case WM_MOUSEMOVE:
        mouse_take(h);
        if (s_mouse_held && mouse_speed() == 0.0)
            mouse_release();            /* turned off in the settings */
        return 0;

    case WM_SETCURSOR:
        if (s_mouse_held && LOWORD(l) == HTCLIENT) {
            SetCursor(NULL);
            *result = TRUE;
            return 1;
        }
        return 0;

    case WM_SIZE:
    case WM_MOVE:
        if (s_mouse_held)
            mouse_clip(h);
        return 0;

    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
        /* Down already: either in the table, or pressed in the settings
         * screen, which the game must not see. */
        if (l & (1 << 30))
            return m == WM_KEYDOWN;
        xbox_InputKeySet((int)w, 1);
        /* Shift, Ctrl and Alt are also their own side's key. */
        side = xbox_InputWin32SideVk((int)w, (uint32_t)l);
        if (side)
            xbox_InputKeySet(side, 1);
        return m == WM_KEYDOWN;         /* Windows still gets Alt+F4 */

    case WM_KEYUP:
    case WM_SYSKEYUP:
        xbox_InputKeySet((int)w, 0);
        side = xbox_InputWin32SideVk((int)w, (uint32_t)l);
        if (side)
            xbox_InputKeySet(side, 0);
        /* With both Shifts down Windows sends one key-up, for the last. */
        if (w == VK_SHIFT) {
            xbox_InputKeySet(VK_LSHIFT, 0);
            xbox_InputKeySet(VK_RSHIFT, 0);
        }
        return m == WM_KEYUP;

    case WM_LBUTTONDOWN: case WM_LBUTTONUP:
    case WM_RBUTTONDOWN: case WM_RBUTTONUP:
    case WM_MBUTTONDOWN: case WM_MBUTTONUP:
    case WM_XBUTTONDOWN: case WM_XBUTTONUP:
        vk = xbox_InputWin32MouseVk(m, (uint32_t)w, &down);
        if (vk)
            xbox_InputKeySet(vk, down);
        /* Captured while one is down, so its release outside the window
         * still arrives. */
        if (down)
            SetCapture(h);
        else if (!(w & (MK_LBUTTON | MK_RBUTTON | MK_MBUTTON | MK_XBUTTON1 | MK_XBUTTON2)))
            ReleaseCapture();
        *result = m == WM_XBUTTONDOWN || m == WM_XBUTTONUP;
        return 1;

    case WM_KILLFOCUS:                  /* or a held key stays held for ever */
        xbox_InputKeysClear();
        mouse_release();
        return 1;
    }
    return 0;
}

static int camera_mode(void)
{
    const char *v = setting_value(SET_ANALOG_CAMERA);
    return (*v | 32) == 'h' ? ANALOG_CAMERA_HYBRID : (*v | 32) == 'm' ? ANALOG_CAMERA_MANUAL : ANALOG_CAMERA_OFF;
}

static SHORT stick(int v)
{
    return (SHORT)(v > 32767 ? 32767 : v);
}

/* A port's pad, through the player's layouts. Port n is XInput's pad n, and the
 * keyboard plays on the first. Every port has the same layouts; to give players
 * their own, choose them here. */
static DWORD read_pad(DWORD port, XBOX_INPUT_STATE *state)
{
    const int keyboard = port == 0 && *setting_value(SET_KEYBOARD) != '0';
    const int keys = !typing() && keyboard;     /* asked every time: that is what ends chat typing */
    static DWORD packet;
    XINPUT_STATE xi;
    XBOX_GAMEPAD *g = &state->Gamepad;
    int in[CONTROL_COUNT] = { 0 }, c;
    const DWORD result = XInputGetState(port, &xi);

    analog_move_enable(*setting_value(SET_ANALOG_MOVE) != '0');     /* as the settings change */
    hud_font_enable(*setting_value(SET_HUD_FONT) == 'c');
    guest_frame_set_hud_edges(*setting_value(SET_HUD_EDGES) != '0');
    guest_frame_set_draw_distance((float)atof(setting_value(SET_DRAW_DISTANCE)));
    analog_camera_mode(camera_mode());
    memset(state, 0, sizeof *state);
    state->dwPacketNumber = ++packet;
    if (result == ERROR_SUCCESS) {
        const XINPUT_GAMEPAD *p = &xi.Gamepad;
        int pressed[PAD_CODES];

        pad_pressed(pressed, p->wButtons, p->bLeftTrigger, p->bRightTrigger,
                    p->sThumbLX, p->sThumbLY, p->sThumbRX, p->sThumbRY);
        layout_resolve(LAYOUT_PAD, pressed, in);
    }
    if (keys) {
        int pressed[KEY_CODES];

        for (c = 0; c < KEY_CODES; c++)
            pressed[c] = xbox_FramebufferKeyDown(c) ? PRESS_FULL : 0;
        layout_resolve(LAYOUT_KEYBOARD, pressed, in);
    }
    if (!s_blocked) {
        for (c = CTL_UP; c <= CTL_RIGHT_THUMB; c++)
            if (in[c] >= PRESS_FULL / 2)
                g->wButtons |= (WORD)(1 << c);
        for (c = CTL_A; c <= CTL_WHITE; c++)
            g->bAnalogButtons[c - CTL_A] = in[c] >= PRESS_FULL / 2 ? 255 : 0;
        for (c = CTL_LEFT_TRIGGER; c <= CTL_RIGHT_TRIGGER; c++)
            g->bAnalogButtons[c - CTL_A] = (BYTE)(in[c] >= 255 * 128 ? 255 : in[c] / 128);
        g->sThumbLX = stick(in[CTL_LS_RIGHT] - in[CTL_LS_LEFT]);
        g->sThumbLY = stick(in[CTL_LS_UP] - in[CTL_LS_DOWN]);
        g->sThumbRX = stick(in[CTL_RS_RIGHT] - in[CTL_RS_LEFT]);
        g->sThumbRY = stick(in[CTL_RS_UP] - in[CTL_RS_DOWN]);
        mkb_merge(port, state);
    }
    return keyboard || (port == 0 && mkb_enabled()) ? ERROR_SUCCESS : result;
}

static void block_input(int on)
{
    InterlockedExchange(&s_blocked, on);
    xbox_InputKeysClear();
    if (on)
        mouse_release();
    ReleaseCapture();
}

static void game_closing(void)
{
    recomp_exit_hook_run("window");
}

/* When the game last opened, made or deleted anything of its saves. A save is
 * many steps (PSO deletes the whole save, then writes it again file by file)
 * with nothing open between them, so "recently" is what counts, not "now". The
 * files a delete removes inside the save don't come by here, but the save's
 * folder, opened first, does. */
#define SAVE_QUIET_MS 2000
static volatile LONG s_save_touched;

static void watch_path(const char *xbox_path)
{
    const char *p;
    for (p = xbox_path; *p; p++)
        if (!_strnicmp(p, "\\UDATA", 6)) {
            InterlockedExchange(&s_save_touched, (LONG)GetTickCount());
            return;
        }
}

static int game_saving(void)
{
    const LONG t = s_save_touched;
    return t && GetTickCount() - (DWORD)t < SAVE_QUIET_MS;
}

/* The menu is open over the game (pso.ini [Enhancements] PauseInMenu): the
 * console stands still, once a save in progress is done, but never online. */
static volatile LONG s_pause;

static int held(void)
{
    return s_pause && !game_saving() && !pso_online();
}

static int pause_game(int on)
{
    InterlockedExchange(&s_pause, on);
    return held();
}

static int acquire_shared_cb(uintptr_t *handle, uint32_t *w, uint32_t *h, uint64_t *generation)
{
    GuestSharedFrame sf;
    if (!guest_frame_acquire_shared(&sf))
        return 0;
    if (handle) *handle = sf.handle;
    if (w) *w = sf.w;
    if (h) *h = sf.h;
    if (generation) *generation = sf.generation;
    return 1;
}

static int render_interp_cb(uintptr_t *handle, uint32_t *w, uint32_t *h, uint64_t *generation)
{
    GuestSharedFrame sf;
    if (!guest_frame_render_interp(&sf))
        return 0;
    if (handle) *handle = sf.handle;
    if (w) *w = sf.w;
    if (h) *h = sf.h;
    if (generation) *generation = sf.generation;
    return 1;
}

static int run_window(int skip_launch)
{
    static const WindowGame game = { pso_boot, guest_frame_copy, game_input, block_input, guest_frame_title, game_closing,
                                     game_saving, guest_frame_set_target_size, guest_frame_set_aspect,
                                     acquire_shared_cb, guest_frame_disable_shared, guest_frame_stats,
                                     guest_frame_set_interp, render_interp_cb, window_typing, pause_game, &g_rooms,
                                     pso_in_session };
    WindowOptions o = { 0 };

    o.skip_launch = skip_launch;
    guest_frame_enable();
    g_xbox_hold_hook = held;
    usb_gamepad_set_source(read_pad);
    return window_main(&game, &o);
}

/* A headless run with RECOMP_FRAME_RATE above 30: nothing shows the in-between
 * frames, so this asks for them at that rate as the window would, for tests.
 * RECOMP_INTERP_LIVE=<file> switches it as it runs, for A/B in one scene: the
 * file starts with 0 (off), 1 (on) or 2 (record the draws, show nothing). */
static DWORD WINAPI headless_interp_thread(LPVOID param)
{
    LONGLONG step, next;
    LARGE_INTEGER f, now;
    GuestSharedFrame sf;
    const char *live = getenv("RECOMP_INTERP_LIVE");
    int mode = '1', n = 0;
    uint32_t *pixels = NULL, cap = 0, w, h;

    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&now);
    step = f.QuadPart / (int)(intptr_t)param;
    next = now.QuadPart;
    for (;;) {
        if (live && n++ % 30 == 0) {
            FILE *lf = fopen(live, "rb");
            int c = lf ? fgetc(lf) : EOF;
            if (lf) fclose(lf);
            if (c >= '0' && c <= '2' && c != mode) {
                mode = c;
                guest_frame_set_interp(mode != '0');
                fprintf(stderr, "[INTERP] live mode %c\n", mode);
            }
        }
        if (mode == '1' && !guest_frame_render_interp(&sf))
            guest_frame_render_interp_pixels(&pixels, &cap, &w, &h);    /* the Vulkan renderer's way */
        next += step;
        QueryPerformanceCounter(&now);
        if (now.QuadPart > next + step)
            next = now.QuadPart;
        while (now.QuadPart < next) {
            Sleep(1);
            QueryPerformanceCounter(&now);
        }
    }
}

/* ── WinMain ───────────────────────────────────────────────── */

int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance,
                   LPSTR lpCmdLine, int nCmdShow)
{
    (void)hInstance;
    (void)hPrevInstance;
    (void)nCmdShow;

    /* RECOMP_LOG_FILE: stderr to a file. The exe has no console, so under
     * Proton stderr otherwise goes nowhere (use a Wine path: Z:/home/...). */
    if (getenv("RECOMP_LOG_FILE"))
        freopen(getenv("RECOMP_LOG_FILE"), "w", stderr);

    /* Unbuffered output for immediate visibility during debugging */
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);

    settings_load();
    settings_export();
    analog_move_enable(*setting_value(SET_ANALOG_MOVE) != '0');     /* read_pad follows changes */
    hud_font_enable(*setting_value(SET_HUD_FONT) == 'c');
    guest_frame_set_hud_edges(*setting_value(SET_HUD_EDGES) != '0');
    guest_frame_set_draw_distance((float)atof(setting_value(SET_DRAW_DISTANCE)));
    analog_camera_mode(camera_mode());
    pso_set_defaults();
    {
        extern void (*g_xbox_path_hook)(const char *xbox_path);
        g_xbox_path_hook = watch_path;
    }

    /* Install VEH handler (first handler in chain) */
    /* Load symbols up front rather than from inside the handler: at fault
     * time the process is already in a bad way, and SymInitialize
     * allocates. Failure is not fatal -- the handler prints no name. */
    SymSetOptions(SYMOPT_DEFERRED_LOADS | SYMOPT_UNDNAME);
    SymInitialize(GetCurrentProcess(), NULL, TRUE);
    AddVectoredExceptionHandler(1, veh_handler);

    /* --play starts the game at once, without the launch screen. A headless run
     * has neither. */
    if (!getenv("RECOMP_FB_WINDOW")) {
        if (guest_frame_get_interp()) {
            int hz = atoi(getenv("RECOMP_FRAME_RATE"));
            guest_frame_enable();
            CreateThread(NULL, 0, headless_interp_thread,
                         (LPVOID)(intptr_t)(hz > 30 ? hz : 60), 0, NULL);
        }
        if (getenv("RECOMP_TYPE_LIVE"))
            CreateThread(NULL, 0, headless_type_thread, getenv("RECOMP_TYPE_LIVE"), 0, NULL);
        rooms_from_env();
        return pso_boot();
    }
    {
        const int rc = run_window(strstr(lpCmdLine, "--play") != NULL);
        rooms_end();
        return rc;
    }
}

/* Console entry point (for debugging -- lets you see printf output) */
int main(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    return WinMain(GetModuleHandle(NULL), NULL, GetCommandLineA(), SW_SHOW);
}
