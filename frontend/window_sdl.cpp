/* The game's window on Linux: SDL2 and OpenGL 3.3, as window_win32.cpp is
 * Win32 and Direct3D 11 on Windows, with the same RmlUi screens (frontend.cpp).
 *
 * The picture is the guest's own 640x480 frame, as the SDK's SDL window shows
 * it: the executor's flip copies it out (sdk/src/video/fb_present_sdl.c,
 * xbox_FramebufferWindowAttach/Latest) and this draws it 4:3 in the middle of
 * the window. Internal resolution, aspect ratio and in-between frames are the
 * Direct3D 11 renderer's, so the screens show those settings grayed out here,
 * and the frame rate is in the title bar rather than drawn over the picture.
 *
 * As on Windows the window owns the process main thread and the game runs on
 * a thread of its own, started by Play (or at once with --play). */
#include <SDL.h>
#include <pthread.h>
#include <sys/resource.h>
#include <unistd.h>

#include <RmlUi/Core.h>
#include "RmlUi_Renderer_GL3.h"
#include "RmlUi_Include_GL3.h"      /* glad's GL 3.3, loaded by RmlGL3::Initialize */

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "frontend.h"
#include "settings.h"
#include "window.h"

extern "C" {
/* sdk/src/video/video_player.h and sdk/src/input/xinput_xbox.h, whose own
 * includes are the SDK's, not ours. */
void xbox_FramebufferWindowAttach(uint32_t frame_event);
void xbox_FramebufferWindowDetach(void);
int  xbox_FramebufferWindowLatest(uint64_t *seq, const uint8_t **px, uint32_t *bpp, uint32_t *pitch);
void xbox_InputSetMainPump(int on);
int  xbox_InputAnyOpen(void);
void xbox_InputSdlInit(void);
}

static const WindowGame *s_game;
static SDL_Window *s_win;
static SDL_GLContext s_gl;
static bool s_running = true;
static bool s_ready;                /* the screens are loaded */
static bool s_started;              /* the game's thread has been started */
static volatile int s_done;         /* ...and has returned */
static int s_rc;
static bool s_playing;              /* it has shown a picture */
static uint32_t s_close_asked;      /* when closing was asked for while the game saved; 0: not */
static Uint32 s_wake_event;         /* a frame is ready, or the game returned */

#define CLOSE_WAIT_MS 10000         /* a game that never stops saving can still be closed */

static GLuint s_prog, s_vao, s_tex;
static GLint s_rect_loc;
static uint32_t s_tex_bpp;

static int fail(const char *what)
{
    fprintf(stderr, "[WINDOW] %s\n", what);
    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Phantasy Star Online", what, s_win);
    return 1;
}

/* ── Window ────────────────────────────────────────────────── */

static bool setting_on(int setting)
{
    return *setting_value(setting) != '0';
}

static int scale_setting()
{
    const int scale = atoi(setting_value(SET_WINDOW_SCALE));
    return scale < 1 || scale > 8 ? 2 : scale;
}

/* The largest scale up to the one asked for that fits the screen. */
static int fitting_scale(int scale)
{
    SDL_Rect work;
    const int display = s_win ? SDL_GetWindowDisplayIndex(s_win) : 0;
    if (SDL_GetDisplayUsableBounds(display < 0 ? 0 : display, &work) != 0)
        return scale;
    while (scale > 1 && (GAME_W * scale > work.w || GAME_H * scale > work.h))
        scale--;
    return scale;
}

/* Makes the window follow its settings. Cheap when nothing changed. */
static void apply_settings()
{
    static bool init, full;
    static int scale, vsync = -1;

    const bool want_full = setting_on(SET_FULLSCREEN);
    const int want_scale = scale_setting();
    const int want_vsync = setting_on(SET_VSYNC);
    if (!init) {                    /* as open_window made it */
        init = true;
        full = want_full;
        scale = want_scale;
    }
    if (want_vsync != vsync) {
        SDL_GL_SetSwapInterval(want_vsync);
        vsync = want_vsync;
    }
    if (want_full != full) {
        SDL_SetWindowFullscreen(s_win, want_full ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0);
        full = want_full;
    }
    if (want_scale != scale) {
        scale = want_scale;
        if (!full) {
            const int s = fitting_scale(scale);
            SDL_RestoreWindow(s_win);
            SDL_SetWindowSize(s_win, GAME_W * s, GAME_H * s);
            SDL_SetWindowPosition(s_win, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
        }
    }
}

static void toggle_fullscreen()
{
    setting_change(SET_FULLSCREEN, setting_on(SET_FULLSCREEN) ? "0" : "1");
}

/* Ending the process mid-save would leave the saves half written, and the game
 * would call them all damaged: wait until it has finished. */
static void ask_close()
{
    if (s_started && !s_done && s_game->saving && s_game->saving()) {
        if (!s_close_asked) {
            s_close_asked = SDL_GetTicks() | 1;
            SDL_SetWindowTitle(s_win, "Saving... the game closes when it's done");
        }
    } else {
        s_running = false;
    }
}

static bool open_window(const WindowOptions *o)
{
    Uint32 flags = SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIDDEN;

    /* Ctrl-C and SIGTERM keep their default meaning, as in the SDK's window. */
    SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS | SDL_INIT_GAMECONTROLLER) != 0)
        return false;
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_FLAGS, 0);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 0);
    SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 8);       /* RmlUi clips with it */
    if (!o->shot && setting_on(SET_FULLSCREEN))
        flags |= SDL_WINDOW_FULLSCREEN_DESKTOP;
    const int scale = o->shot ? 2 : fitting_scale(scale_setting());
    s_win = SDL_CreateWindow("Phantasy Star Online", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                             GAME_W * scale, GAME_H * scale, flags);
    if (!s_win)
        return false;
    SDL_SetWindowMinimumSize(s_win, GAME_W / 2, GAME_H / 2);
    s_gl = SDL_GL_CreateContext(s_win);
    if (!s_gl || SDL_GL_MakeCurrent(s_win, s_gl) != 0)
        return false;
    /* SDL2 starts with text input on, which would hand keys to an input
     * method; the screens turn it on for their text box. */
    SDL_StopTextInput();
    return true;
}

/* ── OpenGL ────────────────────────────────────────────────── */

static const char s_vs_src[] =
    "#version 330\n"
    "uniform vec4 u_rect;\n"                        /* x0 y0 x1 y1, clip space */
    "out vec2 v_uv;\n"
    "void main() {\n"
    "    vec2 c = vec2(float(gl_VertexID & 1), float(gl_VertexID >> 1));\n"
    "    v_uv = vec2(c.x, 1.0 - c.y);\n"            /* the frame's first row is its top */
    "    gl_Position = vec4(mix(u_rect.xy, u_rect.zw, c), 0.0, 1.0);\n"
    "}\n";

static const char s_fs_src[] =
    "#version 330\n"
    "uniform sampler2D u_tex;\n"
    "in vec2 v_uv;\n"
    "out vec4 o_colour;\n"
    "void main() { o_colour = vec4(texture(u_tex, v_uv).rgb, 1.0); }\n";  /* X8R8G8B8's X is anything */

static GLuint compile(GLenum type, const char *src)
{
    GLuint s = glCreateShader(type);
    GLint ok = 0;
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024] = {};
        glGetShaderInfoLog(s, sizeof log, nullptr, log);
        fprintf(stderr, "[WINDOW] shader: %s\n", log);
        glDeleteShader(s);
        return 0;
    }
    return s;
}

static bool open_picture()
{
    const GLuint vs = compile(GL_VERTEX_SHADER, s_vs_src), fs = compile(GL_FRAGMENT_SHADER, s_fs_src);
    GLint ok = 0;

    if (!vs || !fs)
        return false;
    s_prog = glCreateProgram();
    glAttachShader(s_prog, vs);
    glAttachShader(s_prog, fs);
    glLinkProgram(s_prog);
    glDeleteShader(vs);
    glDeleteShader(fs);
    glGetProgramiv(s_prog, GL_LINK_STATUS, &ok);
    if (!ok)
        return false;
    s_rect_loc = glGetUniformLocation(s_prog, "u_rect");
    glUseProgram(s_prog);
    glUniform1i(glGetUniformLocation(s_prog, "u_tex"), 0);
    glUseProgram(0);
    glGenVertexArrays(1, &s_vao);   /* core profile draws nothing without one */
    glGenTextures(1, &s_tex);
    glBindTexture(GL_TEXTURE_2D, s_tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glBindTexture(GL_TEXTURE_2D, 0);
    return true;
}

/* 640x480, R5G6B5 (bpp 2) or X8R8G8B8 (bpp 4), rows pitch bytes apart. */
static void upload_picture(const uint8_t *px, uint32_t bpp, uint32_t pitch)
{
    const GLenum format = bpp == 4 ? GL_BGRA : GL_RGB;
    const GLenum type = bpp == 4 ? GL_UNSIGNED_BYTE : GL_UNSIGNED_SHORT_5_6_5;

    glBindTexture(GL_TEXTURE_2D, s_tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, (GLint)(pitch / bpp));
    if (bpp != s_tex_bpp) {
        glTexImage2D(GL_TEXTURE_2D, 0, bpp == 4 ? GL_RGBA8 : GL_RGB8, GAME_W, GAME_H, 0, format, type, px);
        s_tex_bpp = bpp;
    } else {
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, GAME_W, GAME_H, format, type, px);
    }
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glBindTexture(GL_TEXTURE_2D, 0);
}

/* 4:3, as large as fits, in the middle. */
static void draw_picture(int w, int h)
{
    const float aspect = (float)GAME_W / GAME_H;
    const float sx = (float)w / h > aspect ? aspect * h / w : 1.0f;
    const float sy = (float)w / h > aspect ? 1.0f : w / (aspect * h);
    const GLint filter = (*setting_value(SET_FILTER) | 32) == 'p' ? GL_NEAREST : GL_LINEAR;

    if (!s_tex_bpp)
        return;
    glDisable(GL_BLEND);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, w, h);
    glUseProgram(s_prog);
    glUniform4f(s_rect_loc, -sx, -sy, sx, sy);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, s_tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
    glBindVertexArray(s_vao);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glBindVertexArray(0);
    glBindTexture(GL_TEXTURE_2D, 0);
    glUseProgram(0);
}

static void drop_picture()
{
    if (s_tex)
        glDeleteTextures(1, &s_tex);
    if (s_vao)
        glDeleteVertexArrays(1, &s_vao);
    if (s_prog)
        glDeleteProgram(s_prog);
    s_tex = s_vao = s_prog = 0;
}

/* The back buffer as a 32-bit BMP, bottom row first as BMPs are. */
static bool save_shot(const wchar_t *wpath, int w, int h)
{
    char path[4096];
    if (wcstombs(path, wpath, sizeof path) == (size_t)-1)
        return false;
    std::string px((size_t)w * h * 4, '\0');
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glReadBuffer(GL_BACK);
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    glReadPixels(0, 0, w, h, GL_BGRA, GL_UNSIGNED_BYTE, &px[0]);
    FILE *f = fopen(path, "wb");
    if (!f)
        return false;
    const uint32_t size = 54 + (uint32_t)px.size();
    uint8_t hdr[54] = { 'B', 'M' };
    auto put32 = [&](int at, uint32_t v) { memcpy(hdr + at, &v, 4); };
    put32(2, size);
    put32(10, 54);
    put32(14, 40);
    put32(18, (uint32_t)w);
    put32(22, (uint32_t)h);
    hdr[26] = 1;
    hdr[28] = 32;
    put32(34, (uint32_t)px.size());
    const bool ok = fwrite(hdr, 1, sizeof hdr, f) == sizeof hdr && fwrite(px.data(), 1, px.size(), f) == px.size();
    return fclose(f) == 0 && ok;
}

/* ── Main loop ─────────────────────────────────────────────── */

static void *game_thread(void *)
{
    SDL_Event ev;

    s_rc = s_game->run();
    __atomic_store_n(&s_done, 1, __ATOMIC_RELEASE);
    memset(&ev, 0, sizeof ev);
    ev.type = s_wake_event;
    SDL_PushEvent(&ev);
    return nullptr;
}

static bool start_game()
{
    pthread_attr_t attr;
    pthread_t th;
    struct rlimit rl;
    size_t stack = 64u << 20;

    if (!s_game || !s_game->run) {
        frontend_status("There is no game in this program");
        return true;
    }
    frontend_status("Starting...");
    settings_export();
    /* Recompiled code recurses on the native stack: at least the main
     * thread's, and generously more, as the SDK's SDL window gives it. */
    if (getrlimit(RLIMIT_STACK, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY && rl.rlim_cur > stack)
        stack = (size_t)rl.rlim_cur;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, stack);
    const int rc = pthread_create(&th, &attr, game_thread, nullptr);
    pthread_attr_destroy(&attr);
    if (rc != 0)
        return false;
    pthread_detach(th);
    s_started = true;
    return true;
}

/* UTF-32 (Linux's wchar_t) to UTF-8, for SDL. */
static std::string utf8(const wchar_t *w)
{
    std::string out;
    for (; *w; w++) {
        const uint32_t c = (uint32_t)*w;
        if (c < 0x80) {
            out += (char)c;
        } else if (c < 0x800) {
            out += (char)(0xC0 | (c >> 6));
            out += (char)(0x80 | (c & 0x3F));
        } else if (c < 0x10000) {
            out += (char)(0xE0 | (c >> 12));
            out += (char)(0x80 | ((c >> 6) & 0x3F));
            out += (char)(0x80 | (c & 0x3F));
        } else {
            out += (char)(0xF0 | (c >> 18));
            out += (char)(0x80 | ((c >> 12) & 0x3F));
            out += (char)(0x80 | ((c >> 6) & 0x3F));
            out += (char)(0x80 | (c & 0x3F));
        }
    }
    return out;
}

static bool has_focus()
{
    return (SDL_GetWindowFlags(s_win) & SDL_WINDOW_INPUT_FOCUS) != 0;
}

/* The window's own keys; true when the key was one. */
static bool window_key(const SDL_Event &ev)
{
    if (ev.type != SDL_KEYDOWN)
        return false;
    const SDL_Keycode k = ev.key.keysym.sym;
    if (k == SDLK_F11 || ((k == SDLK_RETURN || k == SDLK_KP_ENTER) && (ev.key.keysym.mod & KMOD_ALT))) {
        if (!ev.key.repeat)
            toggle_fullscreen();
        return true;
    }
    if (k == SDLK_ESCAPE && s_playing && !frontend_visible() && !(s_game->typing && s_game->typing())) {
        if (!ev.key.repeat)
            frontend_open_settings();
        return true;
    }
    return false;
}

int window_main(const WindowGame *game, const WindowOptions *o)
{
    uint64_t seq = 0;
    uint32_t titled = 0;
    int frames = 0, rc = 0;
    bool blocked = false;

    s_game = game;
    if (!open_window(o))
        return fail((std::string("Could not open a window with OpenGL 3.3: ") + SDL_GetError()).c_str());
    Rml::String gl_message;
    if (!RmlGL3::Initialize(&gl_message) || !open_picture())
        return fail("Could not start OpenGL 3.3. The game needs a graphics driver that supports it.");
    fprintf(stderr, "[WINDOW] %s %s\n", gl_message.c_str(), (const char *)glGetString(GL_RENDERER));
    if (!frontend_init(s_win, game ? game->read_pad : nullptr))
        return fail("Could not load the screens from the \"ui\" folder beside the program.");
    s_ready = true;

    s_wake_event = SDL_RegisterEvents(1);
    if (s_wake_event == (Uint32)-1)
        return fail("Could not register an SDL event.");
    /* The flips copy into the SDK's slots from here on, and wake this loop. */
    xbox_FramebufferWindowAttach(s_wake_event);
    /* This thread pumps SDL's events, which also updates the pads; the
     * game's threads then only read them. */
    xbox_InputSetMainPump(1);
    xbox_InputSdlInit();

    if (!o->shot) {
        SDL_ShowWindow(s_win);
        apply_settings();
    }
    if (o->skip_launch && !start_game())
        return fail("Could not start the game.");

    while (s_running) {
        SDL_Event ev;

        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_QUIT) {
                ask_close();
                continue;
            }
            if (ev.type == s_wake_event || window_key(ev))
                continue;
            if (s_ready && frontend_visible()) {
                frontend_event(ev);
                /* The game still hears that the window lost the focus. */
                if (ev.type == SDL_WINDOWEVENT && s_started && s_game->input)
                    s_game->input(&ev);
            } else if (s_started && s_game->input) {
                s_game->input(&ev);
            }
        }
        if (s_started && __atomic_load_n(&s_done, __ATOMIC_ACQUIRE)) {
            rc = s_rc;
            break;
        }
        const bool held = has_focus() && frontend_poll_pads();
        switch (frontend_action()) {
        case FRONTEND_PLAY:
            if (!s_started && !start_game()) {
                rc = fail("Could not start the game.");
                s_running = false;
            }
            break;
        case FRONTEND_QUIT:
            ask_close();
            break;
        default:
            break;
        }
        if (s_close_asked && (!s_game->saving() || SDL_GetTicks() - s_close_asked >= CLOSE_WAIT_MS))
            s_running = false;
        if (!s_running)
            break;
        if (!o->shot)
            apply_settings();

        const uint8_t *px = nullptr;
        uint32_t bpp = 0, pitch = 0;
        if (s_started && xbox_FramebufferWindowLatest(&seq, &px, &bpp, &pitch)) {
            upload_picture(px, bpp, pitch);
            if (!s_playing) {
                s_playing = true;
                frontend_in_game();
            }
        }
        /* After a screen closes the game waits for the pads to be let go, so it
         * doesn't see the button that closed it. */
        const bool block = frontend_visible() || (blocked && held);
        if (s_started && block != blocked) {
            s_game->block_input(block);
            blocked = block;
        }
        if (s_started && !s_close_asked && SDL_GetTicks() - titled >= 1000) {
            wchar_t title[128] = {};
            s_game->title(title, 128);
            SDL_SetWindowTitle(s_win, utf8(title).c_str());
            titled = SDL_GetTicks();
        }

        if (SDL_GetWindowFlags(s_win) & (SDL_WINDOW_MINIMIZED | SDL_WINDOW_HIDDEN)) {
            if (!o->shot) {
                SDL_Delay(16);
                continue;
            }
        }
        int w = 0, h = 0;
        SDL_GL_GetDrawableSize(s_win, &w, &h);
        if (w <= 0 || h <= 0) {
            SDL_Delay(16);
            continue;
        }
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glViewport(0, 0, w, h);
        glDisable(GL_SCISSOR_TEST);
        glClearColor(0, 0, 0, 1);
        glClearStencil(0);
        glClear(GL_COLOR_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
        if (s_playing)
            draw_picture(w, h);
        if (frontend_visible())
            frontend_draw(w, h);

        /* Half a second in, the opening transition has finished. */
        if (o->shot && ++frames == 30) {
            if (!save_shot(o->shot, w, h))
                rc = fail("Could not save the picture.");
            break;
        }
        SDL_GL_SwapWindow(s_win);
        if (o->shot || !setting_on(SET_VSYNC))
            SDL_Delay(16);
    }

    xbox_FramebufferWindowDetach();
    if (s_started && !__atomic_load_n(&s_done, __ATOMIC_ACQUIRE)) {
        /* _exit, not a return: the game's threads are still running, and an
         * orderly exit can wait on a lock one of them held. */
        if (s_game->closing)
            s_game->closing();
        fflush(stdout);
        fflush(stderr);
        _exit(rc);
    }
    s_ready = false;
    frontend_shutdown();
    drop_picture();
    RmlGL3::Shutdown();
    SDL_GL_DeleteContext(s_gl);
    SDL_DestroyWindow(s_win);
    /* SDL stays up while a pad is open: the game's threads may still read it. */
    if (!xbox_InputAnyOpen())
        SDL_Quit();
    return rc;
}
