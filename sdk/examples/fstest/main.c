/* File system test. The same battery runs in the app's private directory (relative paths: /data/<id>, RAM or disk) and in /tmp (RAM).
 * Also checks: permission rules, sharing with a second process, and persistence across boots when a disk is attached. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>
#include "os_api.h"

static int pass, fail;
static const char *label = "?";
#define CHECK(c, name) do { if (c) pass++; else { fail++; printf("FS FAIL [%s] %s (errno=%d)\n", label, name, errno); } } while (0)
#define FAILS(call, err, name) do { errno = 0; long _r = (long)(call); CHECK(_r < 0 && errno == (err), name); } while (0)

static char base[128];
static const char *P(const char *n) { static char buf[4][512]; static int k; char *b = buf[k++ & 3]; snprintf(b, 512, "%s/%s", base, n); return b; }
static unsigned lcg(unsigned *x) { *x = *x * 1103515245u + 12345u; return *x >> 16; }

static int write_all(int fd, const void *p, size_t n) { const char *c = p; while (n) { long r = write(fd, c, n > 7919 ? 7919 : n); if (r <= 0) return -1; c += r; n -= (size_t)r; } return 0; }
static int slurp(const char *path, char *out, size_t cap) { int fd = open(path, O_RDONLY); if (fd < 0) return -1; long n = read(fd, out, cap - 1); close(fd); if (n < 0) return -1; out[n] = 0; return (int)n; }
static int put(const char *path, const char *s) { int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC); if (fd < 0) return -1; int r = write_all(fd, s, strlen(s)); close(fd); return r; }

static void suite(void) {
    char buf[256]; struct stat st; int fd;
    CHECK(mkdir(P("t"), 0755) == 0, "mkdir t");
    FAILS(mkdir(P("t"), 0755), EEXIST, "mkdir existing -> EEXIST");
    /* basic create / write / read / stat */
    fd = open(P("t/a.txt"), O_RDWR | O_CREAT | O_EXCL); CHECK(fd >= 3, "create with O_EXCL");
    CHECK(write(fd, "hello world", 11) == 11, "write 11 bytes");
    CHECK(fstat(fd, &st) == 0 && st.st_size == 11 && S_ISREG(st.st_mode), "fstat size 11, regular file");
    CHECK(lseek(fd, 0, SEEK_SET) == 0 && read(fd, buf, 100) == 11 && !memcmp(buf, "hello world", 11), "read back what was written");
    CHECK(read(fd, buf, 10) == 0, "read at end of file returns 0");
    close(fd);
    FAILS(open(P("t/a.txt"), O_RDWR | O_CREAT | O_EXCL), EEXIST, "O_EXCL on existing file -> EEXIST");
    FAILS(open(P("t/nope"), O_RDONLY), ENOENT, "open missing file -> ENOENT");
    CHECK(stat(P("t/a.txt"), &st) == 0 && st.st_size == 11 && st.st_mtime > 1700000000, "stat by path, plausible mtime");
    /* O_TRUNC, O_APPEND */
    fd = open(P("t/a.txt"), O_WRONLY | O_APPEND); CHECK(fd >= 3, "open O_APPEND");
    lseek(fd, 0, SEEK_SET); CHECK(write(fd, "!!", 2) == 2, "append write"); close(fd);
    CHECK(slurp(P("t/a.txt"), buf, sizeof buf) == 13 && !strcmp(buf, "hello world!!"), "O_APPEND wrote at the end");
    fd = open(P("t/a.txt"), O_WRONLY | O_TRUNC); close(fd);
    CHECK(stat(P("t/a.txt"), &st) == 0 && st.st_size == 0, "O_TRUNC emptied the file");
    /* seek semantics, holes */
    fd = open(P("t/h.bin"), O_RDWR | O_CREAT); CHECK(write(fd, "AB", 2) == 2, "write AB");
    CHECK(lseek(fd, 10000, SEEK_SET) == 10000, "seek past the end"); CHECK(write(fd, "Z", 1) == 1, "write after a gap");
    CHECK(lseek(fd, 0, SEEK_END) == 10001, "SEEK_END = 10001"); CHECK(lseek(fd, -3, SEEK_CUR) == 9998, "SEEK_CUR backwards");
    FAILS(lseek(fd, -5, SEEK_SET), EINVAL, "negative seek -> EINVAL");
    unsigned char *hole = malloc(10001); lseek(fd, 0, SEEK_SET); CHECK(read(fd, hole, 10001) == 10001, "read whole sparse file");
    int zeros = 1; for (int i = 2; i < 10000; i++) if (hole[i]) zeros = 0;
    CHECK(hole[0] == 'A' && hole[1] == 'B' && hole[10000] == 'Z' && zeros, "gap reads as zeros"); free(hole); close(fd);
    /* large file: odd write sizes, odd read sizes, overwrite, truncate shrink and grow */
    size_t N = 2500000; unsigned char *big = malloc(N); unsigned x = 42; for (size_t i = 0; i < N; i++) big[i] = (unsigned char)lcg(&x);
    fd = open(P("t/big.bin"), O_RDWR | O_CREAT); CHECK(write_all(fd, big, N) == 0, "write 2.5 MB in odd chunks");
    CHECK(fstat(fd, &st) == 0 && (size_t)st.st_size == N, "size of big file");
    unsigned char *back = malloc(N); lseek(fd, 0, SEEK_SET); size_t got = 0; long r;
    while (got < N && (r = read(fd, back + got, 5000)) > 0) got += (size_t)r;
    CHECK(got == N && !memcmp(big, back, N), "2.5 MB read back identical");
    lseek(fd, 123456, SEEK_SET); write(fd, "0123456789", 10); memcpy(big + 123456, "0123456789", 10);
    lseek(fd, 0, SEEK_SET); got = 0; while (got < N && (r = read(fd, back + got, N - got > 65536 ? 65536 : N - got)) > 0) got += (size_t)r;
    CHECK(got == N && !memcmp(big, back, N), "in-place overwrite visible");
    CHECK(ftruncate(fd, 100000) == 0 && fstat(fd, &st) == 0 && st.st_size == 100000, "shrink with ftruncate");
    lseek(fd, 0, SEEK_SET); got = 0; while (got < 100000 && (r = read(fd, back + got, 4096)) > 0) got += (size_t)r;
    CHECK(got == 100000 && !memcmp(big, back, 100000), "data before the cut survives");
    CHECK(ftruncate(fd, 200000) == 0, "grow with ftruncate");
    lseek(fd, 99990, SEEK_SET); got = 0; while (got < 100010 && (r = read(fd, back + got, 7777)) > 0) got += (size_t)r;
    int z2 = got == 100010 && !memcmp(back, big + 99990, 10); for (size_t i = 10; i < got; i++) if (back[i]) z2 = 0;
    CHECK(z2, "grown part reads as zeros (no stale data)");
    CHECK(fsync(fd) == 0, "fsync"); close(fd); free(big); free(back);
    /* directories */
    CHECK(mkdir(P("d"), 0755) == 0, "mkdir d");
    char nm[64]; for (int i = 0; i < 60; i++) { snprintf(nm, sizeof nm, "d/f%02d.txt", i); char c[32]; snprintf(c, sizeof c, "file %d", i); if (put(P(nm), c)) { CHECK(0, "create 60 files"); break; } }
    DIR *dp = opendir(P("d")); int seen[60] = {0}, cnt = 0, bad = 0;
    if (dp) { struct dirent *e; while ((e = readdir(dp))) { const char *q = e->d_name; int k = -1; if (q[0] == 'f' && q[1] >= '0' && q[1] <= '9' && q[2] >= '0' && q[2] <= '9' && !strcmp(q + 3, ".txt")) k = (q[1] - '0') * 10 + (q[2] - '0'); if (k >= 0 && k < 60 && !seen[k] && e->d_type == DT_REG) { seen[k] = 1; cnt++; } else bad++; } closedir(dp); }
    CHECK(dp && cnt == 60 && bad == 0, "readdir lists exactly the 60 files");
    CHECK(stat(P("d"), &st) == 0 && S_ISDIR(st.st_mode), "stat of a directory");
    FAILS(rmdir(P("d")), ENOTEMPTY, "rmdir non-empty -> ENOTEMPTY");
    FAILS(unlink(P("d")), EISDIR, "unlink on a directory -> EISDIR");
    FAILS(rmdir(P("t/a.txt")), ENOTDIR, "rmdir on a file -> ENOTDIR");
    FAILS(open(P("d"), O_WRONLY), EISDIR, "open a directory for writing -> EISDIR");
    FAILS(open(P("t/a.txt/x"), O_RDONLY), ENOTDIR, "path through a file -> ENOTDIR");
    for (int i = 0; i < 60; i++) { snprintf(nm, sizeof nm, "d/f%02d.txt", i); if (unlink(P(nm))) { CHECK(0, "unlink 60 files"); break; } }
    CHECK(rmdir(P("d")) == 0, "rmdir empty directory"); FAILS(stat(P("d"), &st), ENOENT, "stat after rmdir -> ENOENT");
    /* rename */
    put(P("t/r1.txt"), "one"); put(P("t/r2.txt"), "two");
    CHECK(rename(P("t/r1.txt"), P("t/r3.txt")) == 0 && slurp(P("t/r3.txt"), buf, sizeof buf) == 3 && !strcmp(buf, "one"), "rename keeps content");
    FAILS(stat(P("t/r1.txt"), &st), ENOENT, "old name is gone");
    CHECK(rename(P("t/r3.txt"), P("t/r2.txt")) == 0 && slurp(P("t/r2.txt"), buf, sizeof buf) == 3 && !strcmp(buf, "one"), "rename over an existing file replaces it");
    mkdir(P("t/sub"), 0755); put(P("t/sub/in.txt"), "inside");
    CHECK(rename(P("t/sub"), P("t/sub2")) == 0 && slurp(P("t/sub2/in.txt"), buf, sizeof buf) == 6, "rename a directory with content");
    CHECK(rename(P("t/r2.txt"), P("t/sub2/moved.txt")) == 0 && slurp(P("t/sub2/moved.txt"), buf, sizeof buf) == 3, "move a file into another directory");
    FAILS(rename(P("t/sub2"), P("t/sub2/deeper")), EINVAL, "directory into itself -> EINVAL");
    FAILS(rename(P("t/missing"), P("t/x")), ENOENT, "rename of a missing file -> ENOENT");
    /* path handling */
    put(P("t/p.txt"), "path");
    CHECK(slurp(P("t/../t/./p.txt"), buf, sizeof buf) == 4 && !strcmp(buf, "path"), "dot and dot-dot in paths");
    CHECK(slurp(P("t//p.txt"), buf, sizeof buf) == 4, "double slash");
    CHECK(stat(P("t/"), &st) == 0 && S_ISDIR(st.st_mode), "trailing slash on a directory");
    char longname[300]; memset(longname, 'n', 255); longname[255] = 0;
    CHECK(put(P(longname), "x") == 0 && stat(P(longname), &st) == 0, "255-character name works");
    memset(longname, 'n', 256); longname[256] = 0; FAILS(open(P(longname), O_WRONLY | O_CREAT), ENAMETOOLONG, "256-character name -> ENAMETOOLONG");
    memset(longname, 'n', 255); longname[255] = 0; unlink(P(longname));
    FAILS(open("", O_RDONLY), EINVAL, "empty path -> EINVAL");
    /* stdio */
    FILE *f = fopen(P("t/s.txt"), "w"); CHECK(f != NULL, "fopen w");
    if (f) { fprintf(f, "line %d\n", 1); fputs("second line\n", f); fputc('x', f); fputc('\n', f); for (int i = 0; i < 3000; i++) fprintf(f, "n=%d\n", i); CHECK(fclose(f) == 0, "fclose flushes"); }
    f = fopen(P("t/s.txt"), "r"); CHECK(f != NULL, "fopen r");
    if (f) {
        char ln[64]; CHECK(fgets(ln, sizeof ln, f) && !strcmp(ln, "line 1\n"), "fgets line 1"); CHECK(fgets(ln, sizeof ln, f) && !strcmp(ln, "second line\n"), "fgets line 2");
        CHECK(ftell(f) == 19, "ftell after two lines"); int c = fgetc(f); ungetc(c, f); CHECK(fgetc(f) == 'x', "ungetc then fgetc");
        CHECK(fseek(f, 0, SEEK_END) == 0 && ftell(f) == 19911, "fseek to the end (size 19911)"); CHECK(fseek(f, -7, SEEK_END) == 0 && fgets(ln, sizeof ln, f) && !strcmp(ln, "n=2999\n"), "fseek from the end, read last line");
        CHECK(fgetc(f) == EOF && feof(f), "EOF and feof"); rewind(f); CHECK(fread(ln, 1, 6, f) == 6 && !memcmp(ln, "line 1", 6), "rewind + fread"); fclose(f);
    }
    f = fopen(P("t/s.txt"), "a"); if (f) { fputs("tail\n", f); fclose(f); }
    f = fopen(P("t/s.txt"), "r+"); if (f) { fseek(f, 0, SEEK_SET); fputs("LINE", f); fclose(f); }
    f = fopen(P("t/s.txt"), "r"); if (f) { char ln[64]; fgets(ln, sizeof ln, f); CHECK(!strcmp(ln, "LINE 1\n"), "r+ overwrote the start"); fseek(f, -5, SEEK_END); fgets(ln, sizeof ln, f); CHECK(!strcmp(ln, "tail\n"), "append mode added at the end"); fclose(f); }
    CHECK(fopen(P("t/none"), "r") == NULL, "fopen missing -> NULL");
    /* descriptor limit */
    int fds[40], n = 0; for (; n < 40; n++) { fds[n] = open(P("t/p.txt"), O_RDONLY); if (fds[n] < 0) break; }
    CHECK(n == 29 && errno == EMFILE, "29 open files, then EMFILE"); for (int i = 0; i < n; i++) close(fds[i]);
    FAILS(close(99), EBADF, "close of a bad fd -> EBADF"); FAILS(read(50, buf, 4), EBADF, "read from a closed fd -> EBADF");
    /* cleanup: remove the test tree (also tests recursive-style deletes) */
    unlink(P("t/h.bin")); unlink(P("t/big.bin")); unlink(P("t/a.txt")); unlink(P("t/p.txt")); unlink(P("t/s.txt")); unlink(P("t/sub2/in.txt")); unlink(P("t/sub2/moved.txt")); rmdir(P("t/sub2"));
    CHECK(rmdir(P("t")) == 0, "test tree removed cleanly");
}


/* ---- checks that only make sense on the FAT32 disk: files seeded by the host (mtools), name handling ---- */
static int has_entry(const char *dir, const char *want) {
    DIR *dp = opendir(dir); int found = 0; if (!dp) return 0;
    struct dirent *e; while ((e = readdir(dp))) if (!strcmp(e->d_name, want)) found = 1;
    closedir(dp); return found;
}
static void disk_suite(void) {
    char buf[256]; struct stat st; const char *seeded = "seeded from the host\n";
    label = "disk";
    struct qar_statfs sf; os_syscall(SYS_STATFS, (long)"/data", (long)&sf, 0);
    CHECK(sf.total > 60000000ul && sf.total < 70000000ul, "/data is the 64 MB disk, not the RAM disk");
    /* files made by the host with mtools */
    CHECK(slurp("SHORT.TXT", buf, sizeof buf) == 21 && !strcmp(buf, seeded), "host-seeded SHORT.TXT reads back");
    CHECK(slurp("Seeded Long File Name.txt", buf, sizeof buf) == 21 && !strcmp(buf, seeded), "host-seeded long file name reads back");
    CHECK(slurp("short.txt", buf, sizeof buf) == 21, "case-insensitive: short.txt finds SHORT.TXT");
    CHECK(slurp("SEEDED LONG FILE NAME.TXT", buf, sizeof buf) == 21 && slurp("seeded long file name.txt", buf, sizeof buf) == 21, "case-insensitive long name (upper and lower)");
    CHECK(slurp("SEEDED~1.TXT", buf, sizeof buf) == 21, "the 8.3 alias SEEDED~1.TXT opens the long-named file");
    CHECK(has_entry(".", "SHORT.TXT") && has_entry(".", "Seeded Long File Name.txt"), "readdir shows the stored spelling of host-seeded names");
    CHECK(stat("Seeded Long File Name.txt", &st) == 0 && st.st_size == 21 && st.st_mtime > 1700000000, "stat of a seeded file: size 21, plausible time");
    FAILS(open("SHORT.TXT", O_RDWR | O_CREAT | O_EXCL), EEXIST, "O_EXCL with another spelling of an existing name -> EEXIST");
    /* special names created by the OS */
    static const char *names[] = { "with some spaces.txt", "dots.in.the.name.txt", ".hidden", "no-extension", "UPPER.TXT", "MiXeD.TxT", "lower.txt", "a.b",
        "na\xc3\xafve caf\xc3\xa9.txt", "\xd0\x9f\xd1\x80\xd0\xb8\xd0\xb2\xd0\xb5\xd1\x82 \xd0\xbc\xd0\xb8\xd1\x80.txt", "\xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e.txt", "emoji \xf0\x9f\x98\x80.txt", "x+y,z;w=[1].txt", "very long name with many many characters in it to need several entries.dat" };
    int nn = (int)(sizeof names / sizeof *names), okc = 0, okr = 0, okl = 0;
    for (int i = 0; i < nn; i++) {
        char c[64]; snprintf(c, sizeof c, "content %d", i); if (put(names[i], c) == 0) okc++;
        char r[64]; if (slurp(names[i], r, sizeof r) > 0 && !strcmp(r, c)) okr++;
        if (has_entry(".", names[i])) okl++;
    }
    CHECK(okc == nn, "create files with spaces, dots, Unicode, symbols and long names"); CHECK(okr == nn, "all of them read back by name");
    CHECK(okl == nn, "readdir returns each name exactly as written (UTF-8 round trip)");
    CHECK(slurp("NA\xc3\x8fVE CAF\xc3\x89.TXT", buf, sizeof buf) > 0, "case-insensitive Latin-1 (NA\xc3\x8fVE CAF\xc3\x89.TXT)");
    CHECK(slurp("\xd0\x9f\xd0\xa0\xd0\x98\xd0\x92\xd0\x95\xd0\xa2 \xd0\x9c\xd0\x98\xd0\xa0.TXT", buf, sizeof buf) > 0, "case-insensitive Cyrillic");
    CHECK(slurp("WITH SOME SPACES.TXT", buf, sizeof buf) > 0 && slurp("upper.txt", buf, sizeof buf) > 0 && slurp("MIXED.TXT", buf, sizeof buf) > 0, "case-insensitive ASCII names");
    FAILS(open("WITH Some Spaces.txt", O_RDWR | O_CREAT | O_EXCL), EEXIST, "other spelling of an existing long name -> EEXIST");
    FAILS(open("bad:name.txt", O_WRONLY | O_CREAT), EINVAL, "':' in a name -> EINVAL"); FAILS(open("what?.txt", O_WRONLY | O_CREAT), EINVAL, "'?' in a name -> EINVAL");
    FAILS(open("trailing.", O_WRONLY | O_CREAT), EINVAL, "trailing dot -> EINVAL"); FAILS(open("trailing ", O_WRONLY | O_CREAT), EINVAL, "trailing space -> EINVAL");
    FAILS(open("bad\xff" "utf8", O_WRONLY | O_CREAT), EINVAL, "invalid UTF-8 -> EINVAL");
    /* case-only rename, rename between short and long names, rename of a seeded file */
    CHECK(rename("lower.txt", "LOWER.TXT") == 0 && has_entry(".", "LOWER.TXT") && !has_entry(".", "lower.txt") && slurp("lower.txt", buf, sizeof buf) > 0, "case-only rename changes the stored spelling");
    CHECK(rename("a.b", "now a much longer name.b") == 0 && slurp("now a much longer name.b", buf, sizeof buf) > 0 && stat("a.b", &st) < 0, "short name -> long name");
    CHECK(rename("now a much longer name.b", "a.b") == 0 && slurp("a.b", buf, sizeof buf) > 0, "long name -> short name");
    CHECK(rename("SHORT.TXT", "Moved Short.txt") == 0 && slurp("moved short.txt", buf, sizeof buf) == 21 && stat("SHORT.TXT", &st) < 0, "rename of a seeded file");
    CHECK(rename("Moved Short.txt", "SHORT.TXT") == 0 && slurp("SHORT.TXT", buf, sizeof buf) == 21, "and back");
    /* a directory with a long name, nested, listed */
    CHECK(mkdir("Sub Directory \xc3\xa9", 0755) == 0 && put("sub directory \xc3\x89/inner file.txt", "inner") == 0 && slurp("SUB DIRECTORY \xc3\x89/INNER FILE.TXT", buf, sizeof buf) == 5, "long-named directory, file inside, found case-insensitively");
    unlink("Sub Directory \xc3\xa9/inner file.txt"); CHECK(rmdir("SUB DIRECTORY \xc3\x89") == 0, "rmdir by another spelling");
    /* many entries with long names: the directory grows over several clusters, then shrinks again */
    int made = 0; for (int i = 0; i < 120; i++) { char n2[96]; snprintf(n2, sizeof n2, "bulk file number %03d with a longish name.txt", i); if (put(n2, "b") == 0) made++; }
    CHECK(made == 120, "120 long-named files (directory grows)");
    int cnt = 0; { DIR *dp = opendir("."); struct dirent *e; if (dp) { while ((e = readdir(dp))) if (!strncmp(e->d_name, "bulk file number ", 17)) cnt++; closedir(dp); } }
    CHECK(cnt == 120, "readdir sees all 120");
    int gone = 0; for (int i = 0; i < 120; i++) { char n2[96]; snprintf(n2, sizeof n2, "bulk file number %03d with a longish name.txt", i); if (unlink(n2) == 0) gone++; }
    CHECK(gone == 120, "all 120 removed");
    for (int i = 0; i < nn; i++) unlink(names[i]);
    int left = 0; for (int i = 0; i < nn; i++) if (has_entry(".", names[i])) left++;
    CHECK(left == 0 && has_entry(".", "SHORT.TXT"), "cleanup removed only our files; seeded files remain");
    /* free space accounting: write and delete 1 MB, the free space returns */
    struct qar_statfs a, b; os_syscall(SYS_STATFS, (long)"/data", (long)&a, 0);
    { int fd = open("space.bin", O_RDWR | O_CREAT); char *blk = calloc(1, 65536); for (int i = 0; i < 16; i++) write(fd, blk, 65536); free(blk); close(fd); }
    os_syscall(SYS_STATFS, (long)"/data", (long)&b, 0); CHECK(a.free - b.free >= 1048576 && a.free - b.free < 1048576 + 8192, "1 MB file takes 1 MB of free space");
    unlink("space.bin"); os_syscall(SYS_STATFS, (long)"/data", (long)&b, 0); CHECK(b.free == a.free, "unlink gives all of it back");
}

int main(void) {
    printf("FSTEST start\n");
    /* persistence: a file written by the previous boot (only survives with a disk) */
    { char b[64]; int n = slurp("persist.txt", b, sizeof b); if (n > 0) printf("FSTEST persisted: %s\n", b); else printf("FSTEST persisted: none\n"); }
    label = "home (relative paths)"; snprintf(base, sizeof base, ".");
    suite();
    { struct stat sst; if (stat("SHORT.TXT", &sst) == 0) disk_suite(); }       /* only when the host seeded a disk */
    label = "/tmp"; snprintf(base, sizeof base, "/tmp/fst"); mkdir("/tmp/fst", 0755);
    suite(); rmdir("/tmp/fst");
    label = "misc"; struct stat st; char buf[256];
    /* permissions: private directories, read-only system area */
    FAILS(open("/data/org.qar.fstestb/x", O_WRONLY | O_CREAT), EACCES, "cannot write into another app's directory");
    FAILS(open("/data/org.qar.fstestb/secret.txt", O_RDONLY), EACCES, "cannot read another app's directory");
    FAILS(open("../org.qar.fstestb/z", O_WRONLY | O_CREAT), EACCES, "relative escape with .. is caught");
    FAILS(open("/data/org.qar.fstest/../org.qar.fstestb/y", O_WRONLY | O_CREAT), EACCES, "absolute escape with .. is caught");
    FAILS(open("/etc/x", O_WRONLY | O_CREAT), EACCES, "cannot write outside /data/<app> and /tmp");
    FAILS(mkdir("/newtop", 0755), EACCES, "cannot create top-level directories");
    FAILS(rmdir("/tmp"), EACCES, "cannot remove /tmp itself");
    CHECK(stat("/data", &st) == 0 && S_ISDIR(st.st_mode), "/data is readable");
    /* sharing between processes through /tmp, and the other app's reply */
    put("/tmp/handoff.txt", "handoff from fstest");
    put("secret.txt", "private");
    int got = 0; for (int i = 0; i < 400 && !got; i++) { if (slurp("/tmp/handoff_reply.txt", buf, sizeof buf) > 0) got = 1; else os_sleep_ms(100); }
    CHECK(got && !strcmp(buf, "tsetsf morf ffodnah"), "second process read the hand-off and replied (shared /tmp)");
    CHECK(slurp("/tmp/handoff_denied.txt", buf, sizeof buf) > 0 && !strcmp(buf, "denied"), "second process was denied access to this app's private file");
    unlink("/tmp/handoff.txt"); unlink("/tmp/handoff_reply.txt"); unlink("/tmp/handoff_denied.txt"); unlink("secret.txt");
    /* a file that is removed while open keeps working, and its space comes back when it is closed (RAM file system) */
    struct qar_statfs a, b2; os_syscall(SYS_STATFS, (long)"/tmp", (long)&a, 0);
    int fd = open("/tmp/gone.bin", O_RDWR | O_CREAT); char *blk = calloc(1, 65536); for (int i = 0; i < 32; i++) write(fd, blk, 65536); free(blk);
    os_syscall(SYS_STATFS, (long)"/tmp", (long)&b2, 0); CHECK(a.free - b2.free >= 2000000, "2 MB file used RAM disk space");
    CHECK(unlink("/tmp/gone.bin") == 0, "unlink of an open file succeeds");
    char one; lseek(fd, 1000, SEEK_SET); CHECK(read(fd, &one, 1) == 1, "open file is still readable after unlink");
    close(fd); os_syscall(SYS_STATFS, (long)"/tmp", (long)&b2, 0);
    CHECK(a.free - b2.free < 8192, "space returned when the last handle closes");
    /* leave a marker for the next boot (shows persistence when a disk is attached) */
    put("persist.txt", "written-by-fstest");
    printf("FSTEST DONE pass=%d fail=%d\n", pass, fail);
    return fail ? 1 : 0;
}
