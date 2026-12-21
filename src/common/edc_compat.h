#ifndef EDC_COMPAT_H
#define EDC_COMPAT_H

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/types.h>

#ifdef _WIN32

/* clang-format off */
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <io.h>
#include <process.h>
#include <direct.h>
/* clang-format on */

typedef SSIZE_T ssize_t;

#ifndef SSIZE_MAX
#define SSIZE_MAX (((ssize_t)((((size_t)-1) >> 1))))
#endif

#ifndef PATH_MAX
#define PATH_MAX MAX_PATH
#endif

#define strcasecmp(s1, s2) _stricmp(s1, s2)
#define strncasecmp(s1, s2, n) _strnicmp(s1, s2, n)
#ifndef strdup
#define strdup(s) _strdup(s)
#endif
#ifndef strndup
static inline char *win32_strndup(const char *s, size_t n)
{
    size_t len = strnlen(s, n);
    char *d = (char *)malloc(len + 1);
    if (d == NULL)
        return NULL;
    memcpy(d, s, len);
    d[len] = '\0';
    return d;
}
#define strndup(s, n) win32_strndup(s, n)
#endif
#define mkdir(path, mode) _mkdir(path)

#define getpid() GetCurrentProcessId()

#ifdef __GNUC__
#include <unistd.h>
#else
#define usleep(usec) Sleep((DWORD)((usec) / 1000))
#endif

#ifdef _WIN32
#include <stdio.h>
static inline ssize_t win32_getline(char **lineptr, size_t *n, FILE *stream)
{
    if (*lineptr == NULL || *n == 0)
    {
        *n = 128;
        *lineptr = (char *)malloc(*n);
        if (*lineptr == NULL)
            return -1;
    }
    size_t pos = 0;
    for (;;)
    {
        int c = fgetc(stream);
        if (c == EOF)
        {
            if (pos == 0)
                return -1;
            break;
        }
        if (pos + 1 >= *n)
        {
            *n *= 2;
            char *tmp = (char *)realloc(*lineptr, *n);
            if (tmp == NULL)
                return -1;
            *lineptr = tmp;
        }
        (*lineptr)[pos++] = (char)c;
        if (c == '\n')
            break;
    }
    (*lineptr)[pos] = '\0';
    return (ssize_t)pos;
}
#define getline(lineptr, n, stream) win32_getline(lineptr, n, stream)
#endif

static inline char *win32_realpath(const char *path, char *resolved)
{
    int need_free = 0;
    if (!resolved)
    {
        resolved = (char *)malloc(PATH_MAX);
        if (!resolved)
            return NULL;
        need_free = 1;
    }
    if (!_fullpath(resolved, path, PATH_MAX))
    {
        if (need_free)
            free(resolved);
        return NULL;
    }
    if (_access(path, 0) != 0)
    {
        if (need_free)
            free(resolved);
        errno = ENOENT;
        return NULL;
    }
    return resolved;
}
#define realpath(p, r) win32_realpath(p, r)

#define unsetenv(name) _putenv_s((name), "")
static inline int win32_setenv(const char *name, const char *value, int overwrite)
{
    if (!overwrite && getenv(name) != NULL)
        return 0;
    SetEnvironmentVariable(name, value);
    return _putenv_s(name, value) == 0 ? 0 : -1;
}
#define setenv(name, value, overwrite) win32_setenv(name, value, overwrite)

#ifndef O_BINARY
#ifdef _WIN32
#define O_BINARY _O_BINARY
#else
#define O_BINARY 0
#endif
#endif

#ifdef _WIN32
#include <wchar.h>
static inline wchar_t *edc_utf8_to_wide(const char *utf8)
{
    if (!utf8)
        return NULL;
    int len = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, NULL, 0);
    if (len <= 0)
        return NULL;
    wchar_t *wide = (wchar_t *)malloc((size_t)len * sizeof(wchar_t));
    if (!wide)
        return NULL;
    if (MultiByteToWideChar(CP_UTF8, 0, utf8, -1, wide, len) <= 0)
    {
        free(wide);
        return NULL;
    }
    return wide;
}

static inline char *edc_wide_to_utf8_alloc(const wchar_t *wide)
{
    if (!wide)
        return NULL;
    int len = WideCharToMultiByte(CP_UTF8, 0, wide, -1, NULL, 0, NULL, NULL);
    if (len <= 0)
        return NULL;
    char *utf8 = (char *)malloc((size_t)len);
    if (!utf8)
        return NULL;
    if (WideCharToMultiByte(CP_UTF8, 0, wide, -1, utf8, len, NULL, NULL) <= 0)
    {
        free(utf8);
        return NULL;
    }
    return utf8;
}
#endif /* _WIN32 */

#if !defined(EDC_MODE_T_DEFINED)
#define EDC_MODE_T_DEFINED
typedef unsigned short mode_t;
#endif

#ifndef S_IRUSR
#define S_IRUSR _S_IREAD
#endif
#ifndef S_IWUSR
#define S_IWUSR _S_IWRITE
#endif
#ifndef S_IXUSR
#define S_IXUSR _S_IEXEC
#endif

#ifndef S_ISDIR
#define S_ISDIR(m) (((m) & _S_IFMT) == _S_IFDIR)
#endif
#ifndef S_ISREG
#define S_ISREG(m) (((m) & _S_IFMT) == _S_IFREG)
#endif

#ifndef S_IFLNK
#define S_IFLNK 0xA000
#endif
#ifndef S_ISLNK
#define S_ISLNK(m) (((m) & _S_IFMT) == S_IFLNK)
#endif
static inline int win32_lstat(const char *path, struct stat *buf)
{
    wchar_t *wide;
    DWORD attrs;

    wide = edc_utf8_to_wide(path);
    if (wide == NULL)
        return -1;
    attrs = GetFileAttributesW(wide);
    free(wide);

    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
    {
        if (stat(path, buf) != 0)
            memset(buf, 0, sizeof(*buf));
        buf->st_mode = (buf->st_mode & ~_S_IFMT) | S_IFLNK;
        return 0;
    }

    if (stat(path, buf) == 0)
        return 0;
    memset(buf, 0, sizeof(*buf));
    return -1;
}
#ifndef lstat
#define lstat(path, buf) win32_lstat(path, buf)
#endif

#ifndef F_OK
#define F_OK 0
#endif
#ifndef R_OK
#define R_OK 4
#endif
#ifndef W_OK
#define W_OK 2
#endif
#ifndef X_OK
#define X_OK 1
#endif

#define isatty(fd) _isatty(fd)

#ifndef STDIN_FILENO
#define STDIN_FILENO 0
#endif
#ifndef STDOUT_FILENO
#define STDOUT_FILENO 1
#endif
#ifndef STDERR_FILENO
#define STDERR_FILENO 2
#endif

#ifndef DT_UNKNOWN
#define DT_UNKNOWN 0
#endif
#ifndef DT_DIR
#define DT_DIR 4
#endif
#ifndef DT_REG
#define DT_REG 8
#endif
#ifndef DT_LNK
#define DT_LNK 10
#endif

#define PATH_SEP '\\'

#else

#include <unistd.h>

#define PATH_SEP '/'

#endif /* _WIN32 */

static inline struct tm *edc_localtime_r(const time_t *t, struct tm *out)
{
#ifdef _WIN32
    return localtime_s(out, t) == 0 ? out : NULL;
#else
    return localtime_r(t, out);
#endif
}

static inline struct tm *edc_gmtime_r(const time_t *t, struct tm *out)
{
#ifdef _WIN32
    return gmtime_s(out, t) == 0 ? out : NULL;
#else
    return gmtime_r(t, out);
#endif
}

#ifndef true
#define true true
#endif
#ifndef false
#define false false
#endif

#ifndef G_BEGIN_DECLS
typedef char gchar;
typedef int gint;
typedef bool gboolean;
typedef int64_t gint64;
typedef int32_t gint32;
typedef unsigned int guint;
typedef unsigned char guchar;
typedef unsigned long gulong;
typedef void *gpointer;
typedef const void *gconstpointer;
typedef size_t gsize;
typedef ssize_t gssize;

#define g_new(type, n) ((type *)malloc((n) * sizeof(type)))
#define g_new0(type, n) ((type *)calloc((n), sizeof(type)))
#define g_malloc0(n) calloc(1, (n))
#define g_free free
#endif

#ifndef G_N_ELEMENTS
#define G_N_ELEMENTS(arr) (sizeof(arr) / sizeof((arr)[0]))
#endif

#ifndef MIN
#define MIN(a, b) (((a) < (b)) ? (a) : (b))
#endif
#ifndef MAX
#define MAX(a, b) (((a) > (b)) ? (a) : (b))
#endif

#ifndef G_MAXINT64
#define G_MAXINT64 INT64_MAX
#endif
#ifndef G_MININT64
#define G_MININT64 INT64_MIN
#endif

#define EDC_NEW(type, n) ((type *)malloc((n) * sizeof(type)))
#define EDC_NEW0(type, n) ((type *)calloc((n), sizeof(type)))
#define EDC_MALLOC0(n) calloc(1, (n))

#ifdef _WIN32
#define timegm _mkgmtime
#endif

#endif /* EDC_COMPAT_H */
