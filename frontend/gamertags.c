#if defined(_MSC_VER)
#define _CRT_SECURE_NO_WARNINGS
#endif
#define _CRT_RAND_S             /* rand_s, from the system's random numbers */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#define SEP "\\"
#else                                   /* Linux: no launch screens, so no folder copy */
#include <sys/random.h>
#include <sys/stat.h>
#include <errno.h>
#define MAX_PATH 1365                   /* PATH_LEN 4095 */
#define SEP "/"
#define _putenv_s(name, value) setenv(name, value, 1)
#endif

#include "gamertags.h"
#include "ini.h"

#define SECTION   "Gamertags"
#define TAGS_FILE "gamertags.ini"
#define TAGS_HEADER                                                                         \
    "; Your gamertags. The number is the account its GAME DATA belongs to: keep it with the name.\r\n" \
    "; To take your GAME DATA to another PC, copy this file and the UDATA folder beside it.\r\n"
#define SAVE_ENV  "RECOMP_SAVE_DIR"     /* where the SDK puts UDATA and TDATA */
#define XUID_USER 0x0009000000000000ull /* Xbox Live's user type, in the top 16 bits */
#define XUID_LOW  0x0000FFFFFFFFFFFFull
#define PATH_LEN  (MAX_PATH * 3)        /* UTF-8 */

static Gamertag s_tags[GAMERTAG_MAX];
static int s_count;
static char s_folder[PATH_LEN];         /* pso.ini's, or empty for the SDK's own */
static int s_given = -1;                /* both were in the environment at the start */

/* Once, before this program puts them there itself. */
static void check_env(void)
{
    if (s_given < 0)
        s_given = (getenv(GAMERTAG_ENV) ? 1 : 0) | (getenv(SAVE_ENV) ? 2 : 0);
}

/* What is wrong with it by Xbox Live's rules, or NULL. */
static const char *check(const char *name)
{
    size_t i, n = strlen(name);

    if (!n)
        return "Type a gamertag.";
    if (n > GAMERTAG_LEN)
        return "A gamertag has at most 15 letters and numbers.";
    if (!isalpha((unsigned char)name[0]))
        return "A gamertag starts with a letter.";
    for (i = 0; i < n; i++)
        if (name[i] == ' ' ? name[i + 1] == ' ' || !name[i + 1] : !isalnum((unsigned char)name[i]))
            return "A gamertag has only letters, numbers and single spaces.";
    return NULL;
}

static int valid_xuid(unsigned long long xuid)
{
    return (xuid & ~XUID_LOW) == XUID_USER && (xuid & XUID_LOW);
}

/* The one with this XUID or name, or -1. */
static int find(unsigned long long xuid, const char *name)
{
    int i;
    for (i = 0; i < s_count; i++)
        if (s_tags[i].xuid == xuid || ini_same(s_tags[i].name, name))
            return i;
    return -1;
}

static unsigned long long random_xuid(void)
{
    unsigned int r[2] = { 0, 0 };
#if defined(_WIN32)
    rand_s(&r[0]);
    rand_s(&r[1]);
#else
    if (getrandom(r, sizeof r, 0) != (ssize_t)sizeof r)
        r[0] = r[1] = 0;                /* XUID_LOW 0 is invalid: gamertag_add tries again */
#endif
    return XUID_USER | (((unsigned long long)r[0] << 32 | r[1]) & XUID_LOW);
}

static void tags_entry(const char *section, const char *key, const char *value)
{
    unsigned long long xuid;
    char *end;

    if (!ini_same(section, SECTION))
        return;
    xuid = strtoull(key, &end, 16);
    if (strlen(key) != 16 || *end || !valid_xuid(xuid) || check(value) || find(xuid, value) >= 0)
        fprintf(stderr, "[SETTINGS] %s: not a gamertag, or one already read: %s = %s\n", TAGS_FILE, key, value);
    else if (s_count == GAMERTAG_MAX)
        fprintf(stderr, "[SETTINGS] %s: more than %d gamertags, %s left out\n", TAGS_FILE, GAMERTAG_MAX, value);
    else {
        s_tags[s_count].xuid = xuid;
        snprintf(s_tags[s_count].name, sizeof s_tags[0].name, "%s", value);
        s_count++;
    }
}

#if defined(_WIN32)
static wchar_t *wide(const char *utf8, wchar_t *out, int n)
{
    if (!MultiByteToWideChar(CP_UTF8, 0, utf8, -1, out, n))
        out[0] = 0;
    return out;
}
#endif

static int exists(const char *folder, const char *name)
{
    char path[PATH_LEN];

    snprintf(path, sizeof path, "%s" SEP "%s", folder, name);
#if defined(_WIN32)
    {
        wchar_t w[MAX_PATH];
        return GetFileAttributesW(wide(path, w, MAX_PATH)) != INVALID_FILE_ATTRIBUTES;
    }
#else
    {
        struct stat st;
        return stat(path, &st) == 0;
    }
#endif
}

/* The save folder and its parents, which the SDK makes only once the game
 * starts: before that, on a new PC or Deck, there is none to write to. */
static void make_save_folder(void)
{
#if defined(_WIN32)
    wchar_t w[MAX_PATH];
    SHCreateDirectoryExW(NULL, wide(save_folder(), w, MAX_PATH), NULL);
#else
    char path[PATH_LEN], *p;

    snprintf(path, sizeof path, "%s", save_folder());
    for (p = path + 1; ; p++)
        if (*p == '/' || !*p) {
            char c = *p;
            *p = 0;
            if (mkdir(path, 0755) != 0 && errno != EEXIST)
                fprintf(stderr, "[SETTINGS] cannot make %s\n", path);
            if (!(*p = c))
                break;
        }
#endif
}

static const char *tags_file(void)
{
    static char path[PATH_LEN];
    snprintf(path, sizeof path, "%s" SEP "%s", save_folder(), TAGS_FILE);
    return path;
}

int save_folder_read(const char *section, const char *key, const char *value)
{
    if (!ini_same(section, "Saves") || !ini_same(key, "Folder"))
        return 0;
    snprintf(s_folder, sizeof s_folder, "%s", value);
    return 1;
}

void gamertags_load(void)
{
    check_env();
    s_count = 0;
    ini_read_file(tags_file(), tags_entry);
}

int gamertag_count(void)
{
    return s_count;
}

const Gamertag *gamertag_get(int i)
{
    return &s_tags[i];
}

const char *gamertag_add(const char *typed)
{
    char name[64], key[17];
    const char *wrong;
    unsigned long long xuid;
    int n;

    snprintf(name, sizeof name, "%s", typed + strspn(typed, " "));
    for (n = (int)strlen(name); n > 0 && name[n - 1] == ' '; n--)
        name[n - 1] = 0;
    if ((wrong = check(name)) != NULL)
        return wrong;
    if (s_count == GAMERTAG_MAX)
        return "There can be 4 gamertags at most.";
    if (find(0, name) >= 0)
        return "You already have that gamertag.";
    do
        xuid = random_xuid();
    while (!valid_xuid(xuid) || find(xuid, "") >= 0);
    snprintf(key, sizeof key, "%016llX", xuid);
    make_save_folder();
    if (!ini_write_file(tags_file(), TAGS_HEADER, SECTION, key, name, NULL))
        return "Could not save gamertags.ini in the save folder.";
    s_tags[s_count].xuid = xuid;
    snprintf(s_tags[s_count].name, sizeof s_tags[0].name, "%s", name);
    s_count++;
    return NULL;
}

int gamertag_delete(int i)
{
    char key[17];

    snprintf(key, sizeof key, "%016llX", s_tags[i].xuid);
    if (!ini_write_file(tags_file(), TAGS_HEADER, SECTION, key, NULL, NULL))
        return 0;
    memmove(&s_tags[i], &s_tags[i + 1], (size_t)(s_count - i - 1) * sizeof s_tags[0]);
    s_count--;
    return 1;
}

/* As the SDK works it out (sdk/src/kernel/kernel_path.c). */
const char *save_folder(void)
{
    static char path[PATH_LEN];
    const char *env;

    check_env();
    if ((s_given & 2) && (env = getenv(SAVE_ENV)) != NULL && *env)
        return env;
    if (*s_folder)
        return s_folder;
    if (!*path) {
#if defined(_WIN32)
        wchar_t base[MAX_PATH];
        if (SUCCEEDED(SHGetFolderPathW(NULL, CSIDL_LOCAL_APPDATA, NULL, 0, base)))
            WideCharToMultiByte(CP_UTF8, 0, base, -1, path, sizeof path - 16, NULL, NULL);
        strcat(path, "\\xboxrecomp");
#else
        const char *xdg = getenv("XDG_DATA_HOME"), *home = getenv("HOME");
        if (xdg && *xdg)
            snprintf(path, sizeof path, "%s/xboxrecomp", xdg);
        else
            snprintf(path, sizeof path, "%s/.local/share/xboxrecomp", home && *home ? home : ".");
#endif
    }
    return path;
}

/* The saves of one folder into another: shell copy, so whole folders. */
static int copy_saves(const char *from, const char *to)
{
#if !defined(_WIN32)
    (void)from;
    (void)to;
    return 0;                           /* only the Windows launch screen moves saves */
#else
    static const char *const names[] = { "UDATA", "TDATA", TAGS_FILE };
    wchar_t list[MAX_PATH * 3 + 1], dest[MAX_PATH + 1] = { 0 };
    SHFILEOPSTRUCTW op = { 0 };
    size_t n = 0;
    int i;

    for (i = 0; i < 3; i++)
        if (exists(from, names[i])) {
            char path[PATH_LEN];
            snprintf(path, sizeof path, "%s\\%s", from, names[i]);
            wide(path, list + n, MAX_PATH);
            n += wcslen(list + n) + 1;
        }
    list[n] = 0;                        /* the list ends with an empty name */
    wide(to, dest, MAX_PATH);
    op.wFunc = FO_COPY;
    op.pFrom = list;
    op.pTo = dest;
    op.fFlags = FOF_NOCONFIRMATION | FOF_NOCONFIRMMKDIR | FOF_NOERRORUI | FOF_SILENT;
    return !n || (SHFileOperationW(&op) == 0 && !op.fAnyOperationsAborted);
#endif
}

const char *save_folder_change(const char *path, int *copied)
{
    char old[PATH_LEN];

    snprintf(old, sizeof old, "%s", save_folder());
    *copied = 0;
    if (ini_same(old, path))
        return "Your saves are already there.";
    if (!exists(path, TAGS_FILE) && !exists(path, "UDATA")) {
        if (!copy_saves(old, path))
            return "Could not copy your saves there.";
        *copied = 1;
    }
    if (!ini_write("Saves", "Folder", path, "Where GAME DATA and gamertags are kept. Empty: the usual place, "
                   "%LOCALAPPDATA%\\xboxrecomp"))
        return "Could not save pso.ini.";
    snprintf(s_folder, sizeof s_folder, "%s", path);
    gamertags_load();
    return NULL;
}

void gamertags_export(void)
{
    char text[GAMERTAG_MAX * 40] = "";
    int i, n = 0;

    check_env();
    if (!(s_given & 2))
        _putenv_s(SAVE_ENV, s_folder);  /* empty: the SDK's own */
    if (s_given & 1)
        return;
    for (i = 0; i < s_count; i++)
        n += snprintf(text + n, sizeof text - n, "%s%016llX %s", i ? ";" : "", s_tags[i].xuid, s_tags[i].name);
    _putenv_s(GAMERTAG_ENV, text);
}
