#define _GNU_SOURCE
#include <assert.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(int argc, char **argv) {
    assert(argc == 2);
    char before[PATH_MAX];
    assert(getcwd(before, sizeof before));
    assert(!close(open(argv[1], O_WRONLY | O_EXCL | O_CREAT, 0600)));

    char input[128];
    assert(fgets(input, sizeof input, stdin));
    size_t len = strlen(input);
    while (len && (input[len - 1] == '\n' || input[len - 1] == '\r')) input[--len] = 0;
    assert(len > 0);

    char after[PATH_MAX];
    assert(getcwd(after, sizeof after));

    int rfd = open("in.txt", O_RDONLY);
    assert(rfd >= 0);
    char rbuf[128];
    ssize_t rn = read(rfd, rbuf, sizeof rbuf - 1);
    assert(rn > 0);
    rbuf[rn] = 0;
    while (rn && (rbuf[rn - 1] == '\n' || rbuf[rn - 1] == '\r')) rbuf[--rn] = 0;
    close(rfd);

    char out_name[256];
    int n = snprintf(out_name, sizeof out_name, "out-%s.txt", input);
    assert(n > 0 && (size_t)n < sizeof out_name);
    int wfd = open(out_name, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    assert(wfd >= 0);
    char wbuf[PATH_MAX + 256];
    int wn = snprintf(wbuf, sizeof wbuf, "%s:%s:%s\n", input, rbuf, after);
    assert(wn > 0 && (size_t)wn < sizeof wbuf);
    assert(write(wfd, wbuf, (size_t)wn) == wn);
    assert(!close(wfd));

    printf("cwd before=%s after=%s read=%s input=%s\n", before, after, rbuf, input);
    return 0;
}
