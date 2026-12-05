/* FAT32 driver (struct fs_ops) on top of the ATA PIO driver.
 * Long file names (UTF-8 <-> UTF-16), case-insensitive lookup, directories, write-through (every operation is on the disk
 * when it returns), FSInfo kept up to date. Kernel syscalls run with interrupts off, so there are no locks. */
#include "kernel.h"
#include "mm.h"
#include "mem.h"
#include "vfs.h"
#include "ata.h"
#include "os_abi.h"
#include "rtc.h"

#define EOC 0x0FFFFFFFu
#define A_RO 0x01
#define A_VOL 0x08
#define A_DIR 0x10
#define A_ARC 0x20
#define A_LFN 0x0F

static struct {
    int ok; uint32_t part, spc, rsvd, nfats, fatsz, root, nclus, dstart, fsinfo, free_cnt, hint, cs;
} F;

static inline uint16_t R16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static inline uint32_t R32(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
static inline void W16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static inline void W32(uint8_t *p, uint32_t v) { W16(p, v); W16(p + 2, v >> 16); }

/* ---------------------------------------------------------------- sector cache (write-through) */
#define NC 32
static struct { uint32_t lba; int valid; uint8_t d[512]; } *cache;
static int cache_dirty_disk;                              /* something was written since the last flush */

static uint8_t *bget(uint32_t lba) {                      /* pointer stays valid until the next bget/bset with the same lba % NC */
    typeof(cache[0]) *c = &cache[lba % NC];
    if (!c->valid || c->lba != lba) { c->valid = 0; if (ata_read(lba, 1, c->d)) return 0; c->lba = lba; c->valid = 1; }
    return c->d;
}
static int bput(uint32_t lba) {                           /* write the cached copy back */
    typeof(cache[0]) *c = &cache[lba % NC]; if (!c->valid || c->lba != lba) return -QAR_EIO;
    cache_dirty_disk = 1; return ata_write(lba, 1, c->d);
}
static int bset(uint32_t lba, const uint8_t *data) {      /* overwrite a whole sector */
    typeof(cache[0]) *c = &cache[lba % NC]; memcpy(c->d, data, 512); c->lba = lba; c->valid = 1;
    cache_dirty_disk = 1; return ata_write(lba, 1, c->d);
}
static const uint8_t zero_sec[512];

/* ---------------------------------------------------------------- FAT (one sector buffered, written back when the operation ends) */
static uint8_t fatbuf[512]; static uint32_t fat_lba = ~0u; static int fat_dirty, fsinfo_dirty;

static int fat_flush(void) {
    if (!fat_dirty) return 0;
    for (uint32_t i = 0; i < F.nfats; i++) { int rc = ata_write(fat_lba + i * F.fatsz, 1, fatbuf); if (rc) return rc; }
    fat_dirty = 0; cache_dirty_disk = 1; return 0;
}
static int fat_load(uint32_t c) {
    uint32_t lba = F.part + F.rsvd + c / 128;
    if (fat_lba == lba) return 0;
    int rc = fat_flush(); if (rc) return rc;
    fat_lba = ~0u; rc = ata_read(lba, 1, fatbuf); if (rc) return rc;
    fat_lba = lba; return 0;
}
static int cl_ok(uint32_t c) { return c >= 2 && c < F.nclus + 2; }
static int fat_get(uint32_t c, uint32_t *v) {
    if (!cl_ok(c)) return -QAR_EIO;
    int rc = fat_load(c); if (rc) return rc;
    *v = R32(fatbuf + (c % 128) * 4) & 0x0FFFFFFF; return 0;
}
static int fat_set(uint32_t c, uint32_t v) {
    if (!cl_ok(c)) return -QAR_EIO;
    int rc = fat_load(c); if (rc) return rc;
    uint8_t *p = fatbuf + (c % 128) * 4; W32(p, (R32(p) & 0xF0000000u) | (v & 0x0FFFFFFF)); fat_dirty = 1; return 0;
}
static int is_eoc(uint32_t v) { return v >= 0x0FFFFFF8; }

static int fat_alloc(uint32_t prev, uint32_t *out) {
    if (F.free_cnt == 0) return -QAR_ENOSPC;
    uint32_t start = cl_ok(F.hint) ? F.hint : 2;
    for (uint32_t i = 0; i < F.nclus; i++) {
        uint32_t c = 2 + (start - 2 + i) % F.nclus, v; int rc = fat_get(c, &v); if (rc) return rc;
        if (v == 0) {
            if ((rc = fat_set(c, EOC))) return rc;
            if (prev && (rc = fat_set(prev, c))) return rc;
            F.free_cnt--; F.hint = c + 1; fsinfo_dirty = 1; *out = c; return 0;
        }
    }
    return -QAR_ENOSPC;
}
static void fat_free_chain(uint32_t c) {
    for (uint32_t n = 0; cl_ok(c) && n <= F.nclus; n++) {
        uint32_t nx; if (fat_get(c, &nx)) return;
        if (nx == 0) return;                                  /* already free: stop (corrupt chain) */
        if (fat_set(c, 0)) return; F.free_cnt++; fsinfo_dirty = 1;
        if (is_eoc(nx)) return; c = nx;
    }
}
static int commit(int rc) {                                   /* end of every operation: FAT sector, FSInfo, disk cache */
    int r2 = 0;
    if (fsinfo_dirty && F.fsinfo) {
        uint8_t *s = bget(F.part + F.fsinfo);
        if (s) { W32(s + 488, F.free_cnt); W32(s + 492, F.hint); r2 = bput(F.part + F.fsinfo); } else r2 = -QAR_EIO;
        fsinfo_dirty = 0;
    }
    int r3 = fat_flush();
    int r4 = cache_dirty_disk ? ata_flush() : 0; cache_dirty_disk = 0;
    return rc ? rc : (r2 ? r2 : (r3 ? r3 : r4));
}
static uint32_t clus_lba(uint32_t c) { return F.part + F.dstart + (c - 2) * F.spc; }

/* ---------------------------------------------------------------- nodes */
struct fn {
    struct vnode vn;                                          /* first */
    struct fn *next;
    uint32_t start, size, attr, parent, sfn_idx, lfn_idx;     /* parent = first cluster of the containing directory */
    uint32_t hi, hc;                                          /* chain hint: cluster number hi (0-based) is hc */
    uint32_t rd_n, rd_raw; int rd_valid;                      /* readdir position cache */
    uint64_t mtime; int detached;
};
#define FN(v) ((struct fn *)(v))
static struct fn rootfn; static struct fn *live;
extern const struct fs_ops fat_ops;

/* cluster number of the n-th cluster of a chain. 0 = ok, 1 = chain ends before n, <0 = error */
static int chain_walk(uint32_t start, uint32_t n, uint32_t *hi, uint32_t *hc, uint32_t *out) {
    if (!start) return 1;
    uint32_t i = 0, c = start;
    if (hc && *hc && *hi <= n) { i = *hi; c = *hc; }
    for (; i < n; i++) {
        uint32_t nx; int rc = fat_get(c, &nx); if (rc) return rc;
        if (is_eoc(nx)) return 1; if (!cl_ok(nx)) return -QAR_EIO;
        c = nx;
    }
    if (hi) { *hi = n; *hc = c; }
    *out = c; return 0;
}
static int chain_at(struct fn *f, uint32_t n, uint32_t *out) { return chain_walk(f->start, n, &f->hi, &f->hc, out); }

/* ---------------------------------------------------------------- UTF-8 / UTF-16, case folding */
static int utf8_to_u16(const char *s, uint16_t *o, int max) {
    int n = 0;
    while (*s) {
        uint32_t c = (uint8_t)*s++, cp; int more;
        if (c < 0x80) { cp = c; more = 0; } else if ((c & 0xE0) == 0xC0) { cp = c & 0x1F; more = 1; }
        else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; more = 2; } else if ((c & 0xF8) == 0xF0) { cp = c & 7; more = 3; } else return -QAR_EINVAL;
        for (int i = 0; i < more; i++) { if ((*s & 0xC0) != 0x80) return -QAR_EINVAL; cp = (cp << 6) | ((uint8_t)*s++ & 0x3F); }
        if ((more == 1 && cp < 0x80) || (more == 2 && cp < 0x800) || (more == 3 && cp < 0x10000) || cp > 0x10FFFF || (cp >= 0xD800 && cp < 0xE000)) return -QAR_EINVAL;
        if (cp >= 0x10000) { if (n + 2 > max) return -QAR_ENAMETOOLONG; cp -= 0x10000; o[n++] = (uint16_t)(0xD800 + (cp >> 10)); o[n++] = (uint16_t)(0xDC00 + (cp & 0x3FF)); }
        else { if (n + 1 > max) return -QAR_ENAMETOOLONG; o[n++] = (uint16_t)cp; }
    }
    return n;
}
static int u16_to_utf8(const uint16_t *u, int n, char *o, int cap) {      /* length, or -1 if it does not fit */
    int k = 0;
    for (int i = 0; i < n; i++) {
        uint32_t c = u[i];
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < n && u[i + 1] >= 0xDC00 && u[i + 1] < 0xE000) { c = 0x10000 + ((c - 0xD800) << 10) + (u[i + 1] - 0xDC00); i++; }
        else if (c >= 0xD800 && c < 0xE000) c = 0xFFFD;
        int l = c < 0x80 ? 1 : c < 0x800 ? 2 : c < 0x10000 ? 3 : 4;
        if (k + l >= cap) return -1;
        if (l == 1) o[k++] = (char)c;
        else if (l == 2) { o[k++] = (char)(0xC0 | (c >> 6)); o[k++] = (char)(0x80 | (c & 0x3F)); }
        else if (l == 3) { o[k++] = (char)(0xE0 | (c >> 12)); o[k++] = (char)(0x80 | ((c >> 6) & 0x3F)); o[k++] = (char)(0x80 | (c & 0x3F)); }
        else { o[k++] = (char)(0xF0 | (c >> 18)); o[k++] = (char)(0x80 | ((c >> 12) & 0x3F)); o[k++] = (char)(0x80 | ((c >> 6) & 0x3F)); o[k++] = (char)(0x80 | (c & 0x3F)); }
    }
    o[k] = 0; return k;
}
/* simple case folding: ASCII, Latin-1, Latin Extended-A, Greek, Cyrillic (not the full Unicode table) */
static uint16_t fold(uint16_t c) {
    if (c < 0x80) return (c >= 'A' && c <= 'Z') ? (uint16_t)(c + 32) : c;
    if (c >= 0xC0 && c <= 0xDE && c != 0xD7) return (uint16_t)(c + 32);
    if (c >= 0x100 && c <= 0x137 && !(c & 1)) return (uint16_t)(c + 1);
    if (c >= 0x139 && c <= 0x148 && (c & 1)) return (uint16_t)(c + 1);
    if (c >= 0x14A && c <= 0x177 && !(c & 1)) return (uint16_t)(c + 1);
    if (c >= 0x391 && c <= 0x3A9 && c != 0x3A2) return (uint16_t)(c + 32);
    if (c >= 0x410 && c <= 0x42F) return (uint16_t)(c + 32);
    if (c >= 0x400 && c <= 0x40F) return (uint16_t)(c + 80);
    return c;
}
static int name_eq(const uint16_t *a, int al, const uint16_t *b, int bl) {
    if (al != bl) return 0;
    for (int i = 0; i < al; i++) if (fold(a[i]) != fold(b[i])) return 0;
    return 1;
}

/* ---------------------------------------------------------------- time */
static int64_t days_from_civil(int64_t y, unsigned m, unsigned d) {
    y -= m <= 2; int64_t era = (y >= 0 ? y : y - 399) / 400; unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1; unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int64_t)doe - 719468;
}
static void civil_from_days(int64_t z, int *y, unsigned *m, unsigned *d) {
    z += 719468; int64_t era = (z >= 0 ? z : z - 146096) / 146097; unsigned doe = (unsigned)(z - era * 146097);
    unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365; int64_t yy = (int64_t)yoe + era * 400;
    unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100); unsigned mp = (5 * doy + 2) / 153;
    *d = doy - (153 * mp + 2) / 5 + 1; *m = mp < 10 ? mp + 3 : mp - 9; *y = (int)(yy + (*m <= 2));
}
static void fat_time(uint64_t t, uint16_t *date, uint16_t *tm) {
    int y; unsigned m, d; civil_from_days((int64_t)(t / 86400), &y, &m, &d); uint32_t s = (uint32_t)(t % 86400);
    if (y < 1980) { y = 1980; m = 1; d = 1; s = 0; } if (y > 2107) { y = 2107; m = 12; d = 31; s = 86398; }
    *date = (uint16_t)(((y - 1980) << 9) | (m << 5) | d); *tm = (uint16_t)(((s / 3600) << 11) | (((s / 60) % 60) << 5) | ((s % 60) / 2));
}
static uint64_t unix_time(uint16_t date, uint16_t tm) {
    unsigned d = date & 31, m = (date >> 5) & 15; int y = 1980 + (date >> 9); if (!d || !m || m > 12) return 0;
    return (uint64_t)days_from_civil(y, m, d) * 86400 + (uint64_t)(tm >> 11) * 3600 + ((tm >> 5) & 63) * 60 + (tm & 31) * 2;
}

/* ---------------------------------------------------------------- directory entries */
struct de {
    uint16_t name[256]; int nlen, skip;                       /* skip: name does not fit a VFS name (hidden) */
    uint8_t sfn[11], attr, ntres; uint32_t clus, size; uint16_t wdate, wtime; uint32_t first, sfn_idx;
};
static uint8_t sfn_sum(const uint8_t *s) { uint8_t c = 0; for (int i = 0; i < 11; i++) c = (uint8_t)(((c & 1) << 7) + (c >> 1) + s[i]); return c; }

/* pointer to entry idx of a directory (valid until the next cache access). 0 ok, 1 past the last cluster, <0 error */
static int ent_at(uint32_t start, uint32_t *hi, uint32_t *hc, uint32_t idx, uint8_t **p, uint32_t *lba) {
    uint32_t epc = F.cs / 32, c; int rc = chain_walk(start, idx / epc, hi, hc, &c); if (rc) return rc;
    uint32_t l = clus_lba(c) + (idx % epc) / 16; uint8_t *s = bget(l); if (!s) return -QAR_EIO;
    *p = s + ((idx % epc) % 16) * 32; if (lba) *lba = l; return 0;
}
static void sfn_display(const uint8_t *s, uint8_t ntres, uint16_t *o, int *n) {
    int k = 0, bl = 8, el = 3; while (bl > 0 && s[bl - 1] == ' ') bl--; while (el > 0 && s[8 + el - 1] == ' ') el--;
    for (int i = 0; i < bl; i++) { uint8_t c = s[i]; if (i == 0 && c == 0x05) c = 0xE5; if ((ntres & 8) && c >= 'A' && c <= 'Z') c += 32; o[k++] = c; }
    if (el) { o[k++] = '.'; for (int i = 0; i < el; i++) { uint8_t c = s[8 + i]; if ((ntres & 16) && c >= 'A' && c <= 'Z') c += 32; o[k++] = c; } }
    *n = k;
}
/* next entry at or after *idx. 0 = entry, 1 = end of directory, <0 = error */
static int dir_scan(struct fn *d, uint32_t *idx, struct de *e) {
    int exp = 0; uint8_t chk = 0; uint32_t lfirst = 0; static uint16_t lname[20 * 13 + 1]; int lmax = 0;
    for (;; (*idx)++) {
        if (*idx >= 65536) return 1;
        uint8_t *p; int rc = ent_at(d->start, &d->hi, &d->hc, *idx, &p, 0); if (rc < 0) return rc; if (rc) return 1;
        uint8_t b0 = p[0];
        if (b0 == 0x00) return 1;
        if (b0 == 0xE5) { exp = 0; continue; }
        if (p[11] == A_LFN) {
            uint8_t ord = b0 & 0x3F;
            if (b0 & 0x40) { if (!ord || ord > 20) { exp = 0; continue; } exp = ord; chk = p[13]; lfirst = *idx; lmax = ord * 13; }
            else if (exp && ord == exp - 1 && p[13] == chk) exp = ord; else { exp = 0; continue; }
            if (!ord) { exp = 0; continue; }
            uint16_t *o = lname + (ord - 1) * 13;
            for (int i = 0; i < 5; i++) o[i] = R16(p + 1 + 2 * i);
            for (int i = 0; i < 6; i++) o[5 + i] = R16(p + 14 + 2 * i);
            for (int i = 0; i < 2; i++) o[11 + i] = R16(p + 28 + 2 * i);
            continue;
        }
        if (p[11] & A_VOL) { exp = 0; continue; }
        if (p[0] == '.' && (p[1] == ' ' || (p[1] == '.' && p[2] == ' '))) { exp = 0; continue; }
        memcpy(e->sfn, p, 11); e->attr = p[11]; e->ntres = p[12];
        e->clus = ((uint32_t)R16(p + 20) << 16) | R16(p + 26); e->size = R32(p + 28); e->wtime = R16(p + 22); e->wdate = R16(p + 24);
        e->sfn_idx = *idx; e->first = *idx;
        if (exp == 1 && chk == sfn_sum(p)) {
            int n = 0; while (n < lmax && lname[n] != 0) n++;
            memcpy(e->name, lname, (size_t)n * 2); e->nlen = n; e->first = lfirst;
        } else sfn_display(e->sfn, e->ntres, e->name, &e->nlen);
        char tmp[VFS_NAME_MAX + 1]; e->skip = u16_to_utf8(e->name, e->nlen, tmp, sizeof tmp) < 0 || e->nlen == 0;
        (*idx)++; return 0;
    }
}
/* find a name (long name or short name, case-insensitive) */
static int dir_find(struct fn *d, const uint16_t *nm, int nl, struct de *e) {
    uint32_t idx = 0;
    for (;;) {
        int rc = dir_scan(d, &idx, e); if (rc < 0) return rc; if (rc) return -QAR_ENOENT;
        if (e->skip) continue;
        uint16_t sn[13]; int sl; sfn_display(e->sfn, e->ntres, sn, &sl);
        if (name_eq(e->name, e->nlen, nm, nl) || name_eq(sn, sl, nm, nl)) return 0;
    }
}

/* ---------------------------------------------------------------- live node table */
static struct fn *live_find(uint32_t parent, uint32_t sfn_idx) {
    for (struct fn *f = live; f; f = f->next) if (!f->detached && f->parent == parent && f->sfn_idx == sfn_idx) return f;
    return 0;
}
static struct fn *fn_from(struct fn *dir, const struct de *e) {
    struct fn *f = live_find(dir->start, e->sfn_idx);
    if (f) { vfs_get(&f->vn); return f; }
    f = kmalloc(sizeof *f); if (!f) return 0; memset(f, 0, sizeof *f);
    f->vn.ops = &fat_ops; f->vn.type = (e->attr & A_DIR) ? VT_DIR : VT_FILE; f->vn.refs = 1;
    f->start = e->clus; f->size = (e->attr & A_DIR) ? 0 : e->size; f->attr = e->attr; f->parent = dir->start; f->sfn_idx = e->sfn_idx; f->lfn_idx = e->first;
    f->mtime = unix_time(e->wdate, e->wtime); f->next = live; live = f; return f;
}
static void f_release(struct vnode *v) {
    struct fn *f = FN(v); if (f == &rootfn) return;
    for (struct fn **pp = &live; *pp; pp = &(*pp)->next) if (*pp == f) { *pp = f->next; break; }
    if (f->detached && f->start) { fat_free_chain(f->start); commit(0); }
    kfree(f);
}

/* ---------------------------------------------------------------- names */
static int valid_name(const uint16_t *n, int l) {
    if (l < 1 || l > 255) return 0;
    for (int i = 0; i < l; i++) if (n[i] < 0x20 || n[i] == 0x7F || (n[i] < 0x80 && kstrchr("\"*/:<>?\\|", (char)n[i]))) return 0;
    if (n[l - 1] == '.' || n[l - 1] == ' ') return 0;
    return 1;
}
static int sfn_char_ok(uint16_t c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || (c < 0x80 && kstrchr("!#$%&'()-@^_`{}~", (char)c)); }
/* can the name be stored as a plain 8.3 entry (with the NT lower-case flags)? */
static int pure_sfn(const uint16_t *n, int l, uint8_t sfn[11], uint8_t *ntres) {
    int dot = -1; for (int i = 0; i < l; i++) if (n[i] == '.') { if (dot >= 0) return 0; dot = i; }
    int bl = dot < 0 ? l : dot, el = dot < 0 ? 0 : l - dot - 1;
    if (bl < 1 || bl > 8 || el > 3 || (dot >= 0 && el == 0)) return 0;
    int bu = 0, bw = 0, eu = 0, ew = 0;
    for (int i = 0; i < l; i++) { if (i == dot) continue; if (!sfn_char_ok(n[i])) return 0; int in_ext = dot >= 0 && i > dot;
        if (n[i] >= 'A' && n[i] <= 'Z') { if (in_ext) eu = 1; else bu = 1; } if (n[i] >= 'a' && n[i] <= 'z') { if (in_ext) ew = 1; else bw = 1; } }
    if ((bu && bw) || (eu && ew)) return 0;
    memset(sfn, ' ', 11);
    for (int i = 0; i < bl; i++) { uint16_t c = n[i]; if (c >= 'a' && c <= 'z') c -= 32; sfn[i] = (uint8_t)c; }
    for (int i = 0; i < el; i++) { uint16_t c = n[dot + 1 + i]; if (c >= 'a' && c <= 'z') c -= 32; sfn[8 + i] = (uint8_t)c; }
    if (sfn[0] == 0xE5) sfn[0] = 0x05;
    *ntres = (uint8_t)((bw ? 8 : 0) | (ew ? 16 : 0)); return 1;
}
static void clean_part(const uint16_t *s, int l, uint8_t *o, int *k, int max) {
    for (int i = 0; i < l && *k < max; i++) {
        uint16_t c = s[i]; if (c == ' ' || c == '.') continue;
        if (c >= 'a' && c <= 'z') c -= 32; o[(*k)++] = sfn_char_ok(c) ? (uint8_t)c : '_';
    }
}
static int sfn_taken(struct fn *d, const uint8_t *sfn) {
    uint32_t idx = 0; struct de *e = kmalloc(sizeof *e); if (!e) return 1; int hit = 0;
    for (;;) { int rc = dir_scan(d, &idx, e); if (rc) break; if (!memcmp(e->sfn, sfn, 11)) { hit = 1; break; } }
    kfree(e); return hit;
}
/* numeric-tail short name for a long name */
static int gen_sfn(struct fn *d, const uint16_t *n, int l, uint8_t sfn[11]) {
    int lead = 0; while (lead < l && n[lead] == '.') lead++;
    int dot = -1; for (int i = l - 1; i > lead; i--) if (n[i] == '.') { dot = i; break; }
    uint8_t base[8], ext[3]; int bk = 0, ek = 0;
    clean_part(n + lead, (dot < 0 ? l : dot) - lead, base, &bk, 8);
    if (dot >= 0) clean_part(n + dot + 1, l - dot - 1, ext, &ek, 3);
    if (bk == 0) { base[0] = '_'; bk = 1; }
    for (uint32_t t = 1; t < 1000000; t++) {
        char tail[8]; int tl = 0, tmp = 0; uint32_t v = t; char rev[8]; while (v) { rev[tmp++] = (char)('0' + v % 10); v /= 10; }
        tail[tl++] = '~'; while (tmp) tail[tl++] = rev[--tmp];
        memset(sfn, ' ', 11); int keep = 8 - tl; if (keep > bk) keep = bk;
        memcpy(sfn, base, (size_t)keep); memcpy(sfn + keep, tail, (size_t)tl); memcpy(sfn + 8, ext, (size_t)ek);
        if (!sfn_taken(d, sfn)) return 0;
    }
    return -QAR_ENOSPC;
}

/* ---------------------------------------------------------------- directory space */
static int zero_cluster(uint32_t c) { for (uint32_t i = 0; i < F.spc; i++) { int rc = bset(clus_lba(c) + i, zero_sec); if (rc) return rc; } return 0; }
static int dir_extend(struct fn *d) {                          /* append a zeroed cluster to a directory */
    uint32_t last = d->start, nx, n = 0;
    for (;;) { int rc = fat_get(last, &nx); if (rc) return rc; if (is_eoc(nx)) break; if (!cl_ok(nx) || ++n > F.nclus) return -QAR_EIO; last = nx; }
    uint32_t c; int rc = fat_alloc(last, &c); if (rc) return rc;
    return zero_cluster(c);
}
/* find n consecutive free entries, growing the directory if needed */
static int dir_slots(struct fn *d, uint32_t n, uint32_t *first) {
    uint32_t run = 0;
    for (uint32_t idx = 0; idx < 65536; idx++) {
        uint8_t *p; int rc = ent_at(d->start, &d->hi, &d->hc, idx, &p, 0);
        if (rc < 0) return rc;
        if (rc == 1) { if ((rc = dir_extend(d))) return rc; idx--; continue; }
        if (p[0] == 0x00 || p[0] == 0xE5) { if (++run == n) { *first = idx - n + 1; return 0; } } else run = 0;
    }
    return -QAR_ENOSPC;
}
static int put_entry(struct fn *d, uint32_t idx, const uint8_t *raw) {
    uint8_t *p; uint32_t lba; int rc = ent_at(d->start, &d->hi, &d->hc, idx, &p, &lba); if (rc) return rc < 0 ? rc : -QAR_EIO;
    memcpy(p, raw, 32); return bput(lba);
}
/* write the long-name entries and the short entry. sfn_raw: the 32-byte short entry */
static int write_set(struct fn *d, uint32_t first, const uint16_t *n, int nl, const uint8_t *sfn_raw, int with_lfn) {
    uint32_t cnt = with_lfn ? (uint32_t)((nl + 12) / 13) : 0; uint8_t chk = sfn_sum(sfn_raw);
    for (uint32_t k = 0; k < cnt; k++) {
        uint32_t ord = cnt - k; uint8_t raw[32]; memset(raw, 0, 32);
        raw[0] = (uint8_t)(ord | (k == 0 ? 0x40 : 0)); raw[11] = A_LFN; raw[13] = chk;
        for (int i = 0; i < 13; i++) {
            int pos = (int)(ord - 1) * 13 + i; uint16_t ch = pos < nl ? n[pos] : (pos == nl ? 0x0000 : 0xFFFF);
            int off = i < 5 ? 1 + 2 * i : (i < 11 ? 14 + 2 * (i - 5) : 28 + 2 * (i - 11)); W16(raw + off, ch);
        }
        int rc = put_entry(d, first + k, raw); if (rc) return rc;
    }
    return put_entry(d, first + cnt, sfn_raw);
}
static void make_sfn_raw(uint8_t raw[32], const uint8_t sfn[11], uint8_t ntres, uint32_t attr, uint32_t clus, uint32_t size, uint64_t t) {
    uint16_t dt, tm; fat_time(t, &dt, &tm); memset(raw, 0, 32); memcpy(raw, sfn, 11); raw[11] = (uint8_t)attr; raw[12] = ntres;
    W16(raw + 14, tm); W16(raw + 16, dt); W16(raw + 18, dt); W16(raw + 20, clus >> 16); W16(raw + 22, tm); W16(raw + 24, dt); W16(raw + 26, clus); W32(raw + 28, size);
}
static int mark_deleted(struct fn *d, uint32_t first, uint32_t last) {
    for (uint32_t i = first; i <= last; i++) {
        uint8_t *p; uint32_t lba; int rc = ent_at(d->start, &d->hi, &d->hc, i, &p, &lba); if (rc) return rc < 0 ? rc : -QAR_EIO;
        p[0] = 0xE5; if ((rc = bput(lba))) return rc;
    }
    return 0;
}
static int dir_is_empty(struct fn *d) { uint32_t idx = 0; struct de *e = kmalloc(sizeof *e); if (!e) return 0; int rc = dir_scan(d, &idx, e); kfree(e); return rc == 1; }

/* ---------------------------------------------------------------- file data */
static int span_io(struct fn *f, uint64_t off, uint8_t *buf, size_t len, int wr) {
    size_t done = 0;
    while (done < len) {
        uint64_t o = off + done; uint32_t c; int rc = chain_at(f, (uint32_t)(o / F.cs), &c); if (rc) return rc < 0 ? rc : -QAR_EIO;
        uint32_t co = (uint32_t)(o % F.cs), lba = clus_lba(c) + co / 512, so = co % 512; size_t k = 512 - so; if (k > len - done) k = len - done;
        if (wr) {
            if (k == 512) rc = bset(lba, buf + done);
            else { uint8_t *s = bget(lba); if (!s) return -QAR_EIO; memcpy(s + so, buf + done, k); rc = bput(lba); }
            if (rc) return rc;
        } else { uint8_t *s = bget(lba); if (!s) return -QAR_EIO; memcpy(buf + done, s + so, k); }
        done += k;
    }
    return 0;
}
static int zero_range(struct fn *f, uint64_t from, uint64_t to) {
    uint8_t z[512]; memset(z, 0, sizeof z);
    while (from < to) { size_t k = to - from > 512 ? 512 : (size_t)(to - from); int rc = span_io(f, from, z, k, 1); if (rc) return rc; from += k; }
    return 0;
}
static uint32_t clusters_for(uint64_t bytes) { return (uint32_t)((bytes + F.cs - 1) / F.cs); }
/* make sure the chain has at least `need` clusters. -ENOSPC leaves what could be allocated in place. */
static int ensure_clusters(struct fn *f, uint32_t need, uint32_t *have_out) {
    uint32_t cnt = 0, last = 0;
    if (f->start) {
        cnt = clusters_for(f->size); if (cnt == 0) cnt = 1;
        int rc = chain_at(f, cnt - 1, &last); if (rc) return rc < 0 ? rc : -QAR_EIO;
        for (;;) { uint32_t nx; if ((rc = fat_get(last, &nx))) return rc; if (is_eoc(nx)) break; if (!cl_ok(nx)) return -QAR_EIO; last = nx; cnt++; f->hi = cnt - 1; f->hc = last; }
    }
    int rc = 0;
    while (cnt < need) {
        uint32_t c; if ((rc = fat_alloc(last, &c))) break;
        if (!f->start) f->start = c; last = c; cnt++; f->hi = cnt - 1; f->hc = c;
    }
    *have_out = cnt; return rc;
}
static int chain_cut(struct fn *f, uint32_t keep) {            /* keep the first `keep` clusters */
    f->hc = 0;
    if (!f->start) return 0;
    if (keep == 0) { fat_free_chain(f->start); f->start = 0; return 0; }
    uint32_t c; int rc = chain_walk(f->start, keep - 1, 0, 0, &c); if (rc) return rc < 0 ? rc : -QAR_EIO;
    uint32_t nx; if ((rc = fat_get(c, &nx))) return rc;
    if (is_eoc(nx)) return 0;
    if ((rc = fat_set(c, EOC))) return rc; fat_free_chain(nx); return 0;
}
static int dirent_update(struct fn *f) {
    if (f == &rootfn || f->detached) return 0;
    uint32_t hi = 0, hc = 0; uint8_t *p; uint32_t lba;
    int rc = ent_at(f->parent, &hi, &hc, f->sfn_idx, &p, &lba); if (rc) return rc < 0 ? rc : -QAR_EIO;
    uint16_t dt, tm; fat_time(f->mtime, &dt, &tm);
    W16(p + 20, f->start >> 16); W16(p + 26, f->start); W32(p + 28, (f->attr & A_DIR) ? 0 : f->size); W16(p + 22, tm); W16(p + 24, dt); W16(p + 18, dt);
    return bput(lba);
}

static int f_read(struct vnode *v, uint64_t off, void *buf, size_t len) {
    struct fn *f = FN(v); if (v->type != VT_FILE) return -QAR_EISDIR;
    if (off >= f->size) return 0; if (len > f->size - off) len = f->size - off;
    int rc = span_io(f, off, buf, len, 0); return rc ? rc : (int)len;
}
static int f_write(struct vnode *v, uint64_t off, const void *buf, size_t len) {
    struct fn *f = FN(v); if (v->type != VT_FILE) return -QAR_EISDIR;
    if (off >= 0xFFFFFFFFull) return -QAR_EFBIG;
    if (off + len > 0xFFFFFFFFull) len = (size_t)(0xFFFFFFFFull - off);
    if (len == 0) return 0;
    int rc = 0; uint64_t end = off + len; uint32_t have = 0;
    uint32_t need = clusters_for(end); int er = ensure_clusters(f, need, &have);
    if (er && er != -QAR_ENOSPC) return commit(er);
    if (er == -QAR_ENOSPC) {                                    /* write what fits */
        uint64_t avail = (uint64_t)have * F.cs;
        if (avail <= off) { chain_cut(f, clusters_for(f->size)); return commit(-QAR_ENOSPC); }
        len = (size_t)(avail - off); end = avail;
    }
    if (off > f->size && (rc = zero_range(f, f->size, off))) return commit(rc);
    if ((rc = span_io(f, off, (uint8_t *)(uintptr_t)buf, len, 1))) return commit(rc);
    if (end > f->size) f->size = (uint32_t)end;
    f->mtime = rtc_unix_time(); rc = dirent_update(f);
    rc = commit(rc); return rc ? rc : (int)len;
}
static int f_truncate(struct vnode *v, uint64_t size) {
    struct fn *f = FN(v); if (v->type != VT_FILE) return -QAR_EISDIR;
    if (size > 0xFFFFFFFFull) return -QAR_EFBIG;
    int rc = 0;
    if (size > f->size) {
        uint32_t have; rc = ensure_clusters(f, clusters_for(size), &have);
        if (rc) { chain_cut(f, clusters_for(f->size)); return commit(rc); }
        if ((rc = zero_range(f, f->size, size))) return commit(rc);
    } else if ((rc = chain_cut(f, clusters_for(size)))) return commit(rc);
    f->size = (uint32_t)size; f->mtime = rtc_unix_time(); rc = dirent_update(f); return commit(rc);
}

/* ---------------------------------------------------------------- fs_ops */
static int f_lookup(struct vnode *dir, const char *name, struct vnode **out) {
    uint16_t u[256]; int l = utf8_to_u16(name, u, 256); if (l < 0) return l == -QAR_ENAMETOOLONG ? -QAR_ENOENT : l;
    struct de *e = kmalloc(sizeof *e); if (!e) return -QAR_ENOMEM;
    int rc = dir_find(FN(dir), u, l, e);
    if (rc == 0) { struct fn *f = fn_from(FN(dir), e); if (f) *out = &f->vn; else rc = -QAR_ENOMEM; }
    kfree(e); return rc;
}
static int f_create(struct vnode *dir, const char *name, uint32_t type, struct vnode **out) {
    struct fn *d = FN(dir); uint16_t u[256]; int l = utf8_to_u16(name, u, 256); if (l < 0) return l;
    if (!valid_name(u, l)) return -QAR_EINVAL;
    struct de *e = kmalloc(sizeof *e); if (!e) return -QAR_ENOMEM;
    int rc = dir_find(d, u, l, e); kfree(e); if (rc == 0) return -QAR_EEXIST; if (rc != -QAR_ENOENT) return rc;
    uint8_t sfn[11], nt = 0; int lfn = !pure_sfn(u, l, sfn, &nt);
    if (lfn && (rc = gen_sfn(d, u, l, sfn))) return rc;
    uint32_t cnt = (lfn ? (uint32_t)((l + 12) / 13) : 0) + 1, first;
    if ((rc = dir_slots(d, cnt, &first))) return commit(rc);
    uint32_t clus = 0; uint64_t now = rtc_unix_time();
    if (type == VT_DIR) {
        if ((rc = fat_alloc(0, &clus)) || (rc = zero_cluster(clus))) { if (clus) fat_free_chain(clus); return commit(rc); }
        uint8_t raw[32]; uint8_t dot[11]; memset(dot, ' ', 11); dot[0] = '.';
        make_sfn_raw(raw, dot, 0, A_DIR, clus, 0, now); uint8_t *s = bget(clus_lba(clus)); if (!s) return commit(-QAR_EIO);
        memcpy(s, raw, 32); dot[1] = '.'; make_sfn_raw(raw, dot, 0, A_DIR, d->start == F.root ? 0 : d->start, 0, now); memcpy(s + 32, raw, 32);
        if ((rc = bput(clus_lba(clus)))) { fat_free_chain(clus); return commit(rc); }
    }
    uint8_t raw[32]; make_sfn_raw(raw, sfn, lfn ? 0 : nt, type == VT_DIR ? A_DIR : A_ARC, clus, 0, now);
    if ((rc = write_set(d, first, u, l, raw, lfn))) { if (clus) fat_free_chain(clus); return commit(rc); }
    d->rd_valid = 0;
    struct fn *f = kmalloc(sizeof *f); if (!f) return commit(-QAR_ENOMEM); memset(f, 0, sizeof *f);
    f->vn.ops = &fat_ops; f->vn.type = type; f->vn.refs = 1; f->start = clus; f->attr = type == VT_DIR ? A_DIR : A_ARC;
    f->parent = d->start; f->sfn_idx = first + cnt - 1; f->lfn_idx = first; f->mtime = now; f->next = live; live = f;
    *out = &f->vn; return commit(0);
}
static int f_readdir(struct vnode *dir, uint32_t index, struct vdirent *out) {
    struct fn *d = FN(dir); uint32_t raw = 0, n = 0;
    if (d->rd_valid && d->rd_n <= index) { raw = d->rd_raw; n = d->rd_n; }
    struct de *e = kmalloc(sizeof *e); if (!e) return -QAR_ENOMEM; int res;
    for (;;) {
        int rc = dir_scan(d, &raw, e); if (rc) { res = rc < 0 ? rc : 1; break; }
        if (e->skip) continue;
        if (n == index) {
            u16_to_utf8(e->name, e->nlen, out->name, VFS_NAME_MAX + 1); out->type = (e->attr & A_DIR) ? VT_DIR : VT_FILE; out->size = (e->attr & A_DIR) ? 0 : e->size;
            d->rd_n = index + 1; d->rd_raw = raw; d->rd_valid = 1; res = 0; break;
        }
        n++;
    }
    kfree(e); return res;
}
static int unlink_entry(struct fn *d, const struct de *e, int want_dir) {
    int isdir = (e->attr & A_DIR) != 0;
    if (isdir && !want_dir) return -QAR_EISDIR; if (!isdir && want_dir) return -QAR_ENOTDIR;
    struct fn *lv = live_find(d->start, e->sfn_idx);
    if (isdir) {
        struct fn tmp; memset(&tmp, 0, sizeof tmp); tmp.start = e->clus; if (!dir_is_empty(&tmp)) return -QAR_ENOTEMPTY;
    }
    int rc = mark_deleted(d, e->first, e->sfn_idx); if (rc) return rc;
    d->rd_valid = 0;
    if (lv && lv->vn.refs > 0) lv->detached = 1;                /* open: clusters are freed when the last handle closes */
    else if (e->clus) fat_free_chain(e->clus);
    return 0;
}
static int f_unlink(struct vnode *dir, const char *name, int want_dir) {
    uint16_t u[256]; int l = utf8_to_u16(name, u, 256); if (l < 0) return l == -QAR_ENAMETOOLONG ? -QAR_ENOENT : l;
    struct de *e = kmalloc(sizeof *e); if (!e) return -QAR_ENOMEM;
    int rc = dir_find(FN(dir), u, l, e); if (rc == 0) rc = unlink_entry(FN(dir), e, want_dir);
    kfree(e); return commit(rc);
}
static int f_rename(struct vnode *od, const char *on, struct vnode *nd, const char *nn) {
    struct fn *o = FN(od), *n = FN(nd);
    uint16_t uo[256], un[256]; int lo = utf8_to_u16(on, uo, 256), ln = utf8_to_u16(nn, un, 256);
    if (lo < 0) return lo == -QAR_ENAMETOOLONG ? -QAR_ENOENT : lo; if (ln < 0) return ln; if (!valid_name(un, ln)) return -QAR_EINVAL;
    struct de *s = kmalloc(sizeof *s), *t = kmalloc(sizeof *t); int rc;
    if (!s || !t) { kfree(s); kfree(t); return -QAR_ENOMEM; }
    if ((rc = dir_find(o, uo, lo, s))) goto out;
    int same = 0, exists = dir_find(n, un, ln, t) == 0;
    if (exists) {
        same = o->start == n->start && s->sfn_idx == t->sfn_idx;
        if (!same) {
            int sd = (s->attr & A_DIR) != 0, td = (t->attr & A_DIR) != 0;
            if (sd != td) { rc = td ? -QAR_EISDIR : -QAR_ENOTDIR; goto out; }
            if ((rc = unlink_entry(n, t, td))) goto out;
        } else if (!memcmp(s->name, un, (size_t)ln * 2) && s->nlen == ln) { rc = 0; goto out; }
    }
    uint8_t sfn[11], nt = 0; int lfn = !pure_sfn(un, ln, sfn, &nt);
    if (lfn && (rc = gen_sfn(n, un, ln, sfn))) goto out;
    uint32_t cnt = (lfn ? (uint32_t)((ln + 12) / 13) : 0) + 1, first;
    if ((rc = dir_slots(n, cnt, &first))) goto out;
    uint8_t raw[32]; { uint8_t *p; int r2 = ent_at(o->start, &o->hi, &o->hc, s->sfn_idx, &p, 0); if (r2) { rc = r2 < 0 ? r2 : -QAR_EIO; goto out; } memcpy(raw, p, 32); }
    memcpy(raw, sfn, 11); raw[12] = lfn ? 0 : nt;
    if ((rc = write_set(n, first, un, ln, raw, lfn))) goto out;
    if ((rc = mark_deleted(o, s->first, s->sfn_idx))) goto out;
    o->rd_valid = 0; n->rd_valid = 0;
    if ((s->attr & A_DIR) && o->start != n->start && s->clus) {              /* ".." of a moved directory */
        struct fn tmp; memset(&tmp, 0, sizeof tmp); tmp.start = s->clus; uint8_t *p; uint32_t lba;
        if (ent_at(tmp.start, &tmp.hi, &tmp.hc, 1, &p, &lba) == 0) { uint32_t np = n->start == F.root ? 0 : n->start; W16(p + 20, np >> 16); W16(p + 26, np); bput(lba); }
    }
    struct fn *lv = live_find(o->start, s->sfn_idx);
    if (lv) { lv->parent = n->start; lv->sfn_idx = first + cnt - 1; lv->lfn_idx = first; }
    rc = 0;
out:
    kfree(s); kfree(t); return commit(rc);
}
static int f_stat(struct vnode *v, struct vstat *st) {
    struct fn *f = FN(v); int ro = (f->attr & A_RO) != 0;
    st->type = v->type; st->mode = v->type == VT_DIR ? (ro ? 0555 : 0755) : (ro ? 0444 : 0644);
    st->size = v->type == VT_DIR ? 0 : f->size; st->mtime = f->mtime; return 0;
}
static int f_sync(struct vnode *v) { (void)v; return commit(0); }
static int f_statfs(struct vnode *v, uint64_t *t, uint64_t *fr) { (void)v; *t = (uint64_t)F.nclus * F.cs; *fr = (uint64_t)F.free_cnt * F.cs; return 0; }
const struct fs_ops fat_ops = { f_lookup, f_create, f_read, f_write, f_truncate, f_readdir, f_unlink, f_rename, f_stat, f_sync, f_statfs, f_release };

/* ---------------------------------------------------------------- mount */
struct vnode *fat32_mount(void) {
    if (!ata_sectors()) return 0;
    cache = kmalloc(sizeof cache[0] * NC); if (!cache) return 0; memset(cache, 0, sizeof cache[0] * NC);
    uint8_t s[512]; uint32_t part = 0;
    if (ata_read(0, 1, s)) return 0;
    if (!(R16(s + 11) == 512 && s[510] == 0x55 && s[511] == 0xAA && R16(s + 17) == 0 && R16(s + 22) == 0)) {       /* not a FAT32 boot sector: try the MBR */
        if (s[510] != 0x55 || s[511] != 0xAA) return 0;
        for (int i = 0; i < 4; i++) { uint8_t *pe = s + 446 + 16 * i; if (pe[4] == 0x0B || pe[4] == 0x0C) { part = R32(pe + 8); break; } }
        if (!part || ata_read(part, 1, s)) return 0;
    }
    if (R16(s + 11) != 512 || s[510] != 0x55 || s[511] != 0xAA || R16(s + 17) || R16(s + 22)) return 0;
    F.part = part; F.spc = s[13]; F.rsvd = R16(s + 14); F.nfats = s[16]; F.fatsz = R32(s + 36); F.root = R32(s + 44); F.fsinfo = R16(s + 48);
    uint32_t tot = R32(s + 32);
    if (!F.spc || (F.spc & (F.spc - 1)) || F.spc > 128 || !F.rsvd || F.nfats < 1 || F.nfats > 2 || !F.fatsz || !tot || R16(s + 42)) return 0;
    if (part + tot > ata_sectors()) return 0;
    F.dstart = F.rsvd + F.nfats * F.fatsz; if (F.dstart >= tot) return 0;
    F.nclus = (tot - F.dstart) / F.spc; F.cs = F.spc * 512;
    if (F.nclus < 65525 || F.fatsz * 128 < F.nclus + 2 || !cl_ok(F.root)) return 0;           /* FAT12/16 are not supported */
    F.free_cnt = 0xFFFFFFFF; F.hint = 2;
    if (F.fsinfo && F.fsinfo < F.rsvd && ata_read(part + F.fsinfo, 1, s) == 0 && R32(s) == 0x41615252 && R32(s + 484) == 0x61417272 && R32(s + 508) == 0xAA550000) {
        F.free_cnt = R32(s + 488); F.hint = R32(s + 492);
    } else F.fsinfo = 0;
    if (F.free_cnt > F.nclus) {                                                              /* FSInfo missing or invalid: count */
        F.free_cnt = 0;
        for (uint32_t c = 2; c < F.nclus + 2; c++) { uint32_t v; if (fat_get(c, &v)) return 0; if (v == 0) F.free_cnt++; }
        if (F.fsinfo) fsinfo_dirty = 1;
    }
    memset(&rootfn, 0, sizeof rootfn);
    rootfn.vn.ops = &fat_ops; rootfn.vn.type = VT_DIR; rootfn.vn.refs = 1; rootfn.start = F.root; rootfn.attr = A_DIR;
    F.ok = 1; commit(0);
    kprintf("[fs  ] FAT32 on ATA disk: %u MiB, %u-byte clusters, %u MiB free (mounted at /data)\n", (unsigned)(((uint64_t)F.nclus * F.cs) >> 20), F.cs, (unsigned)(((uint64_t)F.free_cnt * F.cs) >> 20));
    return &rootfn.vn;
}
