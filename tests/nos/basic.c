#define _GNU_SOURCE
#include <assert.h>
#include <dirent.h>
#include <limits.h>
#include <sys/mman.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static void check_mapping(const volatile void *addr) {
    FILE *maps = fopen("/proc/self/maps", "r");
    assert(maps);
    char *line = NULL;
    size_t cap = 0;
    int found = 0;
    while (getline(&line, &cap, maps) != -1) {
        unsigned long start, end;
        char prot[5];
        assert(sscanf(line, "%lx-%lx %4s", &start, &end, prot) == 3);
        assert(!strstr(line, "/pages.bin"));
        if ((unsigned long)addr >= start && (unsigned long)addr < end) {
            assert(!strcmp(prot, "rwxp"));
            found = 1;
        }
    }
    free(line);
    fclose(maps);
    assert(found);
}
static void check_fds(void) {
    DIR *fds = opendir("/proc/self/fd");
    assert(fds);
    struct dirent *entry;
    while ((entry = readdir(fds))) {
        if (entry->d_name[0] == '.') continue;
        char path[PATH_MAX];
        ssize_t n = readlinkat(dirfd(fds), entry->d_name, path, sizeof path - 1);
        assert(n >= 0);
        path[n] = 0;
        assert(!strstr(path, "/pages.bin") && !strstr(path, "/meta.bin"));
    }
    closedir(fds);
}
int main(int argc, char **argv) {
    assert(argc == 2);
    int fd = open("data", O_RDONLY);
    assert(fd >= 3 && lseek(fd, 2, SEEK_SET) == 2);
    int *counter = malloc(sizeof *counter);
    assert(counter);
    *counter = 41;
    // Simulate the JVM code cache with a zero page between two dirty pages.
    volatile char *jit = mmap(NULL, 3 * 4096, PROT_READ | PROT_WRITE | PROT_EXEC,
                     MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
    assert(jit != MAP_FAILED);
    jit[0] = 'a';
    jit[8192] = 'b';
    // One contiguous v3 run longer than four 1 MiB worker chunks, with a
    // short final chunk. Check every page, including the worker boundaries.
    const size_t count = 4 * 256 + 7;
    volatile unsigned char *bulk = mmap(NULL, count * 4096, PROT_READ | PROT_WRITE,
                                        MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
    assert(bulk != MAP_FAILED);
    for (size_t i = 0; i < count; ++i) bulk[i * 4096] = 1 + i % 251;
    int old = getpid();
    struct timespec start, end;
    assert(!clock_gettime(CLOCK_MONOTONIC, &start));
    int unsupported[2];
    if (getenv("TEST_PIPE")) assert(!pipe(unsupported));
    if (getenv("TEST_SOCKET")) assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, unsupported));
    assert(!close(open(argv[1], O_WRONLY | O_EXCL | O_CREAT, 0600)));
    char input[60];
    assert(fgets(input, sizeof input, stdin));
    check_fds();
    check_mapping(jit);
    check_mapping(jit + 4096);
    check_mapping(jit + 8192);
    assert(jit[0] == 'a' && !jit[4096] && jit[8192] == 'b');
    for (size_t i = 0; i < count; ++i) assert(bulk[i * 4096] == 1 + i % 251);
    jit[0] = input[2]; // restore-local writes must not alter the image
    jit[4096] = input[2];
    assert(!clock_gettime(CLOCK_MONOTONIC, &end));
    assert(end.tv_sec > start.tv_sec || (end.tv_sec == start.tv_sec && end.tv_nsec > start.tv_nsec));
    char c;
    assert(getpid() != old && read(fd, &c, 1) == 1 && c == 'c');
    assert(!strcmp(getenv("SNAP"), "yes"));
    printf("basic pid=%d old=%d counter=%d private=%c input=%s", getpid(), old, ++*counter, jit[0], input);
    fprintf(stderr, "received %s", input);
    free(counter);
    return 0;
}
