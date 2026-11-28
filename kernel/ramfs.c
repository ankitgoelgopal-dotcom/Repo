/* In-memory filesystem (RAM disk). File data lives in physical page frames, directories are linked lists. */
#include "kernel.h"
#include "mm.h"
#include "mem.h"
#include "vfs.h"
#include "os_abi.h"
#include "rtc.h"

struct rn;
struct rkid { char *name; struct rn *n; struct rkid *next; };
struct rn {
    struct vnode vn;                         /* must be first */
    uint64_t mtime, size, ncap; uint8_t **pg;
    struct rkid *kids, *tail;
};
#define RN(v) ((struct rn *)(v))
static uint64_t used_pages;
#define MAX_PAGES 12288                      /* 48 MiB quota */

static uint64_t now(void) { return rtc_unix_time(); }
static char *dup(const char *s) { size_t n = kstrlen(s) + 1; char *d = kmalloc(n); if (d) memcpy(d, s, n); return d; }

static struct rn *rn_new(uint32_t type) {
    struct rn *n = kmalloc(sizeof *n); if (!n) return 0;
    memset(n, 0, sizeof *n); extern const struct fs_ops ramfs_ops;
    n->vn.ops = &ramfs_ops; n->vn.type = type; n->vn.refs = 1; n->mtime = now();
    return n;
}
static int r_lookup(struct vnode *d, const char *name, struct vnode **out) {
    for (struct rkid *k = RN(d)->kids; k; k = k->next) if (!kstrncmp(k->name, name, VFS_NAME_MAX + 1) && kstrlen(k->name) == kstrlen(name)) { *out = vfs_get(&k->n->vn); return 0; }
    return -QAR_ENOENT;
}
static int r_create(struct vnode *d, const char *name, uint32_t type, struct vnode **out) {
    struct vnode *ex; if (r_lookup(d, name, &ex) == 0) { vfs_put(ex); return -QAR_EEXIST; }
    struct rn *n = rn_new(type); struct rkid *k = kmalloc(sizeof *k); char *nm = dup(name);
    if (!n || !k || !nm) { kfree(n); kfree(k); kfree(nm); return -QAR_ENOMEM; }
    k->name = nm; k->n = n; k->next = 0;
    if (RN(d)->tail) RN(d)->tail->next = k; else RN(d)->kids = k;
    RN(d)->tail = k; RN(d)->mtime = now();
    *out = vfs_get(&n->vn); return 0;
}
static int ensure_pages(struct rn *n, uint64_t pages) {
    if (pages > n->ncap) {
        uint64_t cap = n->ncap ? n->ncap : 4; while (cap < pages) cap *= 2;
        uint8_t **np = kmalloc(cap * sizeof *np); if (!np) return -QAR_ENOMEM;
        memset(np, 0, cap * sizeof *np); if (n->pg) { memcpy(np, n->pg, n->ncap * sizeof *np); kfree(n->pg); }
        n->pg = np; n->ncap = cap;
    }
    for (uint64_t i = 0; i < pages; i++) if (!n->pg[i]) {
        if (used_pages >= MAX_PAGES) return -QAR_ENOSPC;
        uint64_t f = pmm_alloc(); if (!f) return -QAR_ENOSPC;
        n->pg[i] = (uint8_t *)f; used_pages++;
    }
    return 0;
}
static int r_read(struct vnode *v, uint64_t off, void *buf, size_t len) {
    struct rn *n = RN(v); if (off >= n->size) return 0;
    if (len > n->size - off) len = n->size - off;
    size_t done = 0;
    while (done < len) {
        uint64_t p = (off + done) / PAGE, po = (off + done) % PAGE; size_t k = PAGE - po; if (k > len - done) k = len - done;
        memcpy((uint8_t *)buf + done, n->pg[p] + po, k); done += k;
    }
    return (int)done;
}
static int r_write(struct vnode *v, uint64_t off, const void *buf, size_t len) {
    struct rn *n = RN(v); if (off + len < off) return -QAR_EINVAL;
    uint64_t pages = (off + len + PAGE - 1) / PAGE, have = (n->size + PAGE - 1) / PAGE;
    int rc = ensure_pages(n, pages);
    if (rc) {                                           /* out of space: write what fits */
        uint64_t got = 0; while (got < n->ncap && n->pg && n->pg[got]) got++;
        if (got * PAGE <= off) return rc;
        len = got * PAGE - off;
    }
    (void)have; size_t done = 0;
    while (done < len) {
        uint64_t p = (off + done) / PAGE, po = (off + done) % PAGE; size_t k = PAGE - po; if (k > len - done) k = len - done;
        memcpy(n->pg[p] + po, (const uint8_t *)buf + done, k); done += k;
    }
    if (off + done > n->size) n->size = off + done;
    n->mtime = now(); return (int)done;
}
static int r_truncate(struct vnode *v, uint64_t size) {
    struct rn *n = RN(v);
    if (size > n->size) { int rc = ensure_pages(n, (size + PAGE - 1) / PAGE); if (rc) return rc; }
    else {
        uint64_t keep = (size + PAGE - 1) / PAGE;
        for (uint64_t i = keep; i < n->ncap && n->pg; i++) if (n->pg[i]) { pmm_free((uint64_t)n->pg[i]); n->pg[i] = 0; used_pages--; }
        if (size % PAGE && n->pg && n->pg[size / PAGE]) memset(n->pg[size / PAGE] + size % PAGE, 0, PAGE - size % PAGE);   /* later growth must read zeros */
    }
    n->size = size; n->mtime = now(); return 0;
}
static int r_readdir(struct vnode *d, uint32_t idx, struct vdirent *out) {
    struct rkid *k = RN(d)->kids; while (k && idx--) k = k->next;
    if (!k) return 1;
    size_t l = kstrlen(k->name); memcpy(out->name, k->name, l + 1); out->type = k->n->vn.type; out->size = k->n->size; return 0;
}
static struct rkid **find_kid(struct rn *d, const char *name) {
    for (struct rkid **pp = &d->kids; *pp; pp = &(*pp)->next) if (kstrlen((*pp)->name) == kstrlen(name) && !kstrncmp((*pp)->name, name, VFS_NAME_MAX + 1)) return pp;
    return 0;
}
static void fix_tail(struct rn *d) { d->tail = d->kids; while (d->tail && d->tail->next) d->tail = d->tail->next; }
static int r_unlink(struct vnode *d, const char *name, int want_dir) {
    struct rkid **pp = find_kid(RN(d), name); if (!pp) return -QAR_ENOENT;
    struct rkid *k = *pp; struct rn *n = k->n;
    if (n->vn.type == VT_DIR) { if (!want_dir) return -QAR_EISDIR; if (n->kids) return -QAR_ENOTEMPTY; }
    else if (want_dir) return -QAR_ENOTDIR;
    *pp = k->next; fix_tail(RN(d)); RN(d)->mtime = now();
    kfree(k->name); kfree(k); vfs_put(&n->vn); return 0;
}
static int r_rename(struct vnode *od, const char *on, struct vnode *nd, const char *nn) {
    struct rkid **pp = find_kid(RN(od), on); if (!pp) return -QAR_ENOENT;
    struct rkid *k = *pp; struct rn *n = k->n;
    for (struct vnode *a = nd; a; a = 0) if (a == &n->vn) return -QAR_EINVAL;          /* directory into itself */
    struct rkid **tp = find_kid(RN(nd), nn);
    if (tp) {
        struct rn *t = (*tp)->n; if (t == n) return 0;
        if (t->vn.type != n->vn.type) return t->vn.type == VT_DIR ? -QAR_EISDIR : -QAR_ENOTDIR;
        int rc = r_unlink(nd, nn, t->vn.type == VT_DIR); if (rc) return rc;
        pp = find_kid(RN(od), on); k = *pp;
    }
    char *nm = dup(nn); if (!nm) return -QAR_ENOMEM;
    *pp = k->next; fix_tail(RN(od));
    kfree(k->name); k->name = nm; k->next = 0;
    if (RN(nd)->tail) RN(nd)->tail->next = k; else RN(nd)->kids = k;
    RN(nd)->tail = k; RN(od)->mtime = RN(nd)->mtime = now(); return 0;
}
static int r_stat(struct vnode *v, struct vstat *st) { st->type = v->type; st->mode = v->type == VT_DIR ? 0755 : 0644; st->size = RN(v)->size; st->mtime = RN(v)->mtime; return 0; }
static int r_sync(struct vnode *v) { (void)v; return 0; }
static int r_statfs(struct vnode *v, uint64_t *t, uint64_t *f) { (void)v; *t = (uint64_t)MAX_PAGES * PAGE; *f = (uint64_t)(MAX_PAGES - used_pages) * PAGE; return 0; }
static void r_release(struct vnode *v) {
    struct rn *n = RN(v);
    for (uint64_t i = 0; i < n->ncap && n->pg; i++) if (n->pg[i]) { pmm_free((uint64_t)n->pg[i]); used_pages--; }
    kfree(n->pg); kfree(n);
}
const struct fs_ops ramfs_ops = { r_lookup, r_create, r_read, r_write, r_truncate, r_readdir, r_unlink, r_rename, r_stat, r_sync, r_statfs, r_release };
struct vnode *ramfs_new_root(void) { struct rn *n = rn_new(VT_DIR); return n ? &n->vn : 0; }
