# Mini-UnionFS Design Document

## 1. Overview

Mini-UnionFS is a userspace Union File System implemented using FUSE (Filesystem in Userspace). It presents two underlying directories — a read-only `lower_dir` (analogous to a Docker base image layer) and a read-write `upper_dir` (analogous to a container's writable layer) — as a single unified virtual filesystem mounted at a chosen mount point.

The design closely mirrors the semantics of Linux's OverlayFS, implementing Copy-on-Write (CoW) for transparent modification of lower-layer files and whiteout markers for deletions.

---

## 2. Architecture

### 2.1 Global State

A single `mini_unionfs_state` struct is allocated at startup and passed to FUSE as `private_data`. It holds absolute, canonicalized paths (via `realpath()`) for both the lower and upper directories. All FUSE callbacks access this via the `UNIONFS_DATA` macro:

```c
struct mini_unionfs_state {
    char *lower_dir;   // read-only base layer
    char *upper_dir;   // read-write container layer
};
#define UNIONFS_DATA ((struct mini_unionfs_state *) fuse_get_context()->private_data)
```

Using `realpath()` at startup ensures all path arithmetic is consistent regardless of how the user specified the directories.

### 2.2 Layer Precedence

All path lookups follow a strict three-step resolution order enforced by `resolve_path()`:

1. **Whiteout check** — if `<upper_dir>/<parent>/.wh.<filename>` exists, the file is considered deleted; return `ENOENT`.
2. **Upper layer** — if `<upper_dir>/<path>` exists, use it. This handles both files that were created new in the upper layer and files that were copied up via CoW.
3. **Lower layer** — if `<lower_dir>/<path>` exists, use it (read-only source of truth).
4. **Not found** — return `ENOENT`.

---

## 3. Core Data Structures

### 3.1 `mini_unionfs_state`
Described above. Lifetime: heap-allocated at `main()`, never freed (lives for the duration of the mount).

### 3.2 `seen_set_t` (used in `readdir`)
A stack-allocated structure used to deduplicate directory entries when merging the upper and lower directory listings:

```c
typedef struct {
    char names[MAX_SEEN][NAME_BUF];  // fixed array of seen filenames
    int  count;
} seen_set_t;
```

`readdir` iterates upper first, then lower. For each entry, it checks this set before calling `filler()`. This ensures that if a file exists in both layers, only the upper-layer version appears — which is the correct union semantics.

The structure is heap-allocated per `readdir` call and freed before return to avoid stack overflow on large directories.

---

## 4. Key Operations

### 4.1 Copy-on-Write (`unionfs_open`)

When a file is opened with `O_WRONLY` or `O_RDWR` and `resolve_path` finds it in `lower_dir`, CoW is triggered:

1. `ensure_dir_path()` creates the necessary intermediate directories in `upper_dir`.
2. The file is copied byte-for-byte from `lower_dir` to `upper_dir` using a 64 KB buffer.
3. The write is then performed on the `upper_dir` copy.
4. The original `lower_dir` file is never modified.

This is transparent to the caller — they receive a valid file descriptor pointing at the `upper_dir` copy.

### 4.2 Whiteout (`unionfs_unlink`, `unionfs_rmdir`)

When a file or directory is deleted:

- **Upper layer target**: physically `unlink()`/`rmdir()` it — no whiteout needed.
- **Lower layer target**: create an empty regular file named `.wh.<filename>` in the corresponding `upper_dir` location. This marker signals to all future lookups and directory listings that the file is logically deleted.

`readdir` filters both `.wh.*` marker files themselves (so they are invisible to users) and any entry whose corresponding whiteout marker exists.

### 4.3 Directory Creation and Ensuring Paths (`ensure_dir_path`)

`ensure_dir_path(path)` walks the virtual path component by component and calls `mkdir()` on each intermediate directory within `upper_dir`. It stops before the final component, which is the file or directory being created — not a directory itself. This correctly handles arbitrarily deep paths like `/a/b/c/file.txt`.

---

## 5. Edge Cases and Handling

| Edge Case | Handling |
|---|---|
| Same filename in both layers (`readdir`) | `seen_set_t` deduplication; upper layer wins |
| Deleting a lower-layer file | Whiteout marker `.wh.<name>` created in upper |
| Deleting a lower-layer directory | Whiteout marker file created (same mechanism as file) |
| Writing to a lower-layer file | CoW: file copied to upper, write applied there |
| Creating a new file | Always created directly in `upper_dir` |
| Accessing a whited-out file directly (e.g. `stat`, `open`) | `resolve_path` returns `ENOENT` before any I/O |
| Nested paths during CoW or create | `ensure_dir_path` creates missing intermediate dirs in upper |
| Root-level files in whiteout path construction | Special case in `get_whiteout_path` handles `/filename` correctly |
| `realpath()` failure at startup | Checked in `main()`; program exits with error message |

---

## 6. Limitations

- **No `rename` support**: Moving files across the union is not implemented. This is outside the scope of the basic POSIX requirements in the spec.
- **No `truncate` / `utimens` CoW**: If a tool modifies file metadata without using `open()` (e.g. `touch` via `utimens`), CoW is not triggered. Attribute changes to lower-layer files will fail with a permission error rather than copying up.
- **`seen_set_t` is bounded**: The deduplication set supports up to 4096 entries per directory. Directories with more entries than this may show duplicates from the lower layer.
- **No hardlink or symlink support**: `link()` and `symlink()` are not implemented.
- **Single lower layer**: The implementation supports exactly one `lower_dir` and one `upper_dir`. Stacking three or more layers is not supported.