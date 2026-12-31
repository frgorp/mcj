// Static mcj-nos pool fixture. Normal requests reflect the complete request
// body after the worker PID so the client can check every byte of metadata.
#include <arpa/inet.h>
#include <assert.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static uint32_t word(const unsigned char **p, const unsigned char *end) {
    uint32_t n;
    assert(end - *p >= 4);
    memcpy(&n, *p, 4);
    *p += 4;
    return ntohl(n);
}

static void skip_string(const unsigned char **p, const unsigned char *end) {
    uint32_t n = word(p, end);
    assert(end - *p >= n);
    *p += n;
}

int main(void) {
    assert(!close(open("ready", O_WRONLY | O_EXCL | O_CREAT, 0600)));
    uint32_t size;
    int first = 1;
    while (fread(&size, 4, 1, stdin) == 1) {
        if (first) {
            // Record each restored process, even if its first job crashes.
            int fd = open("workers", O_WRONLY | O_APPEND | O_CREAT, 0600);
            assert(fd >= 0 && dprintf(fd, "%d\n", getpid()) > 0);
            assert(!close(fd));
            first = 0;
        }
        size = ntohl(size);
        assert(size >= 8 && size <= (64u << 20));
        unsigned char *body = malloc(size);
        assert(body && fread(body, 1, size, stdin) == size);
        const unsigned char *p = body, *end = body + size;
        skip_string(&p, end);  // absolute cwd
        uint32_t count = word(&p, end);
        for (uint32_t i = 0; i < count; ++i) skip_string(&p, end);

        if (end - p == 5 && !memcmp(p, "crash", 5)) raise(SIGKILL);
        if (end - p >= 4 && !memcmp(p, "hold", 4)) {
            // Hold the first wave until the test observes the rest queued.
            alarm(20);
            while (access("release", F_OK)) usleep(10000);
            alarm(0);
        }
        static const char err[] = "\0stderr\xff\n\0";
        int fail = p != end && !*p;
        uint32_t err_size = fail ? sizeof(err) - 1 : 0;
        assert(size + 12 + err_size <= (64u << 20));
        uint32_t header[] = {htonl(12 + size + err_size), htonl(fail ? 23 : 0),
                             htonl(4 + size), htonl(getpid())};
        assert(fwrite(header, sizeof header, 1, stdout) == 1);
        assert(fwrite(body, 1, size, stdout) == size);
        assert(fwrite(err, 1, err_size, stdout) == err_size);
        assert(!fflush(stdout));
        free(body);
    }
    return ferror(stdin) != 0;
}
