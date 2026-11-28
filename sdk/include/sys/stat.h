#ifndef QAR_SYS_STAT_H
#define QAR_SYS_STAT_H
#include <sys/types.h>
#include <time.h>
#define S_IFMT  0170000
#define S_IFREG 0100000
#define S_IFDIR 0040000
#define S_ISREG(m) (((m) & S_IFMT) == S_IFREG)
#define S_ISDIR(m) (((m) & S_IFMT) == S_IFDIR)
struct stat { mode_t st_mode; off_t st_size; time_t st_mtime; int st_nlink; };
int stat(const char *path, struct stat *st);
int fstat(int fd, struct stat *st);
int mkdir(const char *path, mode_t mode);
#endif
