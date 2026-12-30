#include <assert.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

int main(int argc, char **argv) {
    assert(argc == 2);
    int fd = open("data", O_RDONLY);
    assert(fd >= 3 && lseek(fd, 2, SEEK_SET) == 2);
    int *counter = malloc(sizeof *counter);
    assert(counter);
    *counter = 41;
    int old = getpid();
    struct timespec start, end;
    assert(!clock_gettime(CLOCK_MONOTONIC, &start));
    int unsupported[2];
    if (getenv("TEST_PIPE")) assert(!pipe(unsupported));
    if (getenv("TEST_SOCKET")) assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, unsupported));
    assert(!close(open(argv[1], O_WRONLY | O_EXCL | O_CREAT, 0600)));
    char input[60];
    assert(fgets(input, sizeof input, stdin));
    assert(!clock_gettime(CLOCK_MONOTONIC, &end));
    assert(end.tv_sec > start.tv_sec || (end.tv_sec == start.tv_sec && end.tv_nsec > start.tv_nsec));
    char c;
    assert(getpid() != old && read(fd, &c, 1) == 1 && c == 'c');
    assert(!strcmp(getenv("SNAP"), "yes"));
    printf("basic pid=%d old=%d counter=%d input=%s", getpid(), old, ++*counter, input);
    fprintf(stderr, "received %s", input);
    free(counter);
    return 0;
}
