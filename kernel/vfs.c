/* Virtual file system: mount table, path resolution, per-app permission rules, file descriptors and the file system calls. */
#include "kernel.h"
#include "mm.h"
#include "mem.h"
#include "sched.h"
#include "vfs.h"
#include "os_abi.h"

static struct { char path[VFS_PATH_MAX]; struct vnode *root; } mounts[8];
static int nmounts;
static struct vnode *rootfs;

struct vnode *vfs_get(struct vnode *v) { v->refs++; return v; }
void vfs_put(struct vnode *v) { if (v && --v->refs == 0 && v->ops->release) v->ops->release(v); }

/* ------------------------------------------------------------------ path handling */
/* Absolute and normalised ("." and ".." resolved textually; there are no symlinks). Relative paths start at the app's home. */
static int normalize(const char *in, const char *home, char *out) {
    char tmp[VFS_PATH_MAX * 2]; size_t il = kstrlen(in);
    if (il == 0) return -QAR_EINVAL;
    if (il >= VFS_PATH_MAX) return -QAR_ENAMETOOLONG;
    if (in[0] == '/') memcpy(tmp, in, il + 1);
    else { size_t hl = kstrlen(home); memcpy(tmp, home, hl); tmp[hl] = '/'; memcpy(tmp + hl + 1, in, il + 1); }
    size_t o = 0; out[0] = 0; const char *p = tmp;
    while (*p) {
        while (*p == '/') p++;
        const char *s = p; while (*p && *p != '/') p++;
        size_t l = (size_t)(p - s);
        if (l == 0 || (l == 1 && s[0] == '.')) continue;
        if (l == 2 && s[0] == '.' && s[1] == '.') { while (o > 0 && out[o - 1] != '/') o--; if (o > 0) o--; out[o] = 0; continue; }
        if (l > VFS_NAME_MAX || o + 1 + l >= VFS_PATH_MAX) return -QAR_ENAMETOOLONG;
        out[o++] = '/'; memcpy(out + o, s, l); o += l; out[o] = 0;
    }
    if (o == 0) { out[0] = '/'; out[1] = 0; }
    return 0;
}
static int eq(const char *a, const char *b) { return kstrlen(a) == kstrlen(b) && !kstrncmp(a, b, VFS_PATH_MAX); }
static int has_prefix(const char *p, const char *pre) { size_t n = kstrlen(pre); return !kstrncmp(p, pre, n) && (p[n] == 0 || p[n] == '/'); }
static void own_path(const char *app, char *out) { memcpy(out, "/data/", 6); size_t i = 0; while (app[i] && i < 31) { out[6 + i] = app[i]; i++; } out[6 + i] = 0; }

/* Rules: /data/<app> is private to that app, /tmp is shared scratch, everything else is read-only for apps. */
static int allowed(const char *norm, int write, const char *app, uint32_t caps) {
    if (caps & CAP_FSALL) return 1;
    char own[VFS_PATH_MAX]; own_path(app, own);
    if (has_prefix(norm, "/data")) {
        if (norm[5] == 0) return !write;
        if (has_prefix(norm, own)) return !write || norm[kstrlen(own)] == '/';     /* writes only strictly inside the app's directory */
        return 0;
    }
    if (has_prefix(norm, "/tmp")) return !write || norm[4] == '/';
    return !write;
}

/* Resolves a normalised path. skip_last: stop at the parent and return the last component in leaf. */
static int walk(const char *norm, int skip_last, struct vnode **out, char *leaf) {
    struct vnode *cur = vfs_get(rootfs);
    if (norm[1] == 0) { if (skip_last) { vfs_put(cur); return -QAR_EINVAL; } *out = cur; return 0; }
    char cp[VFS_PATH_MAX]; size_t cpl = 0; cp[0] = 0;
    const char *p = norm;
    while (*p) {
        p++;
        const char *s = p; while (*p && *p != '/') p++;
        size_t l = (size_t)(p - s); char comp[VFS_NAME_MAX + 1]; memcpy(comp, s, l); comp[l] = 0;
        int last = (*p == 0);
        if (last && skip_last) { memcpy(leaf, comp, l + 1); *out = cur; return 0; }
        if (cur->type != VT_DIR) { vfs_put(cur); return -QAR_ENOTDIR; }
        struct vnode *next; int rc = cur->ops->lookup(cur, comp, &next); vfs_put(cur);
        if (rc) return rc;
        cp[cpl++] = '/'; memcpy(cp + cpl, comp, l + 1); cpl += l;
        for (int i = 0; i < nmounts; i++) if (eq(mounts[i].path, cp)) { vfs_put(next); next = vfs_get(mounts[i].root); break; }
        cur = next;
    }
    *out = cur; return 0;
}

/* ------------------------------------------------------------------ setup and kernel helpers */
int vfs_mkdir_kernel(const char *path) {
    char norm[VFS_PATH_MAX], leaf[VFS_NAME_MAX + 1]; struct vnode *d, *n;
    int rc = normalize(path, "/", norm); if (rc) return rc;
    if ((rc = walk(norm, 1, &d, leaf))) return rc;
    rc = d->ops->create(d, leaf, VT_DIR, &n); vfs_put(d);
    if (rc == 0) vfs_put(n);
    return rc == -QAR_EEXIST ? 0 : rc;
}
void vfs_init(void) {
    rootfs = ramfs_new_root();
    if (!rootfs) kpanic("vfs: no memory for the root file system");
    vfs_mkdir_kernel("/tmp"); vfs_mkdir_kernel("/data");
}
int vfs_mount(const char *path, struct vnode *root) {
    char norm[VFS_PATH_MAX]; struct vnode *d;
    if (nmounts >= 8 || normalize(path, "/", norm)) return -QAR_EINVAL;
    int rc = walk(norm, 0, &d, 0); if (rc) return rc;
    int isdir = d->type == VT_DIR; vfs_put(d); if (!isdir) return -QAR_ENOTDIR;
    memcpy(mounts[nmounts].path, norm, kstrlen(norm) + 1); mounts[nmounts].root = root; nmounts++;
    return 0;
}
void vfs_make_app_dir(const char *app) { char own[VFS_PATH_MAX]; own_path(app, own); vfs_mkdir_kernel(own); }

/* ------------------------------------------------------------------ per-process state */
struct file { struct vnode *vn; uint64_t off; uint32_t flags, dir_idx; };
struct vproc { struct file *fd[VFS_MAXFD]; char app[32]; };

static struct vproc *proc(void) {
    struct vproc *p = current_vfs();
    if (!p) { p = kmalloc(sizeof *p); if (!p) return 0; memset(p, 0, sizeof *p); const char *n = current_name(); for (int i = 0; i < 31 && n[i]; i++) p->app[i] = n[i]; current_vfs_set(p); }
    return p;
}
void vfs_proc_free(void *pp) {
    struct vproc *p = pp; if (!p) return;
    for (int i = 0; i < VFS_MAXFD; i++) if (p->fd[i]) { vfs_put(p->fd[i]->vn); kfree(p->fd[i]); }
    kfree(p);
}
static int ustr(uint64_t up, char *dst, int cap) {
    struct aspace *as = current_aspace();
    for (int i = 0; i < cap; i++) { if (!user_range_ok(as, up + i, 1, 0)) return -QAR_EFAULT; dst[i] = ((const char *)up)[i]; if (!dst[i]) return 0; }
    return -QAR_ENAMETOOLONG;
}
static struct file *getfd(struct vproc *p, uint64_t fd) { return fd < VFS_MAXFD ? p->fd[fd] : 0; }

/* user path -> normalised path with the access check applied */
static int upath(struct vproc *p, uint64_t up, int write, char *norm) {
    char raw[VFS_PATH_MAX], home[48]; int rc = ustr(up, raw, sizeof raw); if (rc) return rc;
    own_path(p->app, home);
    rc = normalize(raw, home, norm); if (rc) return rc;
    return allowed(norm, write, p->app, current_caps()) ? 0 : -QAR_EACCES;
}
static void fill_stat(const struct vstat *s, struct qar_stat *o) { o->type = s->type; o->mode = s->mode; o->size = s->size; o->mtime = s->mtime; }

long vfs_syscall(uint64_t n, uint64_t a, uint64_t b, uint64_t c, uint64_t d) {
    (void)d;
    if (!(current_caps() & CAP_FS)) return -QAR_EPERM;                  /* needs "storage" in the manifest */
    struct vproc *p = proc(); if (!p) return -QAR_ENOMEM;
    struct aspace *as = current_aspace(); char norm[VFS_PATH_MAX], leaf[VFS_NAME_MAX + 1]; int rc;
    switch (n) {
    case SYS_OPEN: {
        uint32_t fl = (uint32_t)b; int acc = fl & 3, wr = acc != QAR_O_RDONLY || (fl & (QAR_O_CREAT | QAR_O_TRUNC | QAR_O_APPEND));
        if ((rc = upath(p, a, wr, norm))) return rc;
        int slot = -1; for (int i = 3; i < VFS_MAXFD; i++) if (!p->fd[i]) { slot = i; break; }      /* 0,1,2 = console */
        if (slot < 0) return -QAR_EMFILE;
        struct vnode *vn; rc = walk(norm, 0, &vn, 0);
        if (rc == -QAR_ENOENT && (fl & QAR_O_CREAT)) {
            struct vnode *dir; if ((rc = walk(norm, 1, &dir, leaf))) return rc;
            if (dir->type != VT_DIR) { vfs_put(dir); return -QAR_ENOTDIR; }
            rc = dir->ops->create(dir, leaf, VT_FILE, &vn); vfs_put(dir);
        } else if (rc == 0 && (fl & QAR_O_CREAT) && (fl & QAR_O_EXCL)) { vfs_put(vn); return -QAR_EEXIST; }
        if (rc) return rc;
        if (vn->type == VT_DIR && wr) { vfs_put(vn); return -QAR_EISDIR; }
        if ((fl & QAR_O_DIRECTORY) && vn->type != VT_DIR) { vfs_put(vn); return -QAR_ENOTDIR; }
        if ((fl & QAR_O_TRUNC) && vn->type == VT_FILE && acc != QAR_O_RDONLY) { if ((rc = vn->ops->truncate(vn, 0))) { vfs_put(vn); return rc; } }
        struct file *f = kmalloc(sizeof *f); if (!f) { vfs_put(vn); return -QAR_ENOMEM; }
        f->vn = vn; f->off = 0; f->flags = fl; f->dir_idx = 0; p->fd[slot] = f; return slot; }
    case SYS_FCLOSE: { struct file *f = getfd(p, a); if (!f) return -QAR_EBADF; vfs_put(f->vn); kfree(f); p->fd[a] = 0; return 0; }
    case SYS_FREAD: {
        struct file *f = getfd(p, a); if (!f) return -QAR_EBADF;
        if (f->vn->type == VT_DIR) return -QAR_EISDIR;
        if ((f->flags & 3) == QAR_O_WRONLY) return -QAR_EBADF;
        if (c > (1u << 20)) c = 1u << 20;
        if (!user_range_ok(as, b, c, 1)) return -QAR_EFAULT;
        rc = f->vn->ops->read(f->vn, f->off, (void *)b, c); if (rc > 0) f->off += (uint64_t)rc; return rc; }
    case SYS_FWRITE: {
        struct file *f = getfd(p, a); if (!f) return -QAR_EBADF;
        if (f->vn->type == VT_DIR || (f->flags & 3) == QAR_O_RDONLY) return -QAR_EBADF;
        if (c > (1u << 20)) c = 1u << 20;
        if (!user_range_ok(as, b, c, 0)) return -QAR_EFAULT;
        if (f->flags & QAR_O_APPEND) { struct vstat st; if (f->vn->ops->stat(f->vn, &st) == 0) f->off = st.size; }
        rc = f->vn->ops->write(f->vn, f->off, (const void *)b, c); if (rc > 0) f->off += (uint64_t)rc; return rc; }
    case SYS_LSEEK: {
        struct file *f = getfd(p, a); if (!f) return -QAR_EBADF;
        int64_t base = 0, off = (int64_t)b;
        if (c == QAR_SEEK_CUR) base = (int64_t)f->off;
        else if (c == QAR_SEEK_END) { struct vstat st; f->vn->ops->stat(f->vn, &st); base = (int64_t)st.size; }
        else if (c != QAR_SEEK_SET) return -QAR_EINVAL;
        if (base + off < 0) return -QAR_EINVAL;
        f->off = (uint64_t)(base + off); return (long)f->off; }
    case SYS_STAT: {
        if ((rc = upath(p, a, 0, norm))) return rc;
        if (!user_range_ok(as, b, sizeof(struct qar_stat), 1)) return -QAR_EFAULT;
        struct vnode *vn; if ((rc = walk(norm, 0, &vn, 0))) return rc;
        struct vstat st; rc = vn->ops->stat(vn, &st); vfs_put(vn); if (rc) return rc;
        fill_stat(&st, (struct qar_stat *)b); return 0; }
    case SYS_FSTAT: {
        struct file *f = getfd(p, a); if (!f) return -QAR_EBADF;
        if (!user_range_ok(as, b, sizeof(struct qar_stat), 1)) return -QAR_EFAULT;
        struct vstat st; if ((rc = f->vn->ops->stat(f->vn, &st))) return rc;
        fill_stat(&st, (struct qar_stat *)b); return 0; }
    case SYS_READDIR: {
        struct file *f = getfd(p, a); if (!f) return -QAR_EBADF;
        if (f->vn->type != VT_DIR) return -QAR_ENOTDIR;
        if (!user_range_ok(as, b, sizeof(struct qar_dirent), 1)) return -QAR_EFAULT;
        struct vdirent e; rc = f->vn->ops->readdir(f->vn, f->dir_idx, &e); if (rc < 0) return rc; if (rc == 1) return 0;
        f->dir_idx++; struct qar_dirent *o = (struct qar_dirent *)b; memset(o, 0, sizeof *o);
        o->type = e.type; o->size = e.size; memcpy(o->name, e.name, kstrlen(e.name) + 1); return 1; }
    case SYS_MKDIR: case SYS_UNLINK: case SYS_RMDIR: {
        if ((rc = upath(p, a, 1, norm))) return rc;
        struct vnode *dir; if ((rc = walk(norm, 1, &dir, leaf))) return rc;
        if (dir->type != VT_DIR) { vfs_put(dir); return -QAR_ENOTDIR; }
        if (n == SYS_MKDIR) { struct vnode *nv; rc = dir->ops->create(dir, leaf, VT_DIR, &nv); if (rc == 0) vfs_put(nv); }
        else rc = dir->ops->unlink(dir, leaf, n == SYS_RMDIR);
        vfs_put(dir); return rc; }
    case SYS_RENAME: {
        char norm2[VFS_PATH_MAX], leaf2[VFS_NAME_MAX + 1];
        if ((rc = upath(p, a, 1, norm)) || (rc = upath(p, b, 1, norm2))) return rc;
        if (eq(norm, norm2)) return 0;
        struct vnode *od, *nd;
        if ((rc = walk(norm, 1, &od, leaf))) return rc;
        if ((rc = walk(norm2, 1, &nd, leaf2))) { vfs_put(od); return rc; }
        if (od->type != VT_DIR || nd->type != VT_DIR) rc = -QAR_ENOTDIR;
        else if (od->ops != nd->ops) rc = -QAR_EXDEV;
        else if (has_prefix(norm2, norm)) rc = -QAR_EINVAL;              /* a directory cannot move into itself */
        else rc = od->ops->rename(od, leaf, nd, leaf2);
        vfs_put(od); vfs_put(nd); return rc; }
    case SYS_FTRUNCATE: {
        struct file *f = getfd(p, a); if (!f) return -QAR_EBADF;
        if (f->vn->type != VT_FILE || (f->flags & 3) == QAR_O_RDONLY) return -QAR_EBADF;
        return f->vn->ops->truncate(f->vn, b); }
    case SYS_FSYNC: { struct file *f = getfd(p, a); if (!f) return -QAR_EBADF; return f->vn->ops->sync(f->vn); }
    case SYS_STATFS: {
        if ((rc = upath(p, a, 0, norm))) return rc;
        if (!user_range_ok(as, b, sizeof(struct qar_statfs), 1)) return -QAR_EFAULT;
        struct vnode *vn; if ((rc = walk(norm, 0, &vn, 0))) return rc;
        uint64_t t = 0, f = 0; rc = vn->ops->statfs(vn, &t, &f); vfs_put(vn); if (rc) return rc;
        ((struct qar_statfs *)b)->total = t; ((struct qar_statfs *)b)->free = f; return 0; }
    }
    return -QAR_ENOSYS;
}
