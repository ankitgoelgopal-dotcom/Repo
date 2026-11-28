/* Second process for the file system test: reads a hand-off file from /tmp, replies, and checks it cannot read fstest's private file. */
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include "os_api.h"
int main(void) {
    char buf[128]; int n = -1;
    for (int i = 0; i < 1200 && n <= 0; i++) {
        int fd = open("/tmp/handoff.txt", O_RDONLY);
        if (fd >= 0) { n = (int)read(fd, buf, sizeof buf - 1); close(fd); }
        if (n <= 0) os_sleep_ms(50);
    }
    if (n <= 0) { puts("FSTEST_B no hand-off file"); return 1; }
    buf[n] = 0; char rev[128]; for (int i = 0; i < n; i++) rev[i] = buf[n - 1 - i]; rev[n] = 0;
    int fd = open("/tmp/handoff_reply.txt", O_WRONLY | O_CREAT | O_TRUNC); if (fd < 0) { puts("FSTEST_B cannot reply"); return 1; }
    write(fd, rev, (size_t)n); close(fd);
    errno = 0; int d = open("/data/org.qar.fstest/secret.txt", O_RDONLY);
    fd = open("/tmp/handoff_denied.txt", O_WRONLY | O_CREAT | O_TRUNC);
    if (fd >= 0) { const char *m = (d < 0 && errno == EACCES) ? "denied" : "ALLOWED"; write(fd, m, strlen(m)); close(fd); }
    printf("FSTEST_B replied; private file access: %s\n", (d < 0 && errno == EACCES) ? "denied" : "ALLOWED (bug)");
    return 0;
}
