#define _GNU_SOURCE
#include "device_store.h"

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define BY_PATH "/dev/v4l/by-path/"

int ff_device_file(const char *dir, const char *user, const char *ext, char *out, size_t out_sz) {
    if (!dir || !dir[0] || !user || !user[0] || user[0] == '.' || user[0] == '-' ||
        strchr(user, '/') || strstr(user, "..")) return -1;
    int n = snprintf(out, out_sz, "%s/%s%s", dir, user, ext);
    return (n < 0 || (size_t)n >= out_sz) ? -1 : 0;
}

int ff_camera_path_stable(const char *path) {
    static const char mark[] = "-video-index";
    if (!path || strncmp(path, BY_PATH, sizeof(BY_PATH) - 1) != 0) return 0;
    const char *name = path + sizeof(BY_PATH) - 1;
    if (name[0] == '.' || strchr(name, '/')) return 0;
    for (const char *c = name; *c; c++) if ((unsigned char)*c <= 0x20 || *c == 0x7f) return 0;
    const char *at = strstr(name, mark);
    if (!at || at == name) return 0;
    at += sizeof(mark) - 1;
    size_t digits = strspn(at, "0123456789");
    return digits >= 1 && digits <= 2 && at[digits] == '\0';
}

/* Read a small text file that must be regular, owned by `owner` and writable by nobody else.
 * Returns its length (0 = empty), -1 if it is unusable, -2 if there is none. */
static ssize_t read_trusted(const char *file, uid_t owner, char *buf, size_t size) {
    int fd = open(file, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return errno == ENOENT ? -2 : -1;
    struct stat sb;
    ssize_t n = -1;
    if (fstat(fd, &sb) == 0 && S_ISREG(sb.st_mode) && sb.st_uid == owner &&
        (sb.st_mode & 022) == 0 && sb.st_size >= 0 && sb.st_size < (off_t)size) {
        n = read(fd, buf, size - 1);
    }
    close(fd);
    if (n < 0 || memchr(buf, '\0', (size_t)n)) return -1;
    buf[n] = '\0';
    return n;
}

enum ff_campin ff_campin_load(const char *file, uid_t owner, char *rgb, size_t rgb_sz,
                              char *ir, size_t ir_sz) {
    if (!file || !rgb || !ir || rgb_sz == 0 || ir_sz == 0) return FF_CAMPIN_BAD;
    rgb[0] = ir[0] = '\0';
    char buf[1024];
    ssize_t n = read_trusted(file, owner, buf, sizeof(buf));
    if (n <= 0) return n == -2 ? FF_CAMPIN_NONE : FF_CAMPIN_BAD;

    char *save = NULL;
    for (char *line = strtok_r(buf, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        char *dst;
        size_t cap;
        const char *val;
        if (strncmp(line, "ir=", 3) == 0) { dst = ir; cap = ir_sz; val = line + 3; }
        else if (strncmp(line, "rgb=", 4) == 0) { dst = rgb; cap = rgb_sz; val = line + 4; }
        else goto bad;
        if (dst[0] || strlen(val) >= cap || !ff_camera_path_stable(val)) goto bad;
        memcpy(dst, val, strlen(val) + 1);
    }
    if (ir[0] && rgb[0] && strcmp(ir, rgb) != 0) return FF_CAMPIN_OK;
bad:
    rgb[0] = ir[0] = '\0';
    return FF_CAMPIN_BAD;
}

int ff_write_public_file(const char *file, const void *data, size_t len) {
    char tmp[512];
    int n = snprintf(tmp, sizeof(tmp), "%s.XXXXXX", file);
    if (n < 0 || (size_t)n >= sizeof(tmp)) return -1;
    int fd = mkostemp(tmp, O_CLOEXEC);
    if (fd < 0) return -1;
    const uint8_t *p = data;
    size_t off = 0;
    int ok = fchmod(fd, 0644) == 0;
    while (ok && off < len) {
        ssize_t w = write(fd, p + off, len - off);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) ok = 0; else off += (size_t)w;
    }
    ok = ok && fsync(fd) == 0;
    if (close(fd) != 0) ok = 0;
    if (!ok || rename(tmp, file) != 0) {
        (void)unlink(tmp);
        return -1;
    }
    return 0;
}

int ff_campin_save(const char *file, const char *rgb, const char *ir) {
    char buf[1024];
    if (!ff_camera_path_stable(rgb) || !ff_camera_path_stable(ir) || strcmp(rgb, ir) == 0) return -1;
    int n = snprintf(buf, sizeof(buf), "ir=%s\nrgb=%s\n", ir, rgb);
    if (n < 0 || (size_t)n >= sizeof(buf)) return -1;
    return ff_write_public_file(file, buf, (size_t)n);
}

/* "vvvv:pppp" or "vvvv:pppp:serial", numbers in exactly four hexadecimal digits. */
static int parse_camid(const char *v, struct ff_camid *id) {
    static const char hex[] = "0123456789abcdefABCDEF";
    if (id->set || strspn(v, hex) != 4 || v[4] != ':' || strspn(v + 5, hex) != 4) return -1;
    const char *rest = v + 9;
    if (rest[0] && (rest[0] != ':' || !rest[1] || strlen(rest + 1) >= sizeof(id->serial))) return -1;
    id->vid = (unsigned)strtoul(v, NULL, 16);
    id->pid = (unsigned)strtoul(v + 5, NULL, 16);
    if (rest[0]) memcpy(id->serial, rest + 1, strlen(rest + 1) + 1);
    id->set = 1;
    return 0;
}

enum ff_campin ff_camhint_load(const char *file, uid_t owner, struct ff_camhint *out) {
    memset(out, 0, sizeof(*out));
    char buf[4096];
    ssize_t n = read_trusted(file, owner, buf, sizeof(buf));
    if (n < 0) return n == -2 ? FF_CAMPIN_NONE : FF_CAMPIN_BAD;

    char *save = NULL;
    for (char *line = strtok_r(buf, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        size_t len = strlen(line);
        while (len && (line[len - 1] == ' ' || line[len - 1] == '\t' || line[len - 1] == '\r')) line[--len] = '\0';
        if (!len || line[0] == '#') continue;
        if (strncmp(line, "ir=", 3) == 0 && parse_camid(line + 3, &out->ir) == 0) continue;
        if (strncmp(line, "rgb=", 4) == 0 && parse_camid(line + 4, &out->rgb) == 0) continue;
        if (strncmp(line, "ir-bits=", 8) == 0 && !out->ir_bits) {
            const char *v = line + 8;
            out->ir_bits = !strcmp(v, "10") ? 10 : !strcmp(v, "12") ? 12 : !strcmp(v, "14") ? 14 : !strcmp(v, "16") ? 16 : 0;
            if (out->ir_bits) continue;
        }
        memset(out, 0, sizeof(*out));
        return FF_CAMPIN_BAD;
    }
    return FF_CAMPIN_OK;
}
