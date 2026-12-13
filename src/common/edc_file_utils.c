#include "edc_file_utils.h"
#include "edc_path_guard.h"
#include "edc_compat.h"
#include "edc_path.h"
#include "edc_utf8.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef O_NOFOLLOW
#define O_NOFOLLOW 0
#endif

static uv_loop_t *g_file_loop = NULL;

void edc_file_utils_init(uv_loop_t *loop)
{
    g_file_loop = loop;
}

sds edc_file_read(const char *path, EdcError **error)
{
    uv_fs_t req;
    int fd = (int)uv_fs_open(g_file_loop, &req, path, O_RDONLY, 0, NULL);
    if (fd < 0)
    {
        edc_error_set(error, EDC_ERR_FAILED, "open '%s' failed: %s", path, uv_strerror(fd));
        uv_fs_req_cleanup(&req);
        return NULL;
    }
    uv_fs_req_cleanup(&req);

    int r = (int)uv_fs_fstat(g_file_loop, &req, fd, NULL);
    if (r < 0)
    {
        edc_error_set(error, EDC_ERR_FAILED, "stat '%s' failed: %s", path, uv_strerror(r));
        uv_fs_req_cleanup(&req);
        uv_fs_t cr;
        uv_fs_close(g_file_loop, &cr, fd, NULL);
        uv_fs_req_cleanup(&cr);
        return NULL;
    }
    size_t file_size = (size_t)req.statbuf.st_size;
    uv_fs_req_cleanup(&req);

    char *buf = malloc(file_size + 1);
    if (!buf)
    {
        edc_error_set(error, EDC_ERR_FAILED, "malloc failed for '%s'", path);
        uv_fs_t cr;
        uv_fs_close(g_file_loop, &cr, fd, NULL);
        uv_fs_req_cleanup(&cr);
        return NULL;
    }

    uv_buf_t iov = uv_buf_init(buf, file_size);
    r = (int)uv_fs_read(g_file_loop, &req, fd, &iov, 1, 0, NULL);
    uv_fs_req_cleanup(&req);

    uv_fs_t cr;
    uv_fs_close(g_file_loop, &cr, fd, NULL);
    uv_fs_req_cleanup(&cr);

    if (r < 0)
    {
        free(buf);
        edc_error_set(error, EDC_ERR_FAILED, "read '%s' failed: %s", path, uv_strerror(r));
        return NULL;
    }

    buf[r] = '\0';
    sds result = sdsnewlen(buf, (size_t)r);
    free(buf);
    return result;
}

/* edc_file_read() with a ceiling, decided BEFORE any memory is allocated.
 *
 * This exists because "read the whole file" is not a safe primitive when the file is chosen by
 * the model or pasted by the user: a 10 GB file is a 10 GB malloc. The stat comes first, so an
 * oversized file costs one syscall instead of an out-of-memory death.
 *
 * |max_bytes| = 0 means "no ceiling" (the caller has its own reason to trust the size).
 * |out_size| receives the real size whenever it could be determined -- including when the call
 * is refused, so the message can say HOW big the file is and what to do about it. */
sds edc_file_read_capped(const char *path, size_t max_bytes, size_t *out_size, EdcError **error)
{
    if (out_size)
        *out_size = 0;

    uv_fs_t req;
    int r = (int)uv_fs_stat(g_file_loop, &req, path, NULL);
    if (r < 0)
    {
        edc_error_set(error, EDC_ERR_FAILED, "stat '%s' failed: %s", path, uv_strerror(r));
        uv_fs_req_cleanup(&req);
        return NULL;
    }
    const size_t size = (size_t)req.statbuf.st_size;
    const bool is_dir = (req.statbuf.st_mode & S_IFDIR) != 0;
    uv_fs_req_cleanup(&req);

    if (out_size)
        *out_size = size;
    if (is_dir)
    {
        edc_error_set(error, EDC_ERR_INVAL, "'%s' is a directory", path);
        return NULL;
    }
    if (max_bytes > 0 && size > max_bytes)
    {
        edc_error_set(error, EDC_ERR_INVAL, "'%s' is %zu bytes, over the %zu-byte limit", path, size, max_bytes);
        return NULL;
    }
    return edc_file_read(path, error);
}

/* The chunk size for the streaming read. Large enough that a big file costs one syscall per 64 KiB
 * rather than one per line, small enough that the transient buffer is nothing next to the window. */
#define EDC_READ_CHUNK ((size_t)64 * 1024)

sds edc_file_read_line_window(const char *path, int64_t offset, int64_t limit, size_t max_bytes,
                              int64_t *out_taken, int64_t *out_total, bool *out_line_cut, bool want_total,
                              bool *out_at_eof, EdcError **error)
{
    if (out_taken)
        *out_taken = 0;
    if (out_total)
        *out_total = 0;
    if (out_line_cut)
        *out_line_cut = false;
    if (out_at_eof)
        *out_at_eof = false;
    if (offset < 1)
        offset = 1;
    if (limit <= 0)
        limit = INT64_MAX;
    if (max_bytes == 0)
        max_bytes = (size_t)-1;

    /* Reject a directory here, as edc_file_read_capped() does: opening one succeeds on POSIX and
     * the failure would then surface as a read error with a confusing errno. */
    uv_fs_t stat_req;
    if (uv_fs_stat(g_file_loop, &stat_req, path, NULL) < 0)
    {
        edc_error_set(error, EDC_ERR_FAILED, "stat '%s' failed: %s", path, uv_strerror((int)stat_req.result));
        uv_fs_req_cleanup(&stat_req);
        return NULL;
    }
    const bool is_dir = (stat_req.statbuf.st_mode & S_IFDIR) != 0;
    /* Kept to tell "the window happened to end at the file's end" from "there is more": the bytes
     * consumed so far against this size answers it without reading one byte further. */
    const uint64_t file_size = (uint64_t)stat_req.statbuf.st_size;
    uv_fs_req_cleanup(&stat_req);
    if (is_dir)
    {
        edc_error_set(error, EDC_ERR_INVAL, "'%s' is a directory", path);
        return NULL;
    }

    uv_fs_t req;
    const int fd = (int)uv_fs_open(g_file_loop, &req, path, O_RDONLY, 0, NULL);
    uv_fs_req_cleanup(&req);
    if (fd < 0)
    {
        edc_error_set(error, EDC_ERR_FAILED, "open '%s' failed: %s", path, uv_strerror(fd));
        return NULL;
    }

    sds window = sdsempty();   /* the bytes returned */
    sds line = sdsempty();     /* the line being assembled, never longer than max_bytes */
    char *chunk = (char *)malloc(EDC_READ_CHUNK);
    int64_t lineno = 1;        /* the line the next byte belongs to */
    int64_t taken = 0;         /* complete lines in |window| */
    bool line_capped = false;  /* this line already exceeds max_bytes; stop buffering it */
    bool closed = false;       /* the window took what it can */
    bool cut = false;
    bool failed = false;
    bool at_eof = false;       /* the read loop reached the end of the file */
    uint64_t consumed = 0;     /* bytes handed over by the reader so far */

    if (!chunk)
    {
        edc_error_set(error, EDC_ERR_FAILED, "out of memory buffering a read of '%s'", path);
        sdsfree(window);
        sdsfree(line);
        uv_fs_close(g_file_loop, &req, fd, NULL);
        uv_fs_req_cleanup(&req);
        return NULL;
    }

    for (;;)
    {
        /* The window is complete. Without a total to count there is nothing left to read: this is
         * what keeps a page of a huge file O(window) instead of O(file). */
        if (closed && !want_total)
            break;

        uv_buf_t buf = uv_buf_init(chunk, (unsigned int)EDC_READ_CHUNK);
        const ssize_t got = uv_fs_read(g_file_loop, &req, fd, &buf, 1, -1, NULL);
        if (got < 0)
        {
            edc_error_set(error, EDC_ERR_FAILED, "read '%s' failed: %s", path, uv_strerror((int)got));
            uv_fs_req_cleanup(&req);
            failed = true;
            break;
        }
        uv_fs_req_cleanup(&req);
        if (got == 0)
        {
            at_eof = true;
            break;
        }
        consumed += (uint64_t)got;

        for (ssize_t i = 0; i < got; i++)
        {
            const char b = chunk[i];

            if (!closed && lineno >= offset)
            {
                if (sdslen(line) < max_bytes)
                    line = sdscatlen(line, &b, 1);
                else
                    line_capped = true; /* keep scanning, but stop growing */
            }

            if (b != '\n')
                continue;

            /* A line ended: decide what it does to the window, then start the next one. */
            const size_t line_len = sdslen(line);
            if (!closed && lineno >= offset)
            {
                if (taken == 0)
                {
                    /* The first line is always taken; if it alone is over the budget it is cut
                     * here and the window is closed on it. */
                    window = sdscatsds(window, line);
                    taken = 1;
                    if (line_capped)
                    {
                        cut = true;
                        closed = true;
                    }
                }
                else if (line_capped || sdslen(window) + line_len > max_bytes)
                {
                    closed = true; /* the budget ends the window at the PREVIOUS boundary */
                }
                else
                {
                    window = sdscatsds(window, line);
                    taken++;
                }
                if (!closed && taken >= limit)
                    closed = true;
            }
            sdsclear(line);
            line_capped = false;
            lineno++;
        }
    }

    /* The last line has no newline: it is a line all the same, and needs the same decision. */
    if (!failed && !closed && sdslen(line) > 0 && lineno >= offset)
    {
        const size_t line_len = sdslen(line);
        if (taken == 0)
        {
            window = sdscatsds(window, line);
            taken = 1;
            if (line_capped)
            {
                cut = true;
                closed = true;
            }
        }
        else if (!line_capped && sdslen(window) + line_len <= max_bytes)
        {
            window = sdscatsds(window, line);
            taken++;
        }
        lineno++;
    }

    uv_fs_close(g_file_loop, &req, fd, NULL);
    uv_fs_req_cleanup(&req);
    sdsfree(line);
    free(chunk);

    if (failed)
    {
        sdsfree(window);
        return NULL;
    }

    /* The chunk we closed in was read whole, so "consumed == the file's size" means the window ends
     * at the end of the file: the count is then exact even though the pass stopped early. That keeps
     * "of N" for every file small enough to fit the window, and costs nothing. */
    if (!at_eof && consumed >= file_size)
        at_eof = true;

    if (out_taken)
        *out_taken = taken;
    if (out_total)
        /* -1 = "stopped early, the count is unknown", which is not the same as 0 lines. */
        *out_total = at_eof ? lineno - 1 : -1;
    if (out_line_cut)
        *out_line_cut = cut;
    if (out_at_eof)
        *out_at_eof = at_eof;
    return window;
}

/* ── Streaming search, and an atomic rewrite that uses it ───────────────────
 *
 * edit_file used to read the whole file: old_text can sit anywhere, so a windowed read was not
 * enough, and the only guard was a byte ceiling that refused large files. These functions replace
 * that with two streaming passes -- locate the matches, then rewrite -- so the file's size stops
 * being a limit and its bytes are never held at once. */

#define EDC_SCAN_CHUNK ((size_t)64 * 1024)

/* Open for a streaming reader, refusing a directory with a message that says so rather than a
 * confusing errno (the same treatment edc_file_read_line_window gives it). */
static int scan_open(const char *path, EdcError **error)
{
    uv_fs_t stat_req;
    if (uv_fs_stat(g_file_loop, &stat_req, path, NULL) < 0)
    {
        edc_error_set(error, EDC_ERR_FAILED, "stat '%s' failed: %s", path, uv_strerror((int)stat_req.result));
        uv_fs_req_cleanup(&stat_req);
        return -1;
    }
    const bool is_dir = (stat_req.statbuf.st_mode & S_IFDIR) != 0;
    uv_fs_req_cleanup(&stat_req);
    if (is_dir)
    {
        edc_error_set(error, EDC_ERR_INVAL, "'%s' is a directory", path);
        return -1;
    }

    uv_fs_t req;
    const int fd = (int)uv_fs_open(g_file_loop, &req, path, O_RDONLY, 0, NULL);
    uv_fs_req_cleanup(&req);
    if (fd < 0)
        edc_error_set(error, EDC_ERR_FAILED, "open '%s' failed: %s", path, uv_strerror(fd));
    return fd;
}

static void scan_close(int fd)
{
    uv_fs_t req;
    uv_fs_close(g_file_loop, &req, fd, NULL);
    uv_fs_req_cleanup(&req);
}

/* The last path component. Only used to name a temporary file beside the original, so a path with
 * no separator (a relative name in the cwd) answers the whole string. */
static sds path_leaf(const char *path)
{
    if (!path)
        return sdsempty();
#ifdef _WIN32
    const char *slash = strrchr(path, '/');
    const char *bslash = strrchr(path, '\\');
    const char *last = slash > bslash ? slash : bslash;
#else
    const char *last = strrchr(path, '/');
#endif
    return sdsnew(last ? last + 1 : path);
}

/* Write all of |data|, tolerating a short write. */
static bool write_all(int fd, const char *data, size_t len, const char *path, EdcError **error)
{
    size_t off = 0;
    while (off < len)
    {
        uv_fs_t req;
        uv_buf_t iov = uv_buf_init((char *)(data + off), (unsigned int)(len - off));
        const ssize_t wrote = uv_fs_write(g_file_loop, &req, fd, &iov, 1, -1, NULL);
        uv_fs_req_cleanup(&req);
        if (wrote <= 0)
        {
            edc_error_set(error, EDC_ERR_FAILED, "write failed for '%s': %s", path,
                          uv_strerror((int)wrote));
            return false;
        }
        off += (size_t)wrote;
    }
    return true;
}

/* Copy [from, to) of |fd_in| to the current position of |fd_out|, a chunk at a time. */
static bool copy_range(int fd_in, int fd_out, uint64_t from, uint64_t to, char *buf, size_t buf_len,
                       const char *path, EdcError **error)
{
    while (from < to)
    {
        const uint64_t left = to - from;
        const size_t want = left > buf_len ? buf_len : (size_t)left;
        uv_fs_t req;
        uv_buf_t iov = uv_buf_init(buf, (unsigned int)want);
        const ssize_t got = uv_fs_read(g_file_loop, &req, fd_in, &iov, 1, (int64_t)from, NULL);
        uv_fs_req_cleanup(&req);
        if (got < 0)
        {
            edc_error_set(error, EDC_ERR_FAILED, "read '%s' failed: %s", path, uv_strerror((int)got));
            return false;
        }
        if (got == 0)
            break; /* the file shrank under us: stop rather than loop */
        if (!write_all(fd_out, buf, (size_t)got, path, error))
            return false;
        from += (uint64_t)got;
    }
    return true;
}

bool edc_file_scan_matches(const char *path, const char *needle, size_t needle_len, size_t max_matches,
                           struct edc_file_match **out, size_t *out_count, EdcError **error)
{
    if (out)
        *out = NULL;
    if (out_count)
        *out_count = 0;

    /* An empty needle matches at every position and would never advance. */
    if (needle_len == 0)
        return true;

    const int fd = scan_open(path, error);
    if (fd < 0)
        return false;

    const size_t keep = needle_len - 1;
    char *chunk = (char *)malloc(EDC_SCAN_CHUNK + keep);
    if (!chunk)
    {
        edc_error_set(error, EDC_ERR_FAILED, "out of memory scanning '%s'", path);
        scan_close(fd);
        return false;
    }

    size_t count = 0, cap = 0;
    struct edc_file_match *matches = NULL;
    bool ok = false;

    size_t carry = 0;         /* bytes kept from the previous chunk, at the front of |chunk| */
    uint64_t base = 0;        /* file offset of chunk[carry] */
    uint64_t next_search = 0; /* file offset the scan resumes from, so matches never overlap */
    int64_t line = 1;         /* line the next uncounted byte belongs to */
    uint64_t counted = 0;     /* file offset up to which newlines have been counted */

    for (;;)
    {
        uv_fs_t req;
        uv_buf_t buf = uv_buf_init(chunk + carry, (unsigned int)EDC_SCAN_CHUNK);
        const ssize_t got = uv_fs_read(g_file_loop, &req, fd, &buf, 1, -1, NULL);
        if (got < 0)
        {
            edc_error_set(error, EDC_ERR_FAILED, "read '%s' failed: %s", path, uv_strerror((int)got));
            uv_fs_req_cleanup(&req);
            goto done;
        }
        uv_fs_req_cleanup(&req);

        const size_t total = carry + (size_t)got;

        size_t pos = (next_search > base) ? (size_t)(next_search - base) : 0;
        while (pos + needle_len <= total)
        {
            if (memcmp(chunk + pos, needle, needle_len) != 0)
            {
                pos++;
                continue;
            }

            const uint64_t at = base + pos;

            /* Count newlines up to the match, forward only. Bytes before this chunk were counted
             * by the pass that held them. */
            if (counted < base)
                counted = base;
            while (counted < at)
            {
                if (chunk[counted - base] == '\n')
                    line++;
                counted++;
            }

            if (max_matches && count >= max_matches)
            {
                edc_error_set(error, EDC_ERR_INVAL,
                              "'%s' contains more than %zu occurrences of old_text; give more context, or "
                              "change them file by file.",
                              path, max_matches);
                goto done;
            }
            if (count == cap)
            {
                const size_t next_cap = cap ? cap * 2 : 64;
                struct edc_file_match *bigger =
                    (struct edc_file_match *)realloc(matches, next_cap * sizeof(*matches));
                if (!bigger)
                {
                    edc_error_set(error, EDC_ERR_FAILED, "out of memory scanning '%s'", path);
                    goto done;
                }
                matches = bigger;
                cap = next_cap;
            }
            matches[count].offset = at;
            matches[count].line = line;
            count++;

            pos += needle_len;
            next_search = at + needle_len;
        }

        if (got == 0)
            break;

        /* Keep the tail a needle could straddle, so a match spanning two chunks is still found. */
        const size_t have = total < keep ? total : keep;
        if (have > 0)
            memmove(chunk, chunk + total - have, have);
        carry = have;
        base += total - have;
    }

    ok = true;

 done:
    scan_close(fd);
    free(chunk);
    if (!ok)
    {
        free(matches);
        return false;
    }
    if (out)
        *out = matches;
    else
        free(matches);
    if (out_count)
        *out_count = count;
    return true;
}

bool edc_file_scan_lines(const char *path, edc_file_line_fn on_line, void *ctx, EdcError **error)
{
    const int fd = scan_open(path, error);
    if (fd < 0)
        return false;

    char *chunk = (char *)malloc(EDC_SCAN_CHUNK);
    if (!chunk)
    {
        edc_error_set(error, EDC_ERR_FAILED, "out of memory reading '%s'", path);
        scan_close(fd);
        return false;
    }

    /* The line being assembled. It grows only while no terminator has been seen, so its size is the
     * longest line in the file -- not the file. */
    sds line = sdsempty();
    int64_t lineno = 0;
    bool ok = false;
    bool stopped = false;

    for (;;)
    {
        uv_fs_t req;
        uv_buf_t buf = uv_buf_init(chunk, (unsigned int)EDC_SCAN_CHUNK);
        const ssize_t got = uv_fs_read(g_file_loop, &req, fd, &buf, 1, -1, NULL);
        if (got < 0)
        {
            edc_error_set(error, EDC_ERR_FAILED, "read '%s' failed: %s", path, uv_strerror((int)got));
            uv_fs_req_cleanup(&req);
            goto done;
        }
        uv_fs_req_cleanup(&req);

        size_t pos = 0;
        while (pos < (size_t)got)
        {
            const char *nl = (const char *)memchr(chunk + pos, '\n', (size_t)got - pos);
            if (!nl)
            {
                /* No terminator in what is left: carry it and wait for the next chunk. */
                line = sdscatlen(line, chunk + pos, (size_t)got - pos);
                break;
            }

            const size_t seg = (size_t)(nl - (chunk + pos));
            line = sdscatlen(line, chunk + pos, seg);
            lineno++;
            if (on_line && !on_line(line, sdslen(line), lineno, ctx))
            {
                stopped = true;
                ok = true;
                goto done;
            }
            sdsclear(line);
            pos += seg + 1;
        }

        if (got == 0)
            break;
    }

    /* A last line with no terminator is still a line. */
    if (sdslen(line) > 0)
    {
        lineno++;
        if (on_line)
            (void)on_line(line, sdslen(line), lineno, ctx);
    }

    ok = true;

 done:
    sdsfree(line);
    free(chunk);
    scan_close(fd);
    (void)stopped;
    return ok;
}

sds edc_file_read_range(const char *path, uint64_t offset, size_t cap, EdcError **error)
{
    const int fd = scan_open(path, error);
    if (fd < 0)
        return NULL;

    sds out = sdsempty();
    if (cap > 0)
    {
        char *buf = (char *)malloc(cap);
        if (!buf)
        {
            edc_error_set(error, EDC_ERR_FAILED, "out of memory reading '%s'", path);
            sdsfree(out);
            scan_close(fd);
            return NULL;
        }
        uv_fs_t req;
        uv_buf_t iov = uv_buf_init(buf, (unsigned int)cap);
        const ssize_t got = uv_fs_read(g_file_loop, &req, fd, &iov, 1, (int64_t)offset, NULL);
        uv_fs_req_cleanup(&req);
        if (got < 0)
        {
            edc_error_set(error, EDC_ERR_FAILED, "read '%s' failed: %s", path, uv_strerror((int)got));
            free(buf);
            sdsfree(out);
            scan_close(fd);
            return NULL;
        }
        if (got > 0)
            out = sdscatlen(out, buf, (size_t)got);
        free(buf);
    }
    scan_close(fd);
    return out;
}

bool edc_file_is_utf8(const char *path, bool *out_valid, EdcError **error)
{
    if (out_valid)
        *out_valid = true;

    const int fd = scan_open(path, error);
    if (fd < 0)
        return false;

    char *chunk = (char *)malloc(EDC_SCAN_CHUNK + 4);
    if (!chunk)
    {
        edc_error_set(error, EDC_ERR_FAILED, "out of memory reading '%s'", path);
        scan_close(fd);
        return false;
    }

    bool ok = false;
    bool valid = true;
    size_t carry = 0;
    for (;;)
    {
        uv_fs_t req;
        uv_buf_t buf = uv_buf_init(chunk + carry, (unsigned int)EDC_SCAN_CHUNK);
        const ssize_t got = uv_fs_read(g_file_loop, &req, fd, &buf, 1, -1, NULL);
        if (got < 0)
        {
            edc_error_set(error, EDC_ERR_FAILED, "read '%s' failed: %s", path, uv_strerror((int)got));
            uv_fs_req_cleanup(&req);
            goto done;
        }
        uv_fs_req_cleanup(&req);

        const size_t total = carry + (size_t)got;
        size_t i = 0;
        while (i < total)
        {
            const size_t n = edc_utf8_seq_len((const unsigned char *)chunk + i, total - i);
            if (n == 0)
            {
                /* Either a sequence split by the chunk boundary (wait for more, unless this IS the
                 * end of the file) or genuinely malformed bytes. Malformed content is an ANSWER, not
                 * a read failure -- conflating the two made this report "could not read" for a GBK
                 * file, which is exactly the case the caller needs to tell apart. */
                if (got > 0 && total - i < 4)
                    break;
                valid = false;
                break;
            }
            i += n;
        }
        if (!valid)
            break;

        if (got == 0)
        {
            if (i < total)
                valid = false; /* dangling bytes at EOF */
            break;
        }

        carry = total - i;
        if (carry > 0)
            memmove(chunk, chunk + i, carry);
    }

    ok = true;

 done:
    scan_close(fd);
    free(chunk);
    if (ok && out_valid)
        *out_valid = valid;
    return ok;
}

bool edc_file_replace_spans_atomic(const char *path, const struct edc_file_span *spans, size_t n,
                                   const char *replacement, size_t replacement_len, uint64_t prefix_skip,
                                   EdcError **error)
{
    uv_fs_t req;

    /* Size and mode from one stat: the size bounds the final copy, the mode is carried over so the
     * replacement does not silently loosen or tighten permissions. */
    uv_fs_t stat_req;
    if (uv_fs_stat(g_file_loop, &stat_req, path, NULL) != 0)
    {
        edc_error_set(error, EDC_ERR_FAILED, "stat '%s' failed: %s", path, uv_strerror((int)stat_req.result));
        uv_fs_req_cleanup(&stat_req);
        return false;
    }
    const uint64_t file_size = (uint64_t)stat_req.statbuf.st_size;
    const int orig_mode = stat_req.statbuf.st_mode & 07777;
    uv_fs_req_cleanup(&stat_req);

    /* |offsets| are relative to the content WITHOUT the prefix (edit_file reads through the BOM
     * stripper, so its offsets are BOM-less); the file itself starts |prefix_skip| bytes in. */
    const uint64_t content_len = file_size > prefix_skip ? file_size - prefix_skip : 0;

    sds dir = edc_path_dirname(path);
    sds base = path_leaf(path);
    if (!dir || !base)
    {
        if (dir)
            sdsfree(dir);
        if (base)
            sdsfree(base);
        edc_error_set(error, EDC_ERR_FAILED, "cannot split '%s' for a temporary file", path);
        return false;
    }

    /* Beside the original, so the rename stays inside one filesystem and is therefore atomic. */
    sds tmp = sdsempty();
    int fd_out = -1;
    {
        static unsigned seq = 0;
        for (int attempt = 0; attempt < 100 && fd_out < 0; attempt++)
        {
            sdsclear(tmp);
            tmp = sdscatprintf(tmp, "%s%c.%s.%llx%u.tmp", dir, PATH_SEP, base,
                               (unsigned long long)uv_hrtime(), seq++);
            uv_fs_t open_req;
            fd_out = (int)uv_fs_open(g_file_loop, &open_req, tmp,
                                     O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600, NULL);
            uv_fs_req_cleanup(&open_req);
        }
    }
    sdsfree(dir);
    sdsfree(base);

    if (fd_out < 0)
    {
        edc_error_set(error, EDC_ERR_FAILED, "cannot create a temporary file beside '%s'", path);
        sdsfree(tmp);
        return false;
    }

    const int fd_in = scan_open(path, error);
    if (fd_in < 0)
    {
        scan_close(fd_out);
        uv_fs_t un;
        uv_fs_unlink(g_file_loop, &un, tmp, NULL);
        uv_fs_req_cleanup(&un);
        sdsfree(tmp);
        return false;
    }

    bool ok = false;
    char *buf = (char *)malloc(EDC_SCAN_CHUNK);
    if (!buf)
    {
        edc_error_set(error, EDC_ERR_FAILED, "out of memory rewriting '%s'", path);
        goto close_both;
    }

    /* The prefix the offsets are not relative to (a BOM the caller stripped). */
    if (prefix_skip > 0 && !copy_range(fd_in, fd_out, 0, prefix_skip, buf, EDC_SCAN_CHUNK, path, error))
        goto free_buf;

    /* Walk the file once: plain copies between the ranges, the replacement at each range. Reading
     * by absolute offset is what makes this simple -- the read position tracks the ORIGINAL while
     * the write position does not, which is why a longer replacement cannot be written in place. */
    {
        uint64_t prev = 0; /* content-space offset up to which the file has been emitted */
        for (size_t i = 0; i < n; i++)
        {
            const uint64_t start = spans[i].offset > content_len ? content_len : spans[i].offset;
            uint64_t end = start + spans[i].len;
            if (end > content_len)
                end = content_len;
            if (start < prev)
                continue; /* overlapping or unsorted: skip rather than corrupt */
            if (!copy_range(fd_in, fd_out, prev + prefix_skip, start + prefix_skip, buf, EDC_SCAN_CHUNK, path,
                            error))
                goto free_buf;
            if (replacement_len > 0 && !write_all(fd_out, replacement, replacement_len, path, error))
                goto free_buf;
            prev = end;
        }
        if (!copy_range(fd_in, fd_out, prev + prefix_skip, file_size, buf, EDC_SCAN_CHUNK, path, error))
            goto free_buf;
    }

    ok = true;

 free_buf:
    free(buf);
 close_both:
    scan_close(fd_in);
    scan_close(fd_out);

    if (ok)
    {
        /* Flush before the rename: a crash must not leave the new name pointing at unwritten
         * blocks. Reopened because a read-only handle is not enough on every platform. */
        uv_fs_t sync_req;
        const int sync_fd = (int)uv_fs_open(g_file_loop, &sync_req, tmp, O_RDWR, 0, NULL);
        uv_fs_req_cleanup(&sync_req);
        if (sync_fd >= 0)
        {
            uv_fs_fsync(g_file_loop, &sync_req, sync_fd, NULL);
            uv_fs_req_cleanup(&sync_req);
            uv_fs_chmod(g_file_loop, &sync_req, tmp, orig_mode, NULL);
            uv_fs_req_cleanup(&sync_req);
            scan_close(sync_fd);
        }

        const int renamed = uv_fs_rename(g_file_loop, &sync_req, tmp, path, NULL);
        if (renamed != 0)
        {
            edc_error_set(error, EDC_ERR_FAILED, "cannot replace '%s': %s", path, uv_strerror(renamed));
            ok = false;
        }
        uv_fs_req_cleanup(&sync_req);
    }

    if (!ok)
    {
        /* The original was never touched; the temporary is litter. */
        uv_fs_t un;
        uv_fs_unlink(g_file_loop, &un, tmp, NULL);
        uv_fs_req_cleanup(&un);
    }
    sdsfree(tmp);
    return ok;
}

bool edc_file_write(const char *path, const char *content, ssize_t len, EdcError **error)
{
    size_t write_len = (len < 0) ? strlen(content) : (size_t)len;

    uv_fs_t req;
    int fd = (int)uv_fs_open(g_file_loop, &req, path, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0644, NULL);
    if (fd < 0)
    {
        edc_error_set(error, EDC_ERR_FAILED, "open '%s' for write failed: %s", path, uv_strerror(fd));
        uv_fs_req_cleanup(&req);
        return false;
    }
    uv_fs_req_cleanup(&req);

    uv_buf_t iov = uv_buf_init((char *)content, write_len);
    int r = (int)uv_fs_write(g_file_loop, &req, fd, &iov, 1, 0, NULL);
    uv_fs_req_cleanup(&req);

    uv_fs_t cr;
    uv_fs_close(g_file_loop, &cr, fd, NULL);
    uv_fs_req_cleanup(&cr);

    if (r < 0)
    {
        edc_error_set(error, EDC_ERR_FAILED, "write '%s' failed: %s", path, uv_strerror(r));
        return false;
    }
    return true;
}

/* True when the resolved parent directory of |path| lives inside |root|.
 * |root| == NULL/"" disables the check. A parent that cannot be resolved (e.g.
 * does not exist yet) fails closed. */
static bool edc_path_parent_within(const char *path, const char *root)
{
    if (!root || !root[0])
        return true;

    sds parent = edc_path_dirname(path);
    char *pr = realpath(parent, NULL);
    char *rr = realpath(root, NULL);
    sdsfree(parent);

    bool ok = false;
    if (pr && rr)
    {
        ok = edc_path_is_within(pr, rr);
    }
    free(pr);
    free(rr);
    return ok;
}

static int edc_fopen_flags_from_mode(const char *mode)
{
    bool plus = strchr(mode, '+') != NULL;
    int flags;
    if (mode[0] == 'a')
        flags = O_WRONLY | O_CREAT | O_APPEND;
    else if (mode[0] == 'w')
        flags = O_WRONLY | O_CREAT | O_TRUNC;
    else
        flags = O_WRONLY | O_CREAT;
    return plus ? ((flags & ~O_WRONLY) | O_RDWR) : flags;
}

FILE *edc_file_fopen_safe(const char *path, const char *mode, const char *root)
{
    if (!path || !mode)
        return NULL;

    /* The rules live in edc_path_guard: symlink refused, target contained in |root|, a
     * file that does not exist yet resolved through its parent. |conf| NULL = no denylist
     * here; the guarded READERS are the ones that consult it. */
    struct edc_path_rules rules = {.root = root, .writable = true, .refuse_symlink = true};
    sds resolved = edc_path_guard_resolve(&rules, path, NULL);
    if (!resolved)
    {
        errno = EACCES;
        return NULL;
    }

    int fd = open(resolved, edc_fopen_flags_from_mode(mode) | O_NOFOLLOW, 0644);
    sdsfree(resolved);
    if (fd < 0)
        return NULL;

    FILE *f = fdopen(fd, mode);
    if (!f)
        close(fd);
    return f;
}

bool edc_file_write_safe(const char *path, const char *content, ssize_t len, const char *root, EdcError **error)
{
    if (!path || !content)
        return false;

    struct stat lst;
    if (lstat(path, &lst) == 0 && S_ISLNK(lst.st_mode))
    {
        edc_error_set(error, EDC_ERR_SANDBOX, "refusing to write through symlink '%s'", path);
        return false;
    }
    if (!edc_path_parent_within(path, root))
    {
        edc_error_set(error, EDC_ERR_SANDBOX, "refusing to write outside '%s': '%s'", root, path);
        return false;
    }
    return edc_file_write(path, content, len, error);
}

static int edc_file_test_flags(const char *path)
{
    uv_fs_t req;
    int r = (int)uv_fs_stat(g_file_loop, &req, path, NULL);
    uv_fs_req_cleanup(&req);
    return (r == 0) ? (int)req.statbuf.st_mode : 0;
}

bool edc_file_exists(const char *path)
{
    return edc_file_test_flags(path) != 0;
}

bool edc_file_is_dir(const char *path)
{
    return S_ISDIR(edc_file_test_flags(path));
}

bool edc_file_is_regular(const char *path)
{
    return S_ISREG(edc_file_test_flags(path));
}

bool edc_file_restrict_owner(const char *path)
{
#ifdef _WIN32
    /* Mode bits are not the mechanism here, and fabricating an ACL is out of scope. */
    (void)path;
    return true;
#else
    if (!path || !path[0])
        return false;

    struct stat st;
    if (stat(path, &st) != 0)
        return false;

    const mode_t want = S_ISDIR(st.st_mode) ? 0700 : 0600;
    if ((st.st_mode & 0777) == want)
        return true;
    return chmod(path, want) == 0;
#endif
}

bool edc_dir_create_with_parents(const char *path, int mode, EdcError **error)
{
    if (!path || !path[0])
    {
        edc_error_set(error, EDC_ERR_INVAL, "mkdir: empty path");
        return false;
    }

    sds partial = sdsempty();
    const char *p = path;

    /* Carry the root into the first segment instead of creating it: "/" on POSIX, a
     * drive ("C:") or a UNC share ("\\server\share") on Windows. Everything below is
     * created one level at a time -- splitting on '/' only handed a whole Windows path
     * to mkdir() as a single segment, which fails as soon as more than the last level
     * is missing (it only ever worked because EEXIST was tolerated).
     *
     * A leading double separator means a UNC share on WINDOWS only. On POSIX "//x" is
     * just "/x" (a leading "//" may be implementation-defined, but it is never a
     * server/share pair): treating it as UNC made this function silently SKIP the first
     * two components -- e.g. "//.edgeclaw/.recovery/123/evidence" kept
     * "//.edgeclaw/.recovery/" as an already-existing "root" and then tried to mkdir
     * its child, which failed with ENOENT because ".edgeclaw/.recovery" had never been
     * created. That is the recovery-mode mkdir failure seen when a home resolves to "/".
     * Fold repeated leading separators into the single POSIX root instead. */
    if (edc_path_is_absolute(path))
    {
#ifdef _WIN32
        if (edc_path_is_sep(p[0]) && edc_path_is_sep(p[1]))
        {
            const char *q = p + 2;
            for (int part = 0; part < 2 && *q; part++) /* \\server\share */
            {
                while (*q && !edc_path_is_sep(*q))
                    q++;
                while (edc_path_is_sep(*q))
                    q++;
            }
            partial = sdscatlen(partial, p, (size_t)(q - p));
            p = q;
        }
        else if (edc_path_is_sep(*p))
        {
            partial = sdscatlen(partial, p, 1); /* the rooted separator, kept as written */
            while (edc_path_is_sep(*p))
                p++;
        }
        else
        {
            p += 2; /* "C:" */
            if (edc_path_is_sep(*p))
                p++;
            partial = sdscatlen(partial, path, (size_t)(p - path));
        }
#else
        partial = sdscatlen(partial, p, 1); /* "/" is the whole POSIX root */
        while (edc_path_is_sep(*p))
            p++;
#endif
    }

    while (*p)
    {
        while (edc_path_is_sep(*p))
            p++;
        if (!*p)
            break;

        const char *next = p;
        while (*next && !edc_path_is_sep(*next))
            next++;

        if (sdslen(partial) > 0 && !edc_path_is_sep(partial[sdslen(partial) - 1]))
        {
            const char sep = PATH_SEP;
            partial = sdscatlen(partial, &sep, 1);
        }
        partial = sdscatlen(partial, p, (size_t)(next - p));

        uv_fs_t req;
        int r = (int)uv_fs_mkdir(g_file_loop, &req, partial, mode, NULL);
        uv_fs_req_cleanup(&req);
        if (r < 0 && r != UV_EEXIST) /* libuv codes are not -errno; UV_EEXIST is -4075 on Windows, not -EEXIST */
        {
            edc_error_set(error, EDC_ERR_FAILED, "mkdir '%s' failed: %s", partial, uv_strerror(r));
            sdsfree(partial);
            return false;
        }
        p = next;
    }

    sdsfree(partial);
    return true;
}

/* "." and ".." are on every directory listing and no caller means them: three callers
 * used to filter them out with their own copy of this test, and a fourth (the list_dir
 * tool) showed them to the model as if they were entries. */
static bool edc_dir_entry_is_dot(const char *name)
{
    return strcmp(name, ".") == 0 || strcmp(name, "..") == 0;
}

bool edc_dir_foreach(const char *path, edc_dir_entry_cb cb, void *userdata, EdcError **error)
{
#ifdef _WIN32
    sds pattern = edc_path_join(path, "*", NULL);
    WIN32_FIND_DATA fd;
    HANDLE hFind = FindFirstFile(pattern, &fd);
    sdsfree(pattern);

    if (hFind == INVALID_HANDLE_VALUE)
    {
        /* DWORD is 32 bits by definition (Win32 API); say so instead of %lu, which is 32 on
         * Windows but 64 on LP64 -- a format that happens to match the platform here and
         * would be wrong the moment this value were anything else. */
        edc_error_set(error, EDC_ERR_FAILED, "FindFirstFile '%s' failed: %" PRIu32, path,
                      (uint32_t)GetLastError());
        return false;
    }

    do
    {
        if (edc_dir_entry_is_dot(fd.cFileName))
            continue;

        int type = UV_DIRENT_UNKNOWN;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            type = UV_DIRENT_DIR;
        else
            type = UV_DIRENT_FILE;
        cb(fd.cFileName, type, userdata);
    } while (FindNextFile(hFind, &fd));

    FindClose(hFind);
    return true;
#else
    DIR *dir = opendir(path);
    if (!dir)
    {
        edc_error_set(error, EDC_ERR_FAILED, "opendir '%s' failed: %s", path, strerror(errno));
        return false;
    }

    struct dirent *entry;
    while ((entry = readdir(dir)))
    {
        if (edc_dir_entry_is_dot(entry->d_name))
            continue;

        int type = UV_DIRENT_UNKNOWN;
        if (entry->d_type == DT_DIR)
            type = UV_DIRENT_DIR;
        else if (entry->d_type == DT_REG)
            type = UV_DIRENT_FILE;
        else if (entry->d_type == DT_LNK)
            type = UV_DIRENT_LINK;
        cb(entry->d_name, type, userdata);
    }

    closedir(dir);
    return true;
#endif
}

sds edc_path_join(const char *first, ...)
{
#ifdef _WIN32
    const char sep = '\\';
#else
    const char sep = '/';
#endif
    va_list args;
    va_start(args, first);

    sds result = sdsempty();

    for (const char *seg = first; seg; seg = va_arg(args, const char *))
    {
        if (*seg == '\0')
            continue;
        size_t len = sdslen(result);
        /* Add one separator between segments, but never stack them: a doubled
         * separator is a different animal on the two platforms -- a UNC prefix on
         * Windows, an implementation-defined path on POSIX. Joining "/" + ".edgeclaw"
         * must give "/.edgeclaw", not "//.edgeclaw": the doubled form broke recovery's
         * mkdir (edc_dir_create_with_parents read it as a UNC root) when a home
         * resolved to the filesystem root. A Windows drive root "C:\" keeps its own
         * trailing separator, so append the next segment directly there. */
        if (len > 0 && !edc_path_is_sep(result[len - 1]))
            result = sdscatlen(result, &sep, 1);
        result = sdscat(result, seg);
    }

    va_end(args);
#ifdef _WIN32
    {
        size_t len = sdslen(result);
        for (size_t i = 0; i < len; i++)
            if (result[i] == '/')
                result[i] = '\\';
    }
#endif
    return result;
}

sds edc_path_dirname(const char *path)
{
    if (!path)
        return sdsempty();
#ifdef _WIN32
    const char *last_slash = strrchr(path, '/');
    const char *last_bslash = strrchr(path, '\\');
    const char *last = last_slash > last_bslash ? last_slash : last_bslash;
#else
    const char *last = strrchr(path, '/');
#endif
    if (!last)
        return sdsnew(".");
    if (last == path)
        return sdsnewlen(path, 1);
    return sdsnewlen(path, (size_t)(last - path));
}

sds edc_cwd(void)
{
    char buf[4096];
    size_t size = sizeof(buf);
    int r = uv_cwd(buf, &size);
    if (r != 0)
        return sdsempty();
    return sdsnewlen(buf, size);
}

sds edc_homedir(void)
{
    char buf[4096];
    size_t size = sizeof(buf);
    int r = uv_os_homedir(buf, &size);
    if (r != 0)
        return sdsempty();
    return sdsnewlen(buf, size);
}

sds edc_os_name(void)
{
    uv_utsname_t info;
    int r = uv_os_uname(&info);
    if (r != 0)
        return sdsnew("Unknown");
    return sdsnew(info.sysname);
}
