#define FUSE_USE_VERSION 31

#include <fuse.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <limits.h>
#include <fcntl.h>
#include <dirent.h>
#include <sys/stat.h>

/* --------------------------------------------------------------------------
 * Global state
 * -------------------------------------------------------------------------- */

struct mini_unionfs_state {
    char *lower_dir;
    char *upper_dir;
};

#define UNIONFS_DATA \
    ((struct mini_unionfs_state *) fuse_get_context()->private_data)

/* --------------------------------------------------------------------------
 * Helper: build the whiteout path in upper_dir for a given virtual path
 * e.g.  /foo/bar.txt  ->  <upper_dir>/foo/.wh.bar.txt
 * -------------------------------------------------------------------------- */
static void get_whiteout_path(const char *path, char *wh_path)
{
    char temp[PATH_MAX];
    strncpy(temp, path, PATH_MAX - 1);
    temp[PATH_MAX - 1] = '\0';

    char *slash = strrchr(temp, '/');
    if (slash && slash != temp) {
        *slash = '\0';
        snprintf(wh_path, PATH_MAX, "%s%s/.wh.%s",
                 UNIONFS_DATA->upper_dir, temp, slash + 1);
    } else {
        /* Root-level file: path is "/filename" */
        const char *basename = (slash) ? slash + 1 : path;
        snprintf(wh_path, PATH_MAX, "%s/.wh.%s",
                 UNIONFS_DATA->upper_dir, basename);
    }
}

/* --------------------------------------------------------------------------
 * Helper: ensure all intermediate directories exist inside upper_dir.
 * e.g. for virtual path /a/b/c/file.txt, create <upper_dir>/a/b/c/.
 * -------------------------------------------------------------------------- */
static void ensure_dir_path(const char *path)
{
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s%s", UNIONFS_DATA->upper_dir, path);

    /* Walk up to (but not including) the final component */
    char *p = tmp + strlen(UNIONFS_DATA->upper_dir) + 1; /* skip upper prefix + leading '/' */
    for (; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, 0755);
            *p = '/';
        }
    }
    /* Do NOT mkdir the final component — that is the file itself */
}

/* --------------------------------------------------------------------------
 * Helper: resolve a virtual path to its real path on disk.
 * Resolution order:
 *   1. Whiteout exists in upper_dir  -> -ENOENT (file is deleted)
 *   2. File exists in upper_dir      -> return upper path
 *   3. File exists in lower_dir      -> return lower path
 *   4. Otherwise                     -> -ENOENT
 * -------------------------------------------------------------------------- */
static int resolve_path(const char *path, char *resolved_path)
{
    char wh_path[PATH_MAX];
    get_whiteout_path(path, wh_path);
    if (access(wh_path, F_OK) == 0)
        return -ENOENT;

    char upper_path[PATH_MAX];
    snprintf(upper_path, PATH_MAX, "%s%s", UNIONFS_DATA->upper_dir, path);
    if (access(upper_path, F_OK) == 0) {
        strncpy(resolved_path, upper_path, PATH_MAX - 1);
        return 0;
    }

    char lower_path[PATH_MAX];
    snprintf(lower_path, PATH_MAX, "%s%s", UNIONFS_DATA->lower_dir, path);
    if (access(lower_path, F_OK) == 0) {
        strncpy(resolved_path, lower_path, PATH_MAX - 1);
        return 0;
    }

    return -ENOENT;
}

/* --------------------------------------------------------------------------
 * FUSE: getattr
 * -------------------------------------------------------------------------- */
static int unionfs_getattr(const char *path, struct stat *stbuf,
                           struct fuse_file_info *fi)
{
    (void) fi;
    char resolved[PATH_MAX];
    int ret = resolve_path(path, resolved);
    if (ret != 0) return ret;
    if (lstat(resolved, stbuf) == -1) return -errno;
    return 0;
}

/* --------------------------------------------------------------------------
 * FUSE: readdir — merge upper and lower, suppressing whiteouts and dupes
 * -------------------------------------------------------------------------- */

/* Simple fixed-size seen-name tracker to avoid duplicate entries */
#define MAX_SEEN 4096
#define NAME_BUF  256

typedef struct {
    char names[MAX_SEEN][NAME_BUF];
    int  count;
} seen_set_t;

static int seen_contains(seen_set_t *s, const char *name)
{
    for (int i = 0; i < s->count; i++)
        if (strcmp(s->names[i], name) == 0) return 1;
    return 0;
}

static void seen_add(seen_set_t *s, const char *name)
{
    if (s->count >= MAX_SEEN) return;
    strncpy(s->names[s->count], name, NAME_BUF - 1);
    s->names[s->count][NAME_BUF - 1] = '\0';
    s->count++;
}

static int unionfs_readdir(const char *path, void *buf, fuse_fill_dir_t filler,
                           off_t offset, struct fuse_file_info *fi,
                           enum fuse_readdir_flags flags)
{
    (void) offset; (void) fi; (void) flags;

    seen_set_t *seen = calloc(1, sizeof(seen_set_t));
    if (!seen) return -ENOMEM;

    const char *dirs[2] = { UNIONFS_DATA->upper_dir, UNIONFS_DATA->lower_dir };

    for (int i = 0; i < 2; i++) {
        char dir_path[PATH_MAX];
        snprintf(dir_path, PATH_MAX, "%s%s", dirs[i], path);

        DIR *dp = opendir(dir_path);
        if (!dp) continue;

        struct dirent *de;
        while ((de = readdir(dp)) != NULL) {
            const char *name = de->d_name;

            /* Skip internal whiteout files from being visible */
            if (strncmp(name, ".wh.", 4) == 0) continue;

            /* Build virtual path for this entry to check whiteout */
            char entry_vpath[PATH_MAX];
            if (strcmp(path, "/") == 0)
                snprintf(entry_vpath, PATH_MAX, "/%s", name);
            else
                snprintf(entry_vpath, PATH_MAX, "%s/%s", path, name);

            char wh_check[PATH_MAX];
            get_whiteout_path(entry_vpath, wh_check);
            if (access(wh_check, F_OK) == 0) continue; /* whited-out */

            /* Skip duplicates (upper already listed this name) */
            if (seen_contains(seen, name)) continue;

            seen_add(seen, name);
            filler(buf, name, NULL, 0, 0);
        }
        closedir(dp);
    }

    free(seen);
    return 0;
}

/* --------------------------------------------------------------------------
 * FUSE: open — triggers Copy-on-Write when opening a lower-dir file for write
 * -------------------------------------------------------------------------- */
static int unionfs_open(const char *path, struct fuse_file_info *fi)
{
    char resolved[PATH_MAX];
    int ret = resolve_path(path, resolved);
    if (ret != 0) return ret;

    /* CoW: if opening for write and file lives in lower_dir, copy it up */
    if (fi->flags & (O_WRONLY | O_RDWR)) {
        if (strncmp(resolved, UNIONFS_DATA->lower_dir,
                    strlen(UNIONFS_DATA->lower_dir)) == 0) {
            char upper_path[PATH_MAX];
            snprintf(upper_path, PATH_MAX, "%s%s",
                     UNIONFS_DATA->upper_dir, path);
            ensure_dir_path(path);

            int fd_src = open(resolved, O_RDONLY);
            int fd_dst = open(upper_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (fd_src >= 0 && fd_dst >= 0) {
                char cbuf[65536];
                ssize_t n;
                while ((n = read(fd_src, cbuf, sizeof(cbuf))) > 0)
                    write(fd_dst, cbuf, n);
            }
            if (fd_src >= 0) close(fd_src);
            if (fd_dst >= 0) close(fd_dst);

            strncpy(resolved, upper_path, PATH_MAX - 1);
        }
    }

    int fd = open(resolved, fi->flags);
    if (fd == -1) return -errno;
    fi->fh = fd;
    return 0;
}

/* --------------------------------------------------------------------------
 * FUSE: read / write / release
 * -------------------------------------------------------------------------- */
static int unionfs_read(const char *path, char *buf, size_t size,
                        off_t offset, struct fuse_file_info *fi)
{
    (void) path;
    int res = pread(fi->fh, buf, size, offset);
    return (res == -1) ? -errno : res;
}

static int unionfs_write(const char *path, const char *buf, size_t size,
                         off_t offset, struct fuse_file_info *fi)
{
    (void) path;
    int res = pwrite(fi->fh, buf, size, offset);
    return (res == -1) ? -errno : res;
}

static int unionfs_release(const char *path, struct fuse_file_info *fi)
{
    (void) path;
    close(fi->fh);
    return 0;
}

/* --------------------------------------------------------------------------
 * FUSE: create — new files always go to upper_dir
 * -------------------------------------------------------------------------- */
static int unionfs_create(const char *path, mode_t mode,
                          struct fuse_file_info *fi)
{
    char upper_path[PATH_MAX];
    snprintf(upper_path, PATH_MAX, "%s%s", UNIONFS_DATA->upper_dir, path);
    ensure_dir_path(path);

    int fd = open(upper_path, fi->flags | O_CREAT, mode);
    if (fd == -1) return -errno;
    fi->fh = fd;
    return 0;
}

/* --------------------------------------------------------------------------
 * FUSE: unlink — physical delete for upper files; whiteout for lower files
 * -------------------------------------------------------------------------- */
static int unionfs_unlink(const char *path)
{
    char resolved[PATH_MAX];
    int ret = resolve_path(path, resolved);
    if (ret != 0) return ret;

    if (strncmp(resolved, UNIONFS_DATA->upper_dir,
                strlen(UNIONFS_DATA->upper_dir)) == 0) {
        /* File is in upper_dir — just delete it */
        if (unlink(resolved) == -1) return -errno;
    } else {
        /* File is in lower_dir — create a whiteout marker in upper_dir */
        char wh_path[PATH_MAX];
        get_whiteout_path(path, wh_path);
        ensure_dir_path(path);
        int fd = open(wh_path, O_CREAT | O_WRONLY, 0644);
        if (fd == -1) return -errno;
        close(fd);
    }
    return 0;
}

/* --------------------------------------------------------------------------
 * FUSE: mkdir — always created in upper_dir
 * -------------------------------------------------------------------------- */
static int unionfs_mkdir(const char *path, mode_t mode)
{
    char upper_path[PATH_MAX];
    snprintf(upper_path, PATH_MAX, "%s%s", UNIONFS_DATA->upper_dir, path);
    if (mkdir(upper_path, mode) == -1) return -errno;
    return 0;
}

/* --------------------------------------------------------------------------
 * FUSE: rmdir
 *
 * If the directory physically exists in upper_dir, remove it there.
 * If it exists only in lower_dir, create a whiteout directory marker
 * (.wh.<dirname>) in upper_dir so it is hidden from the merged view.
 * -------------------------------------------------------------------------- */
static int unionfs_rmdir(const char *path)
{
    char upper_path[PATH_MAX];
    snprintf(upper_path, PATH_MAX, "%s%s", UNIONFS_DATA->upper_dir, path);

    if (access(upper_path, F_OK) == 0) {
        /* Directory is in upper_dir — remove it physically */
        if (rmdir(upper_path) == -1) return -errno;
    } else {
        /* Directory lives only in lower_dir — create a whiteout marker */
        char wh_path[PATH_MAX];
        get_whiteout_path(path, wh_path);

        /* Ensure the parent path exists in upper_dir */
        ensure_dir_path(path);

        /* The whiteout marker for a directory is an empty regular file */
        int fd = open(wh_path, O_CREAT | O_WRONLY, 0644);
        if (fd == -1) return -errno;
        close(fd);
    }
    return 0;
}

/* --------------------------------------------------------------------------
 * FUSE operation table
 * -------------------------------------------------------------------------- */
static struct fuse_operations unionfs_oper = {
    .getattr  = unionfs_getattr,
    .readdir  = unionfs_readdir,
    .open     = unionfs_open,
    .read     = unionfs_read,
    .write    = unionfs_write,
    .release  = unionfs_release,
    .create   = unionfs_create,
    .unlink   = unionfs_unlink,
    .mkdir    = unionfs_mkdir,
    .rmdir    = unionfs_rmdir,
};

/* --------------------------------------------------------------------------
 * main
 * Usage: ./mini_unionfs <lower_dir> <upper_dir> <mount_point>
 * -------------------------------------------------------------------------- */
int main(int argc, char *argv[])
{
    if (argc < 4) {
        fprintf(stderr, "Usage: %s <lower_dir> <upper_dir> <mount_point>\n",
                argv[0]);
        return 1;
    }

    struct mini_unionfs_state *state =
        malloc(sizeof(struct mini_unionfs_state));
    if (!state) { perror("malloc"); return 1; }

    state->lower_dir = realpath(argv[1], NULL);
    state->upper_dir = realpath(argv[2], NULL);

    if (!state->lower_dir || !state->upper_dir) {
        fprintf(stderr, "Error: could not resolve lower/upper directories.\n");
        return 1;
    }

    /* Pass mount_point as the only FUSE argument; run in foreground */
    char *fuse_argv[] = { argv[0], "-f", argv[3], NULL };
    return fuse_main(3, fuse_argv, &unionfs_oper, state);
}