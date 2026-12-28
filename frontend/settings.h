/* The player's settings: pso.ini, and the RECOMP_* switches the runtime reads.
 * Plain C, so any host can use it. */
#ifndef PSO_SETTINGS_H
#define PSO_SETTINGS_H

#ifdef __cplusplus
extern "C" {
#endif

enum {
    SET_PRESET,     /* not kept: which preset the settings below match, or "Custom" */
    SET_MENU_PAUSE,
    SET_LANGUAGE,
    SET_FULLSCREEN, SET_WINDOW_SCALE, SET_ASPECT_RATIO, SET_HUD_EDGES, SET_VSYNC, SET_FILTER,
    SET_SHOW_FPS, SET_INTERNAL_SCALE, SET_FRAME_RATE, SET_ANISOTROPY, SET_HUD_FONT, SET_DRAW_DISTANCE,
    SET_KEYBOARD, SET_RUMBLE, SET_ANALOG_MOVE, SET_ANALOG_CAMERA, SET_MOUSE_CAMERA,
    SETTING_COUNT
};

typedef struct SettingChoice {
    const char *value, *name;   /* in pso.ini, on the screen */
} SettingChoice;

typedef struct Setting {
    const char *section, *key, *env, *def;
    const char *label, *help;   /* on the screen; help is in pso.ini too */
    int restart;                /* the runtime reads it only as the game starts */
    const SettingChoice *choices;   /* ends with a NULL value */
} Setting;

extern const Setting g_settings[SETTING_COUNT];

/* Read pso.ini, controls included, or write it with the defaults if it is missing. A switch
 * already in the environment wins over the file. */
void settings_load(void);

/* Put the values in the environment, for the runtime. Before the game starts:
 * its threads read the environment at any time. */
void settings_export(void);

const char *setting_value(int setting);

/* Change one and save it in pso.ini, leaving the rest of the file as it is.
 * 0 if it could not be saved; the new value holds until the program ends. */
int setting_change(int setting, const char *value);

#ifdef __cplusplus
}
#endif
#endif
