/* POSIX-style file calls and stdio FILE on top of the QAR-OS file system syscalls. Descriptors 0-2 are the console. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>
#include "os_api.h"

static long ret(long r) { if (r < 0 && r > -4096) { errno = (int)-r; return -1; } return r; }

int open(const char *path, int flags, ...) { return (int)ret(os_syscall(SYS_OPEN, (long)path, flags, 0)); }
ssize_t read(int fd, void *b, size_t n) { return fd < 3 ? 0 : ret(os_syscall(SYS_FREAD, fd, (long)b, (long)n)); }
ssize_t write(int fd, const void *b, size_t n) { return fd < 3 ? ret(os_write(fd, b, n)) : ret(os_syscall(SYS_FWRITE, fd, (long)b, (long)n)); }
int close(int fd) { return fd < 3 ? 0 : (int)ret(os_syscall(SYS_FCLOSE, fd, 0, 0)); }
off_t lseek(int fd, off_t o, int w) { return ret(os_syscall(SYS_LSEEK, fd, o, w)); }
int unlink(const char *p) { return (int)ret(os_syscall(SYS_UNLINK, (long)p, 0, 0)); }
int rmdir(const char *p) { return (int)ret(os_syscall(SYS_RMDIR, (long)p, 0, 0)); }
int mkdir(const char *p, mode_t m) { return (int)ret(os_syscall(SYS_MKDIR, (long)p, (long)m, 0)); }
int ftruncate(int fd, off_t s) { return (int)ret(os_syscall(SYS_FTRUNCATE, fd, s, 0)); }
int fsync(int fd) { return (int)ret(os_syscall(SYS_FSYNC, fd, 0, 0)); }
int rename(const char *a, const char *b) { return (int)ret(os_syscall(SYS_RENAME, (long)a, (long)b, 0)); }
int remove(const char *p) { int r = unlink(p); if (r < 0 && errno == EISDIR) r = rmdir(p); return r; }
static void fill(const struct qar_stat *q, struct stat *s) { s->st_mode = (q->type == QAR_FT_DIR ? S_IFDIR : S_IFREG) | q->mode; s->st_size = (off_t)q->size; s->st_mtime = (time_t)q->mtime; s->st_nlink = 1; }
int stat(const char *p, struct stat *s) { struct qar_stat q; if (ret(os_syscall(SYS_STAT, (long)p, (long)&q, 0)) < 0) return -1; fill(&q, s); return 0; }
int fstat(int fd, struct stat *s) { struct qar_stat q; if (fd < 3) { memset(s, 0, sizeof *s); s->st_mode = 020000; return 0; } if (ret(os_syscall(SYS_FSTAT, fd, (long)&q, 0)) < 0) return -1; fill(&q, s); return 0; }

struct qar_dir { int fd; struct dirent e; };
DIR *opendir(const char *p) { int fd = open(p, O_RDONLY | O_DIRECTORY); if (fd < 0) return NULL; DIR *d = calloc(1, sizeof *d); if (!d) { close(fd); return NULL; } d->fd = fd; return d; }
struct dirent *readdir(DIR *d) {
    struct qar_dirent q; long r = os_syscall(SYS_READDIR, d->fd, (long)&q, 0); if (r <= 0) return NULL;
    d->e.d_ino = 1; d->e.d_type = q.type == QAR_FT_DIR ? DT_DIR : DT_REG; memcpy(d->e.d_name, q.name, 256); return &d->e;
}
int closedir(DIR *d) { int r = close(d->fd); free(d); return r; }

/* ---------------------------------------------------------------------------------------------- FILE */
#define FBUF 4096
struct qar_stdio_file { int fd, readable, writable, append, eof, err, ungot; unsigned char *rb; size_t rpos, rlen; unsigned char *wb; size_t wlen; };
static struct qar_stdio_file f_in = { .fd = 0, .readable = 1, .ungot = -1 }, f_out = { .fd = 1, .writable = 1, .ungot = -1 }, f_err = { .fd = 2, .writable = 1, .ungot = -1 };
FILE *stdin = &f_in, *stdout = &f_out, *stderr = &f_err;

static int flush_w(FILE *f) {
    size_t done = 0;
    while (done < f->wlen) { long r = write(f->fd, f->wb + done, f->wlen - done); if (r <= 0) { f->err = 1; f->wlen = 0; return EOF; } done += (size_t)r; }
    f->wlen = 0; return 0;
}
FILE *fopen(const char *path, const char *mode) {
    int rd = 0, wr = 0, fl = 0, app = 0, plus = strchr(mode, '+') != NULL;
    switch (mode[0]) {
    case 'r': rd = 1; wr = plus; fl = plus ? O_RDWR : O_RDONLY; break;
    case 'w': wr = 1; rd = plus; fl = (plus ? O_RDWR : O_WRONLY) | O_CREAT | O_TRUNC; break;
    case 'a': wr = 1; rd = plus; app = 1; fl = (plus ? O_RDWR : O_WRONLY) | O_CREAT | O_APPEND; break;
    default: errno = EINVAL; return NULL;
    }
    int fd = open(path, fl); if (fd < 0) return NULL;
    FILE *f = calloc(1, sizeof *f); if (!f) { close(fd); errno = ENOMEM; return NULL; }
    f->fd = fd; f->readable = rd; f->writable = wr; f->append = app; f->ungot = -1;
    return f;
}
int fflush(FILE *f) { if (!f) return 0; return f->fd < 3 || !f->wlen ? 0 : flush_w(f); }
int fclose(FILE *f) {
    int r = fflush(f); if (f->fd >= 3) { if (close(f->fd) < 0) r = EOF; free(f->rb); free(f->wb); free(f); }
    return r;
}
size_t fwrite(const void *p, size_t sz, size_t n, FILE *f) {
    size_t total = sz * n; if (!sz || !n) return 0;
    if (!f->writable) { f->err = 1; return 0; }
    if (f->fd < 3) { size_t done = 0; while (done < total) { long r = os_write(f->fd, (const char *)p + done, total - done > 4096 ? 4096 : total - done); if (r <= 0) break; done += (size_t)r; } return done / sz; }
    if (f->rlen) { lseek(f->fd, -(long)(f->rlen - f->rpos), SEEK_CUR); f->rlen = f->rpos = 0; }
    if (!f->wb && !(f->wb = malloc(FBUF))) { f->err = 1; return 0; }
    const unsigned char *s = p; size_t done = 0;
    while (done < total) {
        size_t room = FBUF - f->wlen, k = total - done < room ? total - done : room;
        memcpy(f->wb + f->wlen, s + done, k); f->wlen += k; done += k;
        if (f->wlen == FBUF && flush_w(f)) break;
    }
    return done / sz;
}
static int fill_r(FILE *f) {
    if (!f->rb && !(f->rb = malloc(FBUF))) { f->err = 1; return -1; }
    if (f->wlen && flush_w(f)) return -1;
    long r = read(f->fd, f->rb, FBUF);
    if (r < 0) { f->err = 1; return -1; }
    if (r == 0) { f->eof = 1; return -1; }
    f->rpos = 0; f->rlen = (size_t)r; return 0;
}
int fgetc(FILE *f) {
    if (f->ungot >= 0) { int c = f->ungot; f->ungot = -1; return c; }
    if (!f->readable || f->fd < 3) { if (f->fd < 3) f->eof = 1; return EOF; }
    if (f->rpos >= f->rlen && fill_r(f)) return EOF;
    return f->rb[f->rpos++];
}
int getc(FILE *f) { return fgetc(f); }
size_t fread(void *p, size_t sz, size_t n, FILE *f) {
    size_t total = sz * n, done = 0; unsigned char *d = p; if (!sz || !n) return 0;
    while (done < total) {
        int c; if (f->ungot >= 0) { c = fgetc(f); d[done++] = (unsigned char)c; continue; }
        if (f->rpos >= f->rlen && fill_r(f)) break;
        size_t k = f->rlen - f->rpos; if (k > total - done) k = total - done;
        memcpy(d + done, f->rb + f->rpos, k); f->rpos += k; done += k;
    }
    return done / sz;
}
char *fgets(char *s, int n, FILE *f) {
    int i = 0; if (n <= 0) return NULL;
    while (i < n - 1) { int c = fgetc(f); if (c == EOF) break; s[i++] = (char)c; if (c == '\n') break; }
    if (i == 0) return NULL;
    s[i] = 0; return s;
}
int ungetc(int c, FILE *f) { if (c == EOF || f->ungot >= 0) return EOF; f->ungot = c; f->eof = 0; return c; }
int fseek(FILE *f, long off, int whence) {
    if (f->fd < 3) return -1;
    if (f->wlen && flush_w(f)) return -1;
    if (whence == SEEK_CUR) off -= (long)(f->rlen - f->rpos) + (f->ungot >= 0);
    f->rpos = f->rlen = 0; f->ungot = -1; f->eof = 0;
    return lseek(f->fd, off, whence) < 0 ? -1 : 0;
}
long ftell(FILE *f) {
    if (f->fd < 3) return -1;
    long pos = lseek(f->fd, 0, SEEK_CUR); if (pos < 0) return -1;
    return pos - (long)(f->rlen - f->rpos) - (f->ungot >= 0) + (long)f->wlen;
}
void rewind(FILE *f) { fseek(f, 0, SEEK_SET); f->err = 0; }
int feof(FILE *f) { return f->eof; }
int ferror(FILE *f) { return f->err; }
void clearerr(FILE *f) { f->eof = f->err = 0; }
int fileno(FILE *f) { return f->fd; }
int setvbuf(FILE *f, char *b, int m, size_t s) { (void)f; (void)b; (void)m; (void)s; return 0; }
int fputs(const char *s, FILE *f) { size_t l = strlen(s); return fwrite(s, 1, l, f) == l ? 1 : EOF; }
int fputc(int c, FILE *f) { unsigned char ch = (unsigned char)c; return fwrite(&ch, 1, 1, f) == 1 ? ch : EOF; }
int putc(int c, FILE *f) { return fputc(c, f); }
int vfprintf(FILE *f, const char *fmt, va_list ap) {
    va_list c; va_copy(c, ap); int n = vsnprintf(0, 0, fmt, c); va_end(c);
    if (n <= 0) return n;
    char *b = malloc((size_t)n + 1); if (!b) return -1;
    vsnprintf(b, (size_t)n + 1, fmt, ap); fwrite(b, 1, (size_t)n, f); free(b); return n;
}
int fprintf(FILE *f, const char *fmt, ...) { va_list ap; va_start(ap, fmt); int r = vfprintf(f, fmt, ap); va_end(ap); return r; }
