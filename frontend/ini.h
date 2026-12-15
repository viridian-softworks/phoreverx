/* pso.ini, in the working directory, as private/disc is. */
#ifndef PSO_INI_H
#define PSO_INI_H

#ifdef __cplusplus
extern "C" {
#endif

#define INI_FILE "pso.ini"

int ini_same(const char *a, const char *b);     /* ignoring case */

/* Give entry() every "key = value" and the section it is in. 0: no file. */
int ini_read(void (*entry)(const char *section, const char *key, const char *value));

/* Set one value, leaving the rest of the file as it is. A new entry goes at the
 * end of its section, under the comment (NULL for none). A NULL value deletes
 * the entry. 0 if it can't be written. */
int ini_write(const char *section, const char *key, const char *value, const char *comment);

/* The same for another file, by its UTF-8 path. A new file starts with the
 * header ("; ...\r\n" lines). */
int ini_read_file(const char *path, void (*entry)(const char *section, const char *key, const char *value));
int ini_write_file(const char *path, const char *header,
                   const char *section, const char *key, const char *value, const char *comment);

#ifdef __cplusplus
}
#endif
#endif
