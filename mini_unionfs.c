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

struct mini_unionfs_state {
    char *lower_dir;
    char *upper_dir;
};

#define UNIONFS_DATA ((struct mini_unionfs_state *) fuse_get_context()->private_data)

// Helper: Ensure parent directories exist in upper_dir for CoW or file creation
void ensure_dir_path(const char *path) {
    char tmp[PATH_MAX];
    char *p = NULL;
    size_t len;

    snprintf(tmp, sizeof(tmp), "%s%s", UNIONFS_DATA->upper_dir, path);
    len = strlen(tmp);
    if (tmp[len - 1] == '/') tmp[len - 1] = 0;
    
    for (p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = 0;
            mkdir(tmp, 0755);
            *p = '/';
        }
    }
}

void get_whiteout_path(const char *path, char *wh_path) {
    char temp[PATH_MAX];
    strcpy(temp, path);
    char *base = strrchr(temp, '/');
    if (base) {
        *base = '\0';
        base++;
        snprintf(wh_path, PATH_MAX, "%s%s/.wh.%s", UNIONFS_DATA->upper_dir, temp, base);
    } else {
        snprintf(wh_path, PATH_MAX, "%s/.wh.%s", UNIONFS_DATA->upper_dir, path);
    }
}

int resolve_path(const char *path, char *resolved_path) {
    char wh_path[PATH_MAX], upper_path[PATH_MAX], lower_path[PATH_MAX];

    get_whiteout_path(path, wh_path);
    if (access(wh_path, F_OK) == 0) return -ENOENT;

    snprintf(upper_path, PATH_MAX, "%s%s", UNIONFS_DATA->upper_dir, path);
    if (access(upper_path, F_OK) == 0) {
        strcpy(resolved_path, upper_path);
        return 0;
    }

    snprintf(lower_path, PATH_MAX, "%s%s", UNIONFS_DATA->lower_dir, path);
    if (access(lower_path, F_OK) == 0) {
        strcpy(resolved_path, lower_path);
        return 0;
    }

    return -ENOENT;
}

static int unionfs_getattr(const char *path, struct stat *stbuf, struct fuse_file_info *fi) {
    (void) fi;
    char resolved_path[PATH_MAX];
    if (resolve_path(path, resolved_path) != 0) return -ENOENT;
    if (lstat(resolved_path, stbuf) == -1) return -errno;
    return 0;
}

static int unionfs_readdir(const char *path, void *buf, fuse_fill_dir_t filler,
                           off_t offset, struct fuse_file_info *fi, enum fuse_readdir_flags flags) {
    (void) offset; (void) fi; (void) flags;
    char dir_path[PATH_MAX];
    char *dirs[] = {UNIONFS_DATA->upper_dir, UNIONFS_DATA->lower_dir};

    for (int i = 0; i < 2; i++) {
        snprintf(dir_path, PATH_MAX, "%s%s", dirs[i], path);
        DIR *dp = opendir(dir_path);
        if (dp == NULL) continue;

        struct dirent *de;
        while ((de = readdir(dp)) != NULL) {
            char wh_check[PATH_MAX];
            snprintf(wh_check, PATH_MAX, "%s%s/.wh.%s", UNIONFS_DATA->upper_dir, 
                     (strcmp(path, "/") == 0) ? "" : path, de->d_name);
            
            if (access(wh_check, F_OK) == 0) continue;
            if (strncmp(de->d_name, ".wh.", 4) == 0) continue;
            
            filler(buf, de->d_name, NULL, 0, 0);
        }
        closedir(dp);
    }
    return 0;
}

static int unionfs_open(const char *path, struct fuse_file_info *fi) {
    char resolved_path[PATH_MAX];
    if (resolve_path(path, resolved_path) != 0) return -ENOENT;

    if ((fi->flags & (O_WRONLY | O_RDWR))) {
        if (strncmp(resolved_path, UNIONFS_DATA->lower_dir, strlen(UNIONFS_DATA->lower_dir)) == 0) {
            char upper_path[PATH_MAX];
            snprintf(upper_path, PATH_MAX, "%s%s", UNIONFS_DATA->upper_dir, path);
            ensure_dir_path(path);

            int fd_old = open(resolved_path, O_RDONLY);
            int fd_new = open(upper_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (fd_old >= 0 && fd_new >= 0) {
                char buf[4096];
                ssize_t bytes;
                while ((bytes = read(fd_old, buf, sizeof(buf))) > 0) write(fd_new, buf, bytes);
            }
            if (fd_old >= 0) close(fd_old);
            if (fd_new >= 0) close(fd_new);
            strcpy(resolved_path, upper_path);
        }
    }

    int fd = open(resolved_path, fi->flags);
    if (fd == -1) return -errno;
    fi->fh = fd;
    return 0;
}

static int unionfs_read(const char *path, char *buf, size_t size, off_t offset, struct fuse_file_info *fi) {
    (void) path;
    int res = pread(fi->fh, buf, size, offset);
    return (res == -1) ? -errno : res;
}

static int unionfs_write(const char *path, const char *buf, size_t size, off_t offset, struct fuse_file_info *fi) {
    (void) path;
    int res = pwrite(fi->fh, buf, size, offset);
    return (res == -1) ? -errno : res;
}

static int unionfs_unlink(const char *path) {
    char resolved_path[PATH_MAX];
    if (resolve_path(path, resolved_path) != 0) return -ENOENT;

    if (strncmp(resolved_path, UNIONFS_DATA->upper_dir, strlen(UNIONFS_DATA->upper_dir)) == 0) {
        if (unlink(resolved_path) == -1) return -errno;
    } else {
        char wh_path[PATH_MAX];
        get_whiteout_path(path, wh_path);
        int fd = open(wh_path, O_CREAT | O_WRONLY, 0644);
        if (fd != -1) close(fd);
    }
    return 0;
}

static int unionfs_mkdir(const char *path, mode_t mode) {
    char upper_path[PATH_MAX];
    snprintf(upper_path, PATH_MAX, "%s%s", UNIONFS_DATA->upper_dir, path);
    if (mkdir(upper_path, mode) == -1) return -errno;
    return 0;
}

static int unionfs_create(const char *path, mode_t mode, struct fuse_file_info *fi) {
    char upper_path[PATH_MAX];
    snprintf(upper_path, PATH_MAX, "%s%s", UNIONFS_DATA->upper_dir, path);
    ensure_dir_path(path);
    int fd = open(upper_path, fi->flags, mode);
    if (fd == -1) return -errno;
    fi->fh = fd;
    return 0;
}

static int unionfs_release(const char *path, struct fuse_file_info *fi) {
    (void) path;
    close(fi->fh);
    return 0;
}

static struct fuse_operations unionfs_oper = {
    .getattr = unionfs_getattr,
    .readdir = unionfs_readdir,
    .open    = unionfs_open,
    .read    = unionfs_read,
    .write   = unionfs_write,
    .unlink  = unionfs_unlink,
    .mkdir   = unionfs_mkdir,
    .create  = unionfs_create,
    .release = unionfs_release,
};

int main(int argc, char *argv[]) {
    if (argc < 4) {
        fprintf(stderr, "Usage: %s <lower_dir> <upper_dir> <mount_point>\n", argv[0]);
        return 1;
    }
    struct mini_unionfs_state *state = malloc(sizeof(struct mini_unionfs_state));
    state->lower_dir = realpath(argv[1], NULL);
    state->upper_dir = realpath(argv[2], NULL);

    char *fuse_argv[] = {argv[0], "-f", argv[3], NULL};
    return fuse_main(3, fuse_argv, &unionfs_oper, state);
}
