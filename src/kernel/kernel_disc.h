/*
 * kernel_disc.h - the game disc served from an Xbox disc image (kernel_disc.c)
 *
 * Usage, from a game's main():
 *     char err[256];
 *     if (!xbox_disc_mount("/path/game.iso", err, sizeof err)) { report err }
 *     xbox_path_init("/path/game.iso", save_dir);   // the image as the game dir
 * Every guest path the path layer sends under the image's path (D:\ and the
 * other game-dir rules) is then read from the image, read-only.
 */
#ifndef XBOX_KERNEL_DISC_H
#define XBOX_KERNEL_DISC_H

#include <stddef.h>
#include <stdint.h>
#include <time.h>

/* Reads the image's directory. Returns 1, or 0 with a reason in `err`. */
int xbox_disc_mount(const char *image_path, char *err, size_t errlen);

/* The same for an image given as an open descriptor, for hosts that hand out
 * files and not paths (Android's file picker). `name` is the absolute path the
 * disc is served under, to pass to xbox_path_init(); nothing opens it, and no
 * real folder may be there. The caller keeps its own descriptor: this takes a
 * duplicate. The descriptor must be a plain readable file, not a pipe. */
int xbox_disc_mount_fd(int fd, const char *name, char *err, size_t errlen);

/* The mounted image's path (or name), or NULL. */
const char *xbox_disc_image(void);

/* Reads a whole file of the mounted disc (path relative to its root, '/' or
 * not) into a malloc'd buffer. Returns 1, or 0 if absent or unreadable. */
int xbox_disc_read_file(const char *rel, void **data, size_t *size);

/* ---- for the file backend (kernel_file.c) ---------------------------- */

typedef struct {
    int      node;      /* index in the disc's table; 0 is the root */
    uint64_t offset;    /* the file's first byte, in the image */
    uint64_t size;      /* 0 for a directory */
    int      is_dir;
    uint8_t  attr;      /* XDVDFS attributes, the FILE_ATTRIBUTE_* bits */
} xbox_disc_ent;

enum {
    XBOX_DISC_NOT_DISC = 0,  /* not a path under the image */
    XBOX_DISC_FOUND    = 1,
    XBOX_DISC_NO_FILE  = -1, /* the folder exists, the name does not */
    XBOX_DISC_NO_PATH  = -2, /* a folder on the way does not exist */
};

/* Looks up a translated host path. Case is ignored. */
int  xbox_disc_lookup(const char *host_path, xbox_disc_ent *out);

/* The k-th entry of directory `dir_node`, in disc order. Returns 0 past the end. */
int  xbox_disc_child(int dir_node, int k, const char **name, xbox_disc_ent *out);

/* The image's modification time: the file times every disc entry reports. */
time_t xbox_disc_mtime(void);

/* A new descriptor of the image. Its host file position means nothing: with a
 * descriptor mount it is shared. Read with pread; the position a title sees is
 * xbox_disc_fd_pos. */
int  xbox_disc_open_fd(void);

/* Which descriptors are disc files. Set at open, cleared at close. */
void xbox_disc_fd_set(int fd, const xbox_disc_ent *e);
void xbox_disc_fd_clear(int fd);
int  xbox_disc_fd(int fd, xbox_disc_ent *out);   /* 1 if fd is a disc file */

/* An open disc file's position, from the file's start (0 at open). */
int64_t xbox_disc_fd_pos(int fd);
void    xbox_disc_fd_set_pos(int fd, int64_t pos);

#endif
