#ifndef QAR_VFS_H
#define QAR_VFS_H
#include <stdint.h>
#include <stddef.h>
#define VFS_PATH_MAX 512
#define VFS_NAME_MAX 255
#define VFS_MAXFD 32
#define VT_FILE 1
#define VT_DIR 2

struct vnode;
struct vstat { uint32_t type, mode; uint64_t size, mtime; };
struct vdirent { char name[VFS_NAME_MAX + 1]; uint32_t type; uint64_t size; };

/* A filesystem driver fills this in. All names are single path components (no '/'). Errors are -errno. */
struct fs_ops {
    int (*lookup)(struct vnode *dir, const char *name, struct vnode **out);              /* takes a reference for the caller */
    int (*create)(struct vnode *dir, const char *name, uint32_t type, struct vnode **out);
    int (*read)(struct vnode *n, uint64_t off, void *buf, size_t len);                    /* bytes read, 0 = end of file */
    int (*write)(struct vnode *n, uint64_t off, const void *buf, size_t len);             /* bytes written */
    int (*truncate)(struct vnode *n, uint64_t size);
    int (*readdir)(struct vnode *dir, uint32_t index, struct vdirent *out);               /* 0 = entry, 1 = end */
    int (*unlink)(struct vnode *dir, const char *name, int want_dir);                     /* file, or empty directory */
    int (*rename)(struct vnode *odir, const char *oname, struct vnode *ndir, const char *nname);
    int (*stat)(struct vnode *n, struct vstat *st);
    int (*sync)(struct vnode *n);
    int (*statfs)(struct vnode *n, uint64_t *total_bytes, uint64_t *free_bytes);
    void (*release)(struct vnode *n);                                                     /* last reference dropped */
};
struct vnode { const struct fs_ops *ops; uint32_t type; int refs; void *priv; };

struct vnode *vfs_get(struct vnode *v);
void vfs_put(struct vnode *v);

void vfs_init(void);                                       /* in-memory root with /tmp and /data */
int  vfs_mount(const char *path, struct vnode *root);      /* path must be an existing directory */
int  vfs_mkdir_kernel(const char *path);                   /* no permission checks (kernel use) */
void vfs_make_app_dir(const char *app_name);               /* /data/<app> for apps with storage rights */
struct vnode *ramfs_new_root(void);
struct vnode *fat32_mount(void);                           /* FAT32 on the primary ATA disk (whole disk or first FAT32 MBR partition); NULL if none */
void vfs_proc_free(void *proc);                            /* close every file of an exiting process */
long vfs_syscall(uint64_t n, uint64_t a, uint64_t b, uint64_t c, uint64_t d);
#endif
