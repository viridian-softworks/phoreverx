#if defined(_MSC_VER)
#define _CRT_SECURE_NO_WARNINGS
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#include "ini.h"

#define HEADER "; PSO settings, read when the game starts. Delete this file to get the defaults back.\r\n"

/* path is UTF-8: a save folder can be anywhere. */
static FILE *open_file(const char *path, const char *mode)
{
#if defined(_WIN32)
    wchar_t wide[MAX_PATH], wmode[8];
    if (!MultiByteToWideChar(CP_UTF8, 0, path, -1, wide, MAX_PATH)
        || !MultiByteToWideChar(CP_UTF8, 0, mode, -1, wmode, 8))
        return NULL;
    return _wfopen(wide, wmode);
#else
    return fopen(path, mode);
#endif
}

int ini_same(const char *a, const char *b)
{
    while (*a && tolower((unsigned char)*a) == tolower((unsigned char)*b))
        a++, b++;
    return !*a && !*b;
}

static char *trim(char *s)
{
    char *end = s + strlen(s);
    while (end > s && isspace((unsigned char)end[-1]))
        *--end = 0;
    while (isspace((unsigned char)*s))
        s++;
    return s;
}

/* The whole file, or NULL. */
static char *read_file(const char *path)
{
    FILE *f = open_file(path, "rb");
    char *text = NULL;
    long size;

    if (!f)
        return NULL;
    if (!fseek(f, 0, SEEK_END) && (size = ftell(f)) >= 0 && (text = malloc((size_t)size + 1)) != NULL) {
        rewind(f);
        text[fread(text, 1, (size_t)size, f)] = 0;
    }
    fclose(f);
    return text;
}

/* One line. key is also a section's name. */
enum { LINE_NOTHING, LINE_SECTION, LINE_ENTRY, LINE_BAD };
typedef struct Line {
    char text[256];
    char *key, *value;
    const char *end;            /* of the line in the file, before its newline */
    const char *next;           /* after it and any empty lines */
} Line;

static int parse(const char *p, Line *l)
{
    char *s, *eq;

    l->end = p + strcspn(p, "\r\n");
    l->next = l->end + strspn(l->end, "\r\n");
    snprintf(l->text, sizeof l->text, "%.*s", (int)(l->end - p), p);
    s = l->text;
    if (!strncmp(s, "\xEF\xBB\xBF", 3))         /* Notepad's UTF-8 mark */
        s += 3;
    l->key = s = trim(s);
    if (!*s || *s == ';' || *s == '#')
        return LINE_NOTHING;
    if (*s == '[') {
        l->key = s + 1;
        l->key[strcspn(l->key, "]")] = 0;
        return LINE_SECTION;
    }
    eq = strchr(s, '=');
    if (!eq)
        return LINE_BAD;
    *eq = 0;
    l->key = trim(s);
    l->value = trim(eq + 1);
    return LINE_ENTRY;
}

int ini_read(void (*entry)(const char *section, const char *key, const char *value))
{
    return ini_read_file(INI_FILE, entry);
}

int ini_write(const char *section, const char *key, const char *value, const char *comment)
{
    return ini_write_file(INI_FILE, HEADER, section, key, value, comment);
}

int ini_read_file(const char *path, void (*entry)(const char *section, const char *key, const char *value))
{
    char section[64] = "", *text = read_file(path);
    const char *p;
    Line l;

    if (!text)
        return 0;
    for (p = text; *p; p = l.next) {
        switch (parse(p, &l)) {
        case LINE_SECTION: snprintf(section, sizeof section, "%s", l.key); break;
        case LINE_ENTRY:   entry(section, l.key, l.value); break;
        case LINE_BAD:     fprintf(stderr, "[SETTINGS] %s: not understood: %s\n", path, l.key); break;
        default: break;
        }
    }
    free(text);
    return 1;
}

int ini_write_file(const char *path, const char *header,
                   const char *section, const char *key, const char *value, const char *comment)
{
    char *text = read_file(path);
    const char *old = text ? text : header;
    /* Between from and to goes the new text. */
    const char *from = NULL, *to = NULL, *p;
    const char *nl = strstr(old, "\r\n") || !strchr(old, '\n') ? "\r\n" : "\n";
    int inside = 0, replace = 0, ok;
    FILE *f;
    Line l;

    for (p = old; *p && !replace; p = l.next) {
        int kind = parse(p, &l);
        if (kind == LINE_SECTION)
            inside = ini_same(l.key, section);
        if (!inside)
            continue;
        from = to = l.end;
        if (kind == LINE_ENTRY && ini_same(l.key, key)) {
            from = p;
            replace = 1;
        }
    }
    if (!value && !replace) {
        free(text);
        return 1;
    }
    f = open_file(path, "wb");
    if (!f) {
        fprintf(stderr, "[SETTINGS] cannot write %s\n", path);
        free(text);
        return 0;
    }
    if (!value) {
        /* All but the line and its newline. */
        to += *to == '\r';
        to += *to == '\n';
        fwrite(old, 1, (size_t)(from - old), f);
        fputs(to, f);
    } else {
        if (from) {
            fwrite(old, 1, (size_t)(from - old), f);
        } else {
            size_t n = strlen(old);
            to = old + n;
            fwrite(old, 1, n, f);
            fprintf(f, "%s%s[%s]", n && old[n - 1] != '\n' ? nl : "", nl, section);
        }
        if (!replace) {
            while (comment && *comment) {
                int n = (int)strcspn(comment, "\n");
                fprintf(f, "%s; %.*s", nl, n, comment);
                comment += n + (comment[n] != 0);
            }
            fputs(nl, f);
        }
        fprintf(f, "%s = %s", key, value);
        fputs(*to ? to : nl, f);
    }
    ok = !ferror(f);
    ok = !fclose(f) && ok;
    free(text);
    return ok;
}
