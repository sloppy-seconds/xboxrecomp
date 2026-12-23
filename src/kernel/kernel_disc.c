/*
 * kernel_disc.c - serve the game disc (D:\) straight from an Xbox disc image
 *
 * Without this the game dir must be the extracted disc: 2+ GB copied out of
 * the image before the first run. With xbox_disc_mount(image), the POSIX file
 * backend (kernel_file.c) answers every path under the image's own path from
 * the image: pass that same path to xbox_path_init() as the game dir.
 *
 * The image's path works as the root because it names a regular file: no real
 * file or folder can exist under it (open() of "<image>/x" fails with ENOTDIR),
 * so a path under it can only mean the disc.
 *
 * The format. An Xbox disc's game partition is an XDVDFS volume: 2048-byte
 * sectors, the volume descriptor at sector 32 ("MICROSOFT*XBOX*MEDIA" at its
 * start and at byte 0x7EC), giving the root directory's sector and size. A
 * directory is a binary tree of entries:
 *   u16 left, u16 right   -- subtrees, as offsets in 4-byte units from the
 *                            start of the directory table (0 or 0xFFFF: none)
 *   u32 sector, u32 size  -- the file's data, or the subdirectory's table
 *   u8  attributes        -- 0x10: directory
 *   u8  name length, then the name
 * Every file is one contiguous run of sectors, so an open file is the image
 * plus an offset and a length. A trimmed image (.xiso) starts with the game
 * partition; a full dump has the video partition first and the game partition
 * at a fixed offset that depends on the disc format.
 *
 * The whole directory tree is read once, at mount, into a flat table; lookups
 * ignore case, as the console's file systems do.
 *
 * POSIX only for now. The Win32 file backend needs the same hooks.
 */

#include "kernel.h"
#include "kernel_disc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if !defined(_WIN32)
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#define XDVD_SECTOR 2048u
static const char k_magic[] = "MICROSOFT*XBOX*MEDIA";
static const long long k_partition_offsets[] = {
    0,                  /* trimmed .xiso */
    0x18300000LL,       /* XGD1 full dump */
    0x0FD90000LL,       /* XGD2 */
    0x02080000LL,       /* XGD3 */
};

typedef struct {
    char     *name;
    int       parent;
    int       first_child;  /* -1: none */
    int       next;         /* next sibling, in disc (sorted) order */
    uint64_t  offset;       /* absolute, in the image */
    uint64_t  size;
    uint8_t   attr;
} disc_node;

static char       s_image[MAX_PATH];
static int        s_image_fd = -1;  /* xbox_disc_mount_fd: our copy of the image's
                                     * descriptor. -1: mounted by path */
static size_t     s_image_len;
static int        s_mounted;
static time_t     s_mtime;
static long long  s_base;
static long long  s_image_size;
static disc_node *s_nodes;
static int        s_count, s_cap;

/* Per-fd state of the open disc files, indexed by fd. */
/* pos is the file position, in the file's own terms. The host's own position
 * cannot carry it: with an image mounted from a descriptor every open file is
 * a duplicate of that one, and duplicates share one position. */
typedef struct { int used; int64_t pos; xbox_disc_ent e; } fd_slot;
static fd_slot *s_fds;
static int      s_fds_cap;
static pthread_mutex_t s_fds_lock = PTHREAD_MUTEX_INITIALIZER;

static int img_read(int fd, long long off, void *buf, size_t len)
{
    if (off < 0 || off + (long long)len > s_image_size)
        return 0;
    return pread(fd, buf, len, (off_t)off) == (ssize_t)len;
}

static int add_node(const char *name, size_t nlen, int parent,
                    uint64_t offset, uint64_t size, uint8_t attr)
{
    disc_node *n;
    if (s_count == s_cap) {
        int cap = s_cap ? s_cap * 2 : 256;
        disc_node *p = realloc(s_nodes, (size_t)cap * sizeof *p);
        if (!p) return -1;
        s_nodes = p;
        s_cap = cap;
    }
    n = &s_nodes[s_count];
    n->name = malloc(nlen + 1);
    if (!n->name) return -1;
    memcpy(n->name, name, nlen);
    n->name[nlen] = '\0';
    n->parent = parent;
    n->first_child = -1;
    n->next = -1;
    n->offset = offset;
    n->size = size;
    n->attr = attr;
    return s_count++;
}

/* A name from the image becomes a path component: refuse anything that is not
 * a plain name, so a crafted image cannot alias "." or ".." or a separator. */
static int plain_name(const uint8_t *n, size_t len)
{
    if ((len == 1 && n[0] == '.') || (len == 2 && n[0] == '.' && n[1] == '.'))
        return 0;
    for (size_t i = 0; i < len; i++)
        if (n[i] == '/' || n[i] == '\\' || n[i] == ':' || n[i] < 0x20)
            return 0;
    return 1;
}

/* Reads one directory table (an in-order walk of its tree) into children of
 * `dir`, then recurses into the subdirectories. The depth limit and the
 * visit budget bound a malformed image's cycles. */
static int read_dir(int fd, int dir, uint32_t sector, uint32_t size, int depth,
                    int *budget, char *err, size_t errlen)
{
    uint8_t *t;
    uint32_t stack[512], pos = 0;
    int sp = 0, last = -1, ok = 0;

    if (size == 0)
        return 1;
    if (depth > 32 || size > 64u * 1024 * 1024) {
        snprintf(err, errlen, "the disc's directory tree is malformed");
        return 0;
    }
    t = malloc(size);
    if (!t || !img_read(fd, s_base + (long long)sector * XDVD_SECTOR, t, size)) {
        snprintf(err, errlen, "a directory lies outside the image (truncated?)");
        free(t);
        return 0;
    }
    /* An empty directory can be a table of padding, with no entry at all. */
    if (size >= 4 && t[0] == 0xFF && t[1] == 0xFF && t[2] == 0xFF && t[3] == 0xFF) {
        free(t);
        return 1;
    }
    for (;;) {
        while (pos != 0xFFFFFFFFu) {
            uint16_t left;
            if (sp >= 512 || --*budget < 0 || pos + 14 > size)
                goto bad;
            stack[sp++] = pos;
            memcpy(&left, t + pos, 2);
            pos = (left == 0 || left == 0xFFFF) ? 0xFFFFFFFFu : (uint32_t)left * 4;
        }
        if (sp == 0)
            break;
        {
            uint16_t right;
            uint32_t esec, esize;
            uint8_t attr, nlen;
            int id;
            pos = stack[--sp];
            memcpy(&right, t + pos + 2, 2);
            memcpy(&esec, t + pos + 4, 4);
            memcpy(&esize, t + pos + 8, 4);
            attr = t[pos + 12];
            nlen = t[pos + 13];
            if (nlen == 0 || pos + 14 + nlen > size || !plain_name(t + pos + 14, nlen))
                goto bad;
            id = add_node((const char *)t + pos + 14, nlen, dir,
                          (uint64_t)s_base + (uint64_t)esec * XDVD_SECTOR, esize, attr);
            if (id < 0)
                goto bad;
            if (last < 0) s_nodes[dir].first_child = id;
            else          s_nodes[last].next = id;
            last = id;
            if (!(attr & 0x10) && (long long)s_nodes[id].offset + (long long)esize > s_image_size) {
                snprintf(err, errlen, "%s lies past the end of the image (truncated?)",
                         s_nodes[id].name);
                free(t);
                return 0;
            }
            if ((attr & 0x10) && !read_dir(fd, id, esec, esize, depth + 1, budget, err, errlen)) {
                free(t);
                return 0;
            }
            pos = (right == 0 || right == 0xFFFF) ? 0xFFFFFFFFu : (uint32_t)right * 4;
        }
    }
    ok = 1;
bad:
    if (!ok)
        snprintf(err, errlen, "the disc's directory tree is malformed");
    free(t);
    return ok;
}

static void unmount(void)
{
    for (int i = 0; i < s_count; i++)
        free(s_nodes[i].name);
    free(s_nodes);
    s_nodes = NULL;
    s_count = s_cap = 0;
    s_mounted = 0;
    if (s_image_fd >= 0)
        close(s_image_fd);
    s_image_fd = -1;
    s_image[0] = '\0';
    s_image_len = 0;
}

/* The volume behind `fd`, served under the path `image`. Closes fd, unless
 * `keep`: then it becomes s_image_fd. */
static int mount_open(int fd, int keep, const char *image, char *err, size_t errlen)
{
    struct stat st;
    int found = 0, budget = 1 << 20;
    uint32_t root_sector = 0, root_size = 0;

    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        snprintf(err, errlen, "not a plain file");
        close(fd);
        return 0;
    }
    s_image_size = st.st_size;
    s_mtime = st.st_mtime;
    for (size_t i = 0; i < sizeof k_partition_offsets / sizeof k_partition_offsets[0]; i++) {
        uint8_t vd[XDVD_SECTOR];
        if (!img_read(fd, k_partition_offsets[i] + 32LL * XDVD_SECTOR, vd, sizeof vd))
            continue;
        if (memcmp(vd, k_magic, 20) == 0 && memcmp(vd + 0x7EC, k_magic, 20) == 0) {
            s_base = k_partition_offsets[i];
            memcpy(&root_sector, vd + 20, 4);
            memcpy(&root_size, vd + 24, 4);
            found = 1;
            break;
        }
    }
    if (!found) {
        snprintf(err, errlen, "not an Xbox disc image (no XDVDFS volume found)");
        close(fd);
        return 0;
    }
    if (add_node("", 0, -1, 0, 0, 0x10) != 0
            || !read_dir(fd, 0, root_sector, root_size, 0, &budget, err, errlen)) {
        close(fd);
        unmount();
        return 0;
    }
    if (keep)
        s_image_fd = fd;
    else
        close(fd);
    snprintf(s_image, sizeof s_image, "%s", image);
    s_image_len = strlen(s_image);
    while (s_image_len > 1 && s_image[s_image_len - 1] == '/')
        s_image[--s_image_len] = '\0';
    s_mounted = 1;
    xbox_log(XBOX_LOG_INFO, XBOX_LOG_FILE, "disc image %s: %d entries, game partition at 0x%llX",
             s_image, s_count - 1, (unsigned long long)s_base);
    return 1;
}

int xbox_disc_mount(const char *image, char *err, size_t errlen)
{
    char dummy[8];
    int fd;

    if (!err) { err = dummy; errlen = sizeof dummy; }
    err[0] = '\0';
    unmount();
    if (strlen(image) >= sizeof s_image) {
        snprintf(err, errlen, "path too long");
        return 0;
    }
    fd = open(image, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        snprintf(err, errlen, "cannot open: %s", strerror(errno));
        return 0;
    }
    return mount_open(fd, 0, image, err, errlen);
}

int xbox_disc_mount_fd(int fd, const char *name, char *err, size_t errlen)
{
    char dummy[8];
    int own;

    if (!err) { err = dummy; errlen = sizeof dummy; }
    err[0] = '\0';
    unmount();
    if (!name || name[0] != '/' || strlen(name) >= sizeof s_image) {
        snprintf(err, errlen, "the name must be an absolute path");
        return 0;
    }
    own = fcntl(fd, F_DUPFD_CLOEXEC, 3);
    if (own < 0) {
        snprintf(err, errlen, "bad descriptor %d: %s", fd, strerror(errno));
        return 0;
    }
    return mount_open(own, 1, name, err, errlen);
}

const char *xbox_disc_image(void)
{
    return s_mounted ? s_image : NULL;
}

static void fill(int id, xbox_disc_ent *out)
{
    out->node = id;
    out->offset = s_nodes[id].offset;
    out->size = (s_nodes[id].attr & 0x10) ? 0 : s_nodes[id].size;
    out->is_dir = (s_nodes[id].attr & 0x10) != 0;
    out->attr = s_nodes[id].attr;
}

int xbox_disc_lookup(const char *host_path, xbox_disc_ent *out)
{
    const char *p;
    int cur = 0;

    if (!s_mounted || !host_path || strncmp(host_path, s_image, s_image_len) != 0
            || (host_path[s_image_len] != '\0' && host_path[s_image_len] != '/'))
        return XBOX_DISC_NOT_DISC;
    p = host_path + s_image_len;
    for (;;) {
        const char *end;
        size_t len;
        int c;
        while (*p == '/')
            p++;
        if (!*p)
            break;
        end = strchr(p, '/');
        len = end ? (size_t)(end - p) : strlen(p);
        if (!(s_nodes[cur].attr & 0x10))
            return XBOX_DISC_NO_PATH;          /* a file used as a folder */
        if (len == 1 && p[0] == '.') {
            p += len;
            continue;
        }
        for (c = s_nodes[cur].first_child; c >= 0; c = s_nodes[c].next)
            if (strlen(s_nodes[c].name) == len && strncasecmp(s_nodes[c].name, p, len) == 0)
                break;
        if (c < 0) {
            while (*(p + len) == '/')
                len++;
            return p[len] ? XBOX_DISC_NO_PATH : XBOX_DISC_NO_FILE;
        }
        cur = c;
        p += len;
    }
    if (out)
        fill(cur, out);
    return XBOX_DISC_FOUND;
}

int xbox_disc_child(int dir, int k, const char **name, xbox_disc_ent *out)
{
    int c;
    if (!s_mounted || dir < 0 || dir >= s_count)
        return 0;
    for (c = s_nodes[dir].first_child; c >= 0 && k > 0; c = s_nodes[c].next)
        k--;
    if (c < 0)
        return 0;
    if (name) *name = s_nodes[c].name;
    if (out) fill(c, out);
    return 1;
}

time_t xbox_disc_mtime(void)
{
    return s_mtime;
}

int xbox_disc_open_fd(void)
{
    if (!s_mounted)
        return -1;
    /* Not reopened through /proc/self/fd: that asks for the file's own
     * permissions again, which an app handed a descriptor may not have. */
    if (s_image_fd >= 0)
        return fcntl(s_image_fd, F_DUPFD_CLOEXEC, 3);
    return open(s_image, O_RDONLY | O_CLOEXEC);
}

void xbox_disc_fd_set(int fd, const xbox_disc_ent *e)
{
    if (fd < 0)
        return;
    pthread_mutex_lock(&s_fds_lock);
    if (fd >= s_fds_cap) {
        int cap = s_fds_cap ? s_fds_cap : 256;
        fd_slot *p;
        while (cap <= fd)
            cap *= 2;
        p = realloc(s_fds, (size_t)cap * sizeof *p);
        if (p) {
            memset(p + s_fds_cap, 0, (size_t)(cap - s_fds_cap) * sizeof *p);
            s_fds = p;
            s_fds_cap = cap;
        }
    }
    if (fd < s_fds_cap) {
        s_fds[fd].used = 1;
        s_fds[fd].pos = 0;
        s_fds[fd].e = *e;
    }
    pthread_mutex_unlock(&s_fds_lock);
}

void xbox_disc_fd_clear(int fd)
{
    pthread_mutex_lock(&s_fds_lock);
    if (fd >= 0 && fd < s_fds_cap)
        s_fds[fd].used = 0;
    pthread_mutex_unlock(&s_fds_lock);
}

int xbox_disc_fd(int fd, xbox_disc_ent *out)
{
    int used = 0;
    pthread_mutex_lock(&s_fds_lock);
    if (fd >= 0 && fd < s_fds_cap && s_fds[fd].used) {
        used = 1;
        if (out)
            *out = s_fds[fd].e;
    }
    pthread_mutex_unlock(&s_fds_lock);
    return used;
}

int64_t xbox_disc_fd_pos(int fd)
{
    int64_t pos = 0;
    pthread_mutex_lock(&s_fds_lock);
    if (fd >= 0 && fd < s_fds_cap && s_fds[fd].used)
        pos = s_fds[fd].pos;
    pthread_mutex_unlock(&s_fds_lock);
    return pos;
}

void xbox_disc_fd_set_pos(int fd, int64_t pos)
{
    pthread_mutex_lock(&s_fds_lock);
    if (fd >= 0 && fd < s_fds_cap && s_fds[fd].used)
        s_fds[fd].pos = pos;
    pthread_mutex_unlock(&s_fds_lock);
}

int xbox_disc_read_file(const char *rel, void **data, size_t *size)
{
    char path[MAX_PATH];
    xbox_disc_ent e;
    void *buf;
    int fd, ok;

    if (!s_mounted)
        return 0;
    if ((size_t)snprintf(path, sizeof path, "%s/%s", s_image, rel) >= sizeof path)
        return 0;
    if (xbox_disc_lookup(path, &e) != XBOX_DISC_FOUND || e.is_dir)
        return 0;
    buf = malloc(e.size ? (size_t)e.size : 1);
    fd = xbox_disc_open_fd();
    ok = buf && fd >= 0 && img_read(fd, (long long)e.offset, buf, (size_t)e.size);
    if (fd >= 0)
        close(fd);
    if (!ok) {
        free(buf);
        return 0;
    }
    *data = buf;
    *size = (size_t)e.size;
    return 1;
}

#else /* _WIN32: not wired into the Win32 file backend yet */

int xbox_disc_mount(const char *image, char *err, size_t errlen)
{
    (void)image;
    if (err && errlen)
        snprintf(err, errlen, "disc images are not supported on this host yet");
    return 0;
}
int xbox_disc_mount_fd(int fd, const char *name, char *err, size_t errlen)
{
    (void)fd;
    return xbox_disc_mount(name, err, errlen);
}
const char *xbox_disc_image(void) { return NULL; }
int xbox_disc_read_file(const char *rel, void **data, size_t *size)
{
    (void)rel; (void)data; (void)size;
    return 0;
}

#endif
