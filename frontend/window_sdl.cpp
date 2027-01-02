/* The game's window on Linux and Android: SDL2 and OpenGL 3.3 (ES 3.2 on
 * Android), as window_win32.cpp is Win32 and Direct3D 11 on Windows, with the
 * same RmlUi screens (frontend.cpp).
 *
 * The picture comes from the game as on Windows (copy_frame: guest_frame.c,
 * the guest's frame or a larger one the renderer gives), drawn at the display
 * aspect the Aspect ratio setting asks for, which the game's widescreen code
 * also follows. Settings this window can't do yet show grayed out on the
 * screens (frontend.cpp, unsupported()); the frame rate is in the title bar.
 *
 * As on Windows the window owns the process main thread and the game runs on
 * a thread of its own, started by Play (or at once with --play). */
#include <SDL.h>
#include <pthread.h>
#include <sys/resource.h>
#include <unistd.h>

#include <RmlUi/Core.h>
#include "RmlUi_Renderer_GL3.h"
#if defined(__ANDROID__)
#include <GLES3/gl32.h>
#define GL_NAME "OpenGL ES 3.2"
#define GLSL_VERSION "#version 320 es\nprecision highp float;\n"
#define FRAME_FORMAT GL_RGBA        /* no GL_BGRA here: the shader swaps red and blue */
#define FRAME_RGB "bgr"
#else
#include "RmlUi_Include_GL3.h"      /* glad's GL 3.3, loaded by RmlGL3::Initialize */
#define GL_NAME "OpenGL 3.3"
#define GLSL_VERSION "#version 330\n"
#define FRAME_FORMAT GL_BGRA
#define FRAME_RGB "rgb"
#endif

#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <strings.h>
#include <vector>

#include "frontend.h"
#include "savesync.h"
#include "settings.h"
#include "window.h"

extern "C" {
/* sdk/src/input/xinput_xbox.h and keyboard_sdl.h, whose own includes are the
 * SDK's, not ours. */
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
static int s_vsync = -1;            /* the swap interval set; -1: none yet */
static uint32_t s_close_asked;      /* when closing was asked for while the game saved; 0: not */
static Uint32 s_wake_event;         /* the game returned */

#define CLOSE_WAIT_MS 10000         /* a game that never stops saving can still be closed */

static GLuint s_prog, s_vao, s_tex;
static GLint s_rect_loc;
static uint32_t s_tex_w, s_tex_h;   /* 0: no picture yet */
static float s_active_aspect = (float)GAME_W / GAME_H;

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

/* Frame rate: 30 (the game's own), 60, 120, or 0 to match the monitor;
 * above 30 the frames between come from the renderer (interp_pixels). */
static int desired_interp_fps()
{
    const char *v = setting_value(SET_FRAME_RATE);
    if (!v || !*v || strcmp(v, "30") == 0)
        return 30;
    if (strcasecmp(v, "monitor") == 0)
        return 0;
    const int fps = atoi(v);
    return fps == 60 || fps == 120 ? fps : 30;
}

static int monitor_refresh_hz()
{
    SDL_DisplayMode m;
    const int display = s_win ? SDL_GetWindowDisplayIndex(s_win) : 0;
    if (SDL_GetCurrentDisplayMode(display < 0 ? 0 : display, &m) == 0 && m.refresh_rate > 0)
        return m.refresh_rate;
    return 60;
}

static int scale_setting()
{
    const int scale = atoi(setting_value(SET_WINDOW_SCALE));
    return scale < 1 || scale > 8 ? 2 : scale;
}

/* The display aspect, as window_win32.cpp works it out: a fixed one from the
 * setting, or the window's own for "window"; never narrower than 4:3. */
static float clamp_aspect(float a)
{
    const float min_a = (float)GAME_W / GAME_H;
    if (!(a > 0.0f))
        return min_a;
    if (a < min_a) return min_a;
    if (a > 3.6f)  return 3.6f;
    return a;
}

static float fixed_aspect_setting()     /* 0: match the window */
{
    const char *val = setting_value(SET_ASPECT_RATIO);
    float ax = 0.0f, ay = 0.0f;
    if (strcasecmp(val, "window") == 0)
        return 0.0f;
    if (sscanf(val, "%f:%f", &ax, &ay) == 2 && ax > 0.0f && ay > 0.0f)
        return clamp_aspect(ax / ay);
    const double f = atof(val);
    return f > 0.0 ? clamp_aspect((float)f) : ((float)GAME_W / GAME_H);
}

static float desired_aspect(int cw, int ch)
{
    const float fixed = fixed_aspect_setting();
    if (fixed > 0.0f)
        return fixed;
    return cw > 0 && ch > 0 ? clamp_aspect((float)cw / (float)ch) : ((float)GAME_W / GAME_H);
}

static float window_aspect()            /* what a window of a given scale is sized for */
{
    const float fixed = fixed_aspect_setting();
    return fixed > 0.0f ? fixed : (float)GAME_W / GAME_H;
}

static int base_width(float aspect)
{
    return (int)std::lround(GAME_H * clamp_aspect(aspect));
}

/* The largest scale up to the one asked for that fits the screen. */
static int fitting_scale(int scale, float aspect)
{
    SDL_Rect work;
    const int display = s_win ? SDL_GetWindowDisplayIndex(s_win) : 0;
    if (SDL_GetDisplayUsableBounds(display < 0 ? 0 : display, &work) != 0)
        return scale;
    while (scale > 1 && (base_width(aspect) * scale > work.w || GAME_H * scale > work.h))
        scale--;
    return scale;
}

/* Makes the window follow its settings. Cheap when nothing changed. */
static void apply_settings()
{
    static bool init, full;
    static int scale;
    static float fixed;

#if defined(__ANDROID__)
    const bool want_full = true;    /* an app always fills the screen; this hides the system's bars */
#else
    const bool want_full = setting_on(SET_FULLSCREEN);
#endif
    const int want_scale = scale_setting();
    const int want_vsync = setting_on(SET_VSYNC);
    const float want_fixed = fixed_aspect_setting();
    if (!init) {                    /* as open_window made it: windowed */
        init = true;
        full = false;
        scale = want_scale;
        fixed = want_fixed;
    }
    if (want_vsync != s_vsync) {
        SDL_GL_SetSwapInterval(want_vsync);
        s_vsync = want_vsync;
    }
    if (want_full != full) {
        SDL_SetWindowFullscreen(s_win, want_full ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0);
        full = want_full;
    }
    /* A new size, or a new fixed aspect: the window takes its shape. */
    if (want_scale != scale || (want_fixed > 0.0f && std::fabs(want_fixed - fixed) > 0.001f)) {
        scale = want_scale;
        fixed = want_fixed;
        if (!full) {
            const float aspect = window_aspect();
            const int s = fitting_scale(scale, aspect);
            SDL_RestoreWindow(s_win);
            SDL_SetWindowSize(s_win, base_width(aspect) * s, GAME_H * s);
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

/* Asked to end (Steam and the desktop do so): as closing the window, so a save is
 * finished and synced. A second time it ends the process at once. */
static volatile sig_atomic_t s_term;

static void on_term(int)
{
    s_term = 1;
}

static bool open_window(const WindowOptions *o)
{
    Uint32 flags = SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIDDEN;

    /* Ctrl-C keeps its default meaning, as in the SDK's window; SIGTERM is on_term's. */
    SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
    SDL_SetHint(SDL_HINT_ANDROID_TRAP_BACK_BUTTON, "1");    /* Back comes as a key: app_event */
    /* Steam can't see that a Wayland window has the focus, so in Desktop Mode it
     * keeps its desktop layout on: the pad's buttons arrive as keys. */
    if (getenv("SteamGameId") && !getenv("SDL_VIDEODRIVER"))
        SDL_SetHint(SDL_HINT_VIDEODRIVER, "x11,wayland");
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS | SDL_INIT_GAMECONTROLLER) != 0)
        return false;
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_FLAGS, 0);
#if defined(__ANDROID__)
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 2);
#else
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
#endif
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 0);
    SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 8);       /* RmlUi clips with it */
    /* Not made fullscreen here: a window made hidden and fullscreen stayed black
     * on the Steam Deck. apply_settings makes it fullscreen once it is shown. */
    const float aspect = o->shot ? (float)GAME_W / GAME_H : window_aspect();
    const int scale = o->shot ? 2 : fitting_scale(scale_setting(), aspect);
    s_win = SDL_CreateWindow("Phantasy Star Online", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                             base_width(aspect) * scale, GAME_H * scale, flags);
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
    GLSL_VERSION
    "uniform vec4 u_rect;\n"                        /* x0 y0 x1 y1, clip space */
    "out vec2 v_uv;\n"
    "void main() {\n"
    "    vec2 c = vec2(float(gl_VertexID & 1), float(gl_VertexID >> 1));\n"
    "    v_uv = vec2(c.x, 1.0 - c.y);\n"            /* the frame's first row is its top */
    "    gl_Position = vec4(mix(u_rect.xy, u_rect.zw, c), 0.0, 1.0);\n"
    "}\n";

static const char s_fs_src[] =
    GLSL_VERSION
    "uniform sampler2D u_tex;\n"
    "in vec2 v_uv;\n"
    "out vec4 o_colour;\n"
    "void main() { o_colour = vec4(texture(u_tex, v_uv)." FRAME_RGB ", 1.0); }\n";  /* the frame's alpha is anything */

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

/* A frame of w x h 0xAARRGGBB pixels (copy_frame's). */
static void upload_picture(const uint32_t *px, uint32_t w, uint32_t h)
{
    glBindTexture(GL_TEXTURE_2D, s_tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    if (w != s_tex_w || h != s_tex_h) {
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, (GLsizei)w, (GLsizei)h, 0, FRAME_FORMAT, GL_UNSIGNED_BYTE, px);
        s_tex_w = w;
        s_tex_h = h;
    } else {
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, (GLsizei)w, (GLsizei)h, FRAME_FORMAT, GL_UNSIGNED_BYTE, px);
    }
    glBindTexture(GL_TEXTURE_2D, 0);
}

/* At the display aspect, as large as fits, in the middle. */
static void draw_picture(int w, int h)
{
    const float aspect = s_active_aspect;
    const float sx = (float)w / h > aspect ? aspect * h / w : 1.0f;
    const float sy = (float)w / h > aspect ? 1.0f : w / (aspect * h);
    const GLint filter = (*setting_value(SET_FILTER) | 32) == 'p' ? GL_NEAREST : GL_LINEAR;

    if (!s_tex_w)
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
    glReadPixels(0, 0, w, h, FRAME_FORMAT, GL_UNSIGNED_BYTE, &px[0]);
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

/* The display aspect and the size to draw at, for the game (guest_frame.c):
 * the widescreen code follows the one, the renderer the other. As
 * window_win32.cpp's apply_resolution. */
static void apply_resolution(int cw, int ch)
{
    static const bool env_size = getenv("RECOMP_GPUBE_SIZE") != nullptr;
    static std::string last_scale, last_aspect;
    static uint32_t sent_w, sent_h;
    static float sent_aspect;

    if (!s_game)
        return;
    const char *scale_val = setting_value(SET_INTERNAL_SCALE);
    const char *aspect_val = setting_value(SET_ASPECT_RATIO);
    const bool scale_changed = !last_scale.empty() && last_scale != scale_val;
    const bool aspect_changed = !last_aspect.empty() && last_aspect != aspect_val;
    const bool match_window_scale = strcasecmp(scale_val, "window") == 0;

    const float aspect = desired_aspect(cw, ch);
    s_active_aspect = aspect;
    if (s_game->set_aspect && std::fabs(aspect - sent_aspect) > 0.0005f) {
        sent_aspect = aspect;
        s_game->set_aspect(aspect);
    }
    last_aspect = aspect_val;
    if (!s_game->set_resolution || (env_size && !scale_changed && !aspect_changed && sent_w == 0)) {
        last_scale = scale_val;
        return;
    }
    uint32_t w = GAME_W, h = GAME_H;
    if (match_window_scale) {
        if (cw <= 0 || ch <= 0)
            return;
        const float win_a = (float)cw / (float)ch;
        const float fit_h = win_a > aspect ? (float)ch : (float)cw / aspect;
        float s = fit_h / (float)GAME_H;
        if (s < 1.0f) s = 1.0f;
        if (s > 6.0f) s = 6.0f;
        h = (uint32_t)std::lround((float)GAME_H * s);
        w = (uint32_t)std::lround((float)h * aspect);
    } else {
        int n = atoi(scale_val);
        if (n < 1 || n > 8)
            n = 1;
        h = GAME_H * (uint32_t)n;
        w = (uint32_t)std::lround((float)h * aspect);
    }
    last_scale = scale_val;
    if (w != sent_w || h != sent_h) {
        sent_w = w;
        sent_h = h;
        s_game->set_resolution(w, h);
    }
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
    if (s_win) {
        int w = 0, h = 0;
        SDL_GetWindowSize(s_win, &w, &h);
        apply_resolution(w, h);
    }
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
    if (s_game->game_started)
        s_game->game_started();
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

#if defined(__ANDROID__)
/* The app's own events. In the background SDL stops the sound and this thread
 * (inside SDL_PollEvent), and the game is held. False: the screens can't be
 * brought back. */
static bool app_event(SDL_Event &ev)
{
    switch (ev.type) {
    case SDL_APP_DIDENTERBACKGROUND:
    case SDL_APP_DIDENTERFOREGROUND:
        if (s_game->hold)
            s_game->hold(ev.type == SDL_APP_DIDENTERBACKGROUND);
        s_vsync = -1;               /* the window's surface is a new one */
        break;
    case SDL_RENDER_DEVICE_RESET:   /* and so is the context: everything in it is gone */
        fprintf(stderr, "[WINDOW] the OpenGL context was lost\n");
        s_gl = SDL_GL_GetCurrentContext();
        frontend_shutdown();
        s_tex_w = s_tex_h = 0;
        if (!RmlGL3::Initialize() || !open_picture() || !frontend_init(s_win, s_game->read_pad))
            return false;
        if (s_playing)
            frontend_in_game();
        break;
    case SDL_KEYDOWN:               /* Back is Esc, and leaves the app from the launch screen */
    case SDL_KEYUP:
        if (ev.key.keysym.sym != SDLK_AC_BACK)
            break;
        ev.key.keysym.sym = SDLK_ESCAPE;
        ev.key.keysym.scancode = SDL_SCANCODE_ESCAPE;
        if (ev.type == SDL_KEYDOWN && !s_started && frontend_at_launch())
            ask_close();
        break;
    default:
        break;
    }
    return true;
}
#endif

int window_main(const WindowGame *game, const WindowOptions *o)
{
    std::vector<uint32_t> pixels(GAME_W * GAME_H);
    uint32_t *ipixels = nullptr, icap = 0;  /* in-between frames (interp_pixels) */
    uint32_t last_w = 0, last_h = 0;        /* pixels' frame */
    bool shown_interp = false;              /* the picture is an in-between frame */
    uint32_t shown = 0;                     /* swaps since the title was set */
    int sent_interp = -1;
    uint64_t next_present = 0;              /* SDL_GetPerformanceCounter ticks */
    uint32_t titled = 0;
    int frames = 0, rc = 0;
    bool blocked = false;

    s_game = game;
    if (!open_window(o))
        return fail((std::string("Could not open a window with " GL_NAME ": ") + SDL_GetError()).c_str());
    Rml::String gl_message;
    if (!RmlGL3::Initialize(&gl_message) || !open_picture())
        return fail("Could not start " GL_NAME ". The game needs a graphics driver that supports it.");
    fprintf(stderr, "[WINDOW] %s %s\n", gl_message.c_str(), (const char *)glGetString(GL_RENDERER));
    frontend_rooms(game ? game->rooms : nullptr);
    if (!frontend_init(s_win, game ? game->read_pad : nullptr))
        return fail("Could not load the screens from the \"ui\" folder beside the program.");
    s_ready = true;

    s_wake_event = SDL_RegisterEvents(1);
    if (s_wake_event == (Uint32)-1)
        return fail("Could not register an SDL event.");
    /* This thread pumps SDL's events, which also updates the pads; the
     * game's threads then only read them. */
    xbox_InputSetMainPump(1);
    xbox_InputSdlInit();

    if (!o->shot) {
        SDL_ShowWindow(s_win);
        apply_settings();
    }
    const bool asking = game && !o->shot && frontend_sync(o->skip_launch != 0);
    if (o->skip_launch && !asking && !start_game())
        return fail("Could not start the game.");
    struct sigaction term = {};
    term.sa_handler = on_term;
    term.sa_flags = SA_RESETHAND | SA_RESTART;
    sigaction(SIGTERM, &term, nullptr);

    while (s_running) {
        SDL_Event ev;

        while (SDL_PollEvent(&ev)) {
#if defined(__ANDROID__)
            if (!app_event(ev))
                return fail("Could not start " GL_NAME " again.");
#endif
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
        if (s_term) {
            s_term = 0;
            ask_close();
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

        if (!o->shot) {
            int cw = 0, ch = 0;
            SDL_GetWindowSize(s_win, &cw, &ch);
            apply_resolution(cw, ch);
        }
        const int target_fps = desired_interp_fps();
        const bool interp_on = target_fps != 30 && !o->shot;
        const int hz = monitor_refresh_hz();
        const int interp_fps = !interp_on ? 0 : !target_fps || (setting_on(SET_VSYNC) && hz < target_fps) ? hz : target_fps;
        if (s_started && s_game->set_interp && interp_fps != sent_interp) {
            sent_interp = interp_fps;
            s_game->set_interp(interp_fps);
        }
        uint32_t fw = 0, fh = 0, iw = 0, ih = 0;
        int copied = 0;
        if (s_started && s_game->copy_frame) {
            copied = s_game->copy_frame(pixels.data(), (uint32_t)pixels.size(), &fw, &fh);
            if (copied < 0 && fw && fh) {           /* a larger frame than the buffer */
                pixels.resize((size_t)fw * fh);
                copied = s_game->copy_frame(pixels.data(), (uint32_t)pixels.size(), &fw, &fh);
            }
            if (copied == 1) {
                last_w = fw;
                last_h = fh;
            }
        }
        const int got = interp_on && copied > 0 && s_game->interp_pixels
                            ? s_game->interp_pixels(&ipixels, &icap, &iw, &ih) : 0;
        if (got) {
            if (got == 1)
                upload_picture(ipixels, iw, ih);
            shown_interp = true;
        } else if (copied == 1 || (copied == 2 && shown_interp)) {
            /* The newest frame, also when it is the one an in-between frame
             * was showing until now. */
            upload_picture(pixels.data(), last_w, last_h);
            shown_interp = false;
        }
        if (copied > 0) {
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
        if (s_playing && s_game->pause)
            frontend_paused(s_game->pause(frontend_visible() && setting_on(SET_MENU_PAUSE)) != 0);
        if (s_playing && s_game->in_session)
            frontend_in_session(s_game->in_session() != 0);
        if (s_started && !s_close_asked && SDL_GetTicks() - titled >= 1000) {
            wchar_t title[128] = {};
            s_game->title(title, 128);
            std::string text = utf8(title);
            if (interp_on) {            /* what the window shows, in-between frames and all */
                const uint32_t now = SDL_GetTicks();
                char shown_text[48];
                snprintf(shown_text, sizeof shown_text, " | shown: %.0f",
                         titled ? shown * 1000.0 / (double)(now - titled) : 0.0);
                text += shown_text;
            }
            shown = 0;
            SDL_SetWindowTitle(s_win, text.c_str());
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
        shown++;
        const bool vsync = setting_on(SET_VSYNC) != 0;
        if (!interp_on) {
            next_present = 0;
            if (o->shot || !vsync)
                SDL_Delay(16);
        } else {
            /* At the chosen rate: below the monitor's, or without vsync. */
            int cap = target_fps ? target_fps : (vsync ? 0 : monitor_refresh_hz());
            if (cap > 0 && (!vsync || cap < monitor_refresh_hz())) {
                const uint64_t freq = SDL_GetPerformanceFrequency(), step = freq / (uint64_t)cap;
                uint64_t now = SDL_GetPerformanceCounter();
                if (!next_present || now > next_present + step * 2)
                    next_present = now + step;
                else
                    next_present += step;
                while ((now = SDL_GetPerformanceCounter()) < next_present) {
                    const uint64_t left_ms = (next_present - now) * 1000 / freq;
                    if (left_ms >= 2)
                        SDL_Delay((Uint32)(left_ms - 1));
                }
            }
        }
    }
    free(ipixels);
    sync_end(s_started && !__atomic_load_n(&s_done, __ATOMIC_ACQUIRE) ? s_game->saving : nullptr);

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
