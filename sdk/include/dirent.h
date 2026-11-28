#ifndef QAR_DIRENT_H
#define QAR_DIRENT_H
#define DT_REG 8
#define DT_DIR 4
struct dirent { unsigned long d_ino; unsigned char d_type; char d_name[256]; };
typedef struct qar_dir DIR;
DIR *opendir(const char *path);
struct dirent *readdir(DIR *d);
int closedir(DIR *d);
#endif
