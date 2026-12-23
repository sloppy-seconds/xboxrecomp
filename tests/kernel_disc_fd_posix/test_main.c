/* A disc image mounted from a descriptor (xbox_disc_mount_fd), through the real
 * NtCreateFile / NtReadFile. The image is synthetic, and its file is deleted
 * before the mount: only the descriptor can reach it, as with Android's picker.
 *
 * The case that matters: every open disc file is then a duplicate of one
 * descriptor, and duplicates share one host file position. Two files read by
 * turns must each keep their own place. */
#define _GNU_SOURCE
#include "kernel.h"
#include "kernel_disc.h"
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

void xbox_log(int level, const char *subsystem, const char *fmt, ...)
{ (void)level; (void)subsystem; (void)fmt; }
const char *xbox_LookupSymbolicLink(const char *link) { (void)link; return NULL; }

static int failures;
static void check(int ok, const char *name)
{
    printf("%s: %s\n", name, ok ? "PASS" : "FAIL");
    if (!ok) failures++;
}

#define SEC 2048u
static uint8_t img[64 * SEC];

static uint32_t entry(uint32_t dir_sector, uint32_t at, uint16_t right, uint32_t sector,
                      uint32_t size, uint8_t attr, const char *name)
{
    uint8_t *p = img + dir_sector * SEC + at;
    memset(p, 0, 14);
    memcpy(p + 2, &right, 2);
    memcpy(p + 4, &sector, 4);
    memcpy(p + 8, &size, 4);
    p[12] = attr;
    p[13] = (uint8_t)strlen(name);
    memcpy(p + 14, name, strlen(name));
    return (at + 14 + (uint32_t)strlen(name) + 3) & ~3u;
}

/* /a.bin (3000 bytes), /b.bin (5000 bytes), /sub/c.bin (10 bytes) */
static void make_image(void)
{
    uint32_t root = 33, sub = 34, n, v;
    uint32_t i;
    memcpy(img + 32 * SEC, "MICROSOFT*XBOX*MEDIA", 20);
    memcpy(img + 32 * SEC + 0x7EC, "MICROSOFT*XBOX*MEDIA", 20);
    v = root; memcpy(img + 32 * SEC + 20, &v, 4);
    v = SEC;  memcpy(img + 32 * SEC + 24, &v, 4);
    memset(img + root * SEC, 0xFF, 2 * SEC);
    n = entry(root, 0, 6, 40, 3000, 0x80, "a.bin");         /* right: 24 / 4 */
    n = entry(root, 24, 12, 42, 5000, 0x80, "b.bin");
    n = entry(root, 48, 0, sub, SEC, 0x10, "sub");
    n = entry(sub, 0, 0, 45, 10, 0x80, "c.bin");
    (void)n;
    for (i = 0; i < 3000; i++) img[40 * SEC + i] = (uint8_t)(i * 7 + 1);
    for (i = 0; i < 5000; i++) img[42 * SEC + i] = (uint8_t)(i * 13 + 5);
    memcpy(img + 45 * SEC, "0123456789", 10);
}

static NTSTATUS open_guest(const char *path, HANDLE *h)
{
    XBOX_ANSI_STRING name = {(USHORT)strlen(path), (USHORT)(strlen(path) + 1), (PCHAR)path};
    XBOX_OBJECT_ATTRIBUTES oa = {0};
    XBOX_IO_STATUS_BLOCK ios = {0};
    oa.ObjectName = &name; oa.Attributes = 0x40; *h = NULL;
    return xbox_NtCreateFile(h, 0x80000000u, &oa, &ios, NULL, 0x80, 0, XBOX_FILE_OPEN, 0);
}

static int rd(HANDLE h, void *buf, ULONG n)      /* from the current position */
{
    XBOX_IO_STATUS_BLOCK ios = {0};
    NTSTATUS st = xbox_NtReadFile(h, NULL, NULL, NULL, &ios, buf, n, NULL);
    return st == STATUS_SUCCESS ? (int)ios.Information : st == STATUS_END_OF_FILE ? 0 : -1;
}

static void files(const char *how)
{
    uint8_t a[3000], b[5000], c[32];
    int na = 0, nb = 0, k;
    HANDLE ha, hb, hc;
    char label[128];
    XBOX_IO_STATUS_BLOCK ios = {0};
    XBOX_FILE_POSITION_INFORMATION pos = {0};

    check(open_guest("d:\\a.bin", &ha) == STATUS_SUCCESS
          && open_guest("d:\\B.BIN", &hb) == STATUS_SUCCESS, "two files open");
    for (;;) {                                   /* by turns, 700 at a time */
        int ra = na < 3000 ? rd(ha, a + na, 3000 - na < 700 ? 3000 - na : 700) : 0;
        int rb = nb < 5000 ? rd(hb, b + nb, 5000 - nb < 700 ? 5000 - nb : 700) : 0;
        if (ra < 0 || rb < 0 || ra + rb == 0) break;
        na += ra; nb += rb;
    }
    snprintf(label, sizeof label, "interleaved reads keep their own places (%s)", how);
    check(na == 3000 && nb == 5000 && !memcmp(a, img + 40 * SEC, 3000)
          && !memcmp(b, img + 42 * SEC, 5000), label);
    check(rd(ha, c, 4) == 0 && rd(hb, c, 4) == 0, "reads stop at the file's end");
    pos.CurrentByteOffset.QuadPart = 100;
    k = xbox_NtSetInformationFile(ha, &ios, &pos, sizeof pos, XboxFilePositionInformation)
            == STATUS_SUCCESS && rd(ha, c, 4) == 4 && !memcmp(c, img + 40 * SEC + 100, 4);
    pos.CurrentByteOffset.QuadPart = 0;
    k = k && xbox_NtQueryInformationFile(ha, &ios, &pos, sizeof pos,
            XboxFilePositionInformation) == STATUS_SUCCESS
        && pos.CurrentByteOffset.QuadPart == 104;
    check(k, "seek and tell");
    xbox_NtClose(ha);
    k = open_guest("d:\\sub\\c.bin", &hc) == STATUS_SUCCESS
        && rd(hc, c, 32) == 10 && !memcmp(c, "0123456789", 10);
    check(k, "a file in a folder, opened after a close, starts at 0");
    xbox_NtClose(hb); xbox_NtClose(hc);
    check(open_guest("d:\\none.bin", &hc) == STATUS_OBJECT_NAME_NOT_FOUND, "a missing file is missing");
}

static int descriptors(void)
{
    int n = 0;
    for (int fd = 0; fd < 1024; fd++) n += fcntl(fd, F_GETFD) != -1;
    return n;
}

int main(void)
{
    char path[] = "/tmp/xbox-disc-fd-XXXXXX", save[] = "/tmp/xbox-disc-save-XXXXXX";
    char err[256] = "";
    int fd = mkstemp(path), p[2], before, ok;
    void *data; size_t size;

    if (fd < 0 || !mkdtemp(save)) return 2;
    make_image();
    if (write(fd, img, sizeof img) != (ssize_t)sizeof img) return 2;

    ok = xbox_disc_mount(path, err, sizeof err);
    check(ok, "mounted by path");
    xbox_path_init(path, save);
    if (ok) files("path");

    unlink(path);
    lseek(fd, 12345, SEEK_SET);
    before = descriptors();
    ok = xbox_disc_mount_fd(fd, "/the-disc", err, sizeof err);
    printf("%s", err);
    check(ok, "mounted from a descriptor whose file is gone");
    xbox_path_init("/the-disc", save);
    if (ok) {
        files("descriptor");
        check(xbox_disc_read_file("sub/c.bin", &data, &size) && size == 10
              && !memcmp(data, "0123456789", 10), "whole-file read");
        check(lseek(fd, 0, SEEK_CUR) == 12345, "the caller's own position is untouched");
        check(descriptors() == before + 1, "one descriptor kept, none leaked");
        close(fd);
        files("descriptor, after the caller closed its own");
    }
    if (pipe(p)) return 2;
    check(!xbox_disc_mount_fd(p[0], "/the-disc", err, sizeof err) && err[0], "a pipe is refused");
    check(!xbox_disc_mount_fd(-1, "/the-disc", err, sizeof err) && err[0], "a bad descriptor is refused");
    rmdir(save);
    printf("%s\n", failures ? "FAILED" : "all passed");
    return failures != 0;
}
