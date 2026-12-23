// ARMv6 / Linux entropy handling unit test (executed under qemu-arm -cpu arm1176).
// Verifies bounded poll() trickle recovery on EAGAIN, fail-closed timeout on stalled
// entropy, fail-closed EOF/invalid fd, and real /dev/random S_ISCHR reading without
// weakening production entropy policy.
#include "mbedtls/ctr_drbg.h"
#include "mbedtls/entropy.h"
#include <assert.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern int native_read_entropy_fd(int fd, unsigned char *bytes, size_t n, int timeout_ms);

static int dummy_weak_src(void *data, unsigned char *output, size_t len, size_t *olen) {
    (void)data;
    memset(output, 0x42, len);
    *olen = len;
    return 0;
}

static int64_t now_ms(void) {
    struct timespec ts;
    assert(clock_gettime(CLOCK_MONOTONIC, &ts) == 0);
    return (int64_t)ts.tv_sec * 1000 + (int64_t)ts.tv_nsec / 1000000;
}

static void set_nonblock(int fd) {
    int fl = fcntl(fd, F_GETFL, 0);
    assert(fl >= 0);
    assert(fcntl(fd, F_SETFL, fl | O_NONBLOCK) == 0);
}

int main(void) {
    unsigned char buf[48];

    // 1. Invalid fd fails closed
    assert(native_read_entropy_fd(-1, buf, sizeof buf, 100) == -1);

    // 2. Trickled non-blocking reads across EAGAIN + poll() waits succeed with exact bytes
    int p1[2];
    assert(pipe(p1) == 0);
    set_nonblock(p1[0]);
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        close(p1[0]);
        unsigned char chunk[16];
        for (int c = 0; c < 3; ++c) {
            for (int i = 0; i < 16; ++i)
                chunk[i] = (unsigned char)(c * 16 + i + 1);
            struct timespec ts = {0, 60000000L}; // 60 ms
            nanosleep(&ts, NULL);
            ssize_t w = write(p1[1], chunk, sizeof chunk);
            _exit(w == 16 ? 0 : 2);
        }
        close(p1[1]);
        _exit(0);
    }
    close(p1[1]);
    memset(buf, 0, sizeof buf);
    int64_t t0 = now_ms();
    int rc = native_read_entropy_fd(p1[0], buf, 48, 2000);
    int64_t dt = now_ms() - t0;
    close(p1[0]);
    int st = 0;
    assert(waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0);
    assert(rc == 0);
    assert(dt >= 120);
    for (int i = 0; i < 48; ++i)
        assert(buf[i] == (unsigned char)(i + 1));

    // 3. Stalled source times out and fails closed (never returns partial entropy)
    int p2[2];
    assert(pipe(p2) == 0);
    set_nonblock(p2[0]);
    assert(write(p2[1], "0123456789abcdef", 16) == 16);
    t0 = now_ms();
    rc = native_read_entropy_fd(p2[0], buf, 48, 200);
    dt = now_ms() - t0;
    close(p2[0]);
    close(p2[1]);
    assert(rc == -1);
    assert(dt >= 180 && dt < 1500);

    // 4. Short EOF fails closed immediately
    int p3[2];
    assert(pipe(p3) == 0);
    set_nonblock(p3[0]);
    assert(write(p3[1], "12345678", 8) == 8);
    close(p3[1]);
    rc = native_read_entropy_fd(p3[0], buf, 48, 1000);
    close(p3[0]);
    assert(rc == -1);

    // 5. Real /dev/random is S_ISCHR and yields 48 non-zero cryptographic bytes
    int rfd = open("/dev/random", O_RDONLY | O_NONBLOCK);
    struct stat rst;
    assert(rfd >= 0 && fstat(rfd, &rst) == 0 && S_ISCHR(rst.st_mode));
    memset(buf, 0, sizeof buf);
    assert(native_read_entropy_fd(rfd, buf, 48, 5000) == 0);
    close(rfd);
    unsigned acc = 0;
    for (size_t i = 0; i < 48; ++i)
        acc |= buf[i];
    assert(acc != 0);

    // 6. Verify MBEDTLS_NO_PLATFORM_ENTROPY: no implicit /dev/urandom strong source,
    //    and a WEAK source alone MUST fail closed (never silently downgrade).
    mbedtls_entropy_context ent;
    mbedtls_ctr_drbg_context drbg;
    mbedtls_entropy_init(&ent);
    mbedtls_ctr_drbg_init(&drbg);
    assert(mbedtls_ctr_drbg_seed(&drbg, mbedtls_entropy_func, &ent, NULL, 0) != 0);
    assert(mbedtls_entropy_add_source(&ent, dummy_weak_src, NULL, 32, MBEDTLS_ENTROPY_SOURCE_WEAK) == 0);
    assert(mbedtls_ctr_drbg_seed(&drbg, mbedtls_entropy_func, &ent, NULL, 0) != 0);
    mbedtls_ctr_drbg_free(&drbg);
    mbedtls_entropy_free(&ent);

    puts("ARM1176 entropy handling test passed (EAGAIN poll trickle, fail-closed timeout/EOF, /dev/random S_ISCHR, MBEDTLS_NO_PLATFORM_ENTROPY no-downgrade)");
    return 0;
}
