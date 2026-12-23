/*
 * smoke_fs_hook.c - Linux FILE hook smoke test (io_uring backend).
 *
 * Public-API only: installs COGO_HOOK_TARGET_FILE, then exercises open/
 * openat, sequential write/read + lseek, pread/pwrite/pread64/pwrite64,
 * close, and 8 concurrent coroutines doing random pread on one fd.
 * Exit code 0 means every check passed; a failed check prints its line and
 * increments the failure count.  Not built on non-Linux platforms (the
 * FILE target there is Windows IOCP or EUNSUPPORTED).
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "cogo/cogo.h"
#include "cogo/netio.h"
#include "cogo/sync.h"

static int g_failures;
static cogo_waitgroup g_main_wg;
static cogo_waitgroup g_conc_wg;

#define CHECK(cond, what)                                                     \
    do {                                                                      \
        if (!(cond)) {                                                        \
            printf("FAIL %s (line %d, errno=%d: %s)\n", what, __LINE__,       \
                   errno, strerror(errno));                                   \
            g_failures++;                                                     \
        }                                                                     \
    } while (0)

static cogo_result basic_task(void *arg)
{
    const char *path = (const char *)arg;
    int fd = open(path, O_CREAT | O_RDWR | O_TRUNC, 0644);
    CHECK(fd >= 0, "open create");
    if (fd < 0) return COGO_OK;

    const char *msg = "hello world";
    size_t len = strlen(msg);
    CHECK(write(fd, msg, len) == (ssize_t)len, "sequential write");
    CHECK(lseek(fd, 0, SEEK_CUR) == (off_t)len, "write updates offset");
    CHECK(lseek(fd, 0, SEEK_SET) == 0, "lseek rewind");
    char buf[64] = {0};
    CHECK(read(fd, buf, sizeof(buf)) == (ssize_t)len, "sequential read n");
    CHECK(strcmp(buf, msg) == 0, "sequential read data");

    /* pread/pwrite must not move the shared file offset. */
    CHECK(lseek(fd, 0, SEEK_END) == (off_t)len, "lseek end");
    char part[16] = {0};
    CHECK(pread(fd, part, 5, 6) == 5 && memcmp(part, "world", 5) == 0,
          "pread data");
    CHECK(lseek(fd, 0, SEEK_CUR) == (off_t)len, "pread keeps offset");
    CHECK(pwrite(fd, "COGO!", 5, 0) == 5, "pwrite");
    CHECK(lseek(fd, 0, SEEK_CUR) == (off_t)len, "pwrite keeps offset");
    char all[16] = {0};
    CHECK(pread64(fd, all, (size_t)len, 0) == (ssize_t)len &&
              memcmp(all, "COGO! world", len) == 0,
          "pwrite then pread64");
    CHECK(pwrite64(fd, "HELLO", 5, 0) == 5, "pwrite64");
    CHECK(pread(fd, all, 5, 0) == 5 && memcmp(all, "HELLO", 5) == 0,
          "pwrite64 then pread");

    CHECK(pread(fd, part, 4, (off_t)len) == 0, "pread at EOF returns 0");
    errno = 0;
    CHECK(pread(fd, part, 4, -1) == -1 && errno == EINVAL,
          "pread negative offset EINVAL");
    close(fd);

    /* openat on a directory opend with open() too */
    int dirfd = open("/tmp", O_RDONLY | O_DIRECTORY);
    CHECK(dirfd >= 0, "open directory");
    if (dirfd >= 0) {
        int rfd = openat(dirfd, "cogo_smoke_fs_hook.bin", O_RDONLY);
        CHECK(rfd >= 0, "openat file");
        if (rfd >= 0) {
            CHECK(pread(rfd, all, 5, 0) == 5 && memcmp(all, "HELLO", 5) == 0,
                  "openat file data");
            close(rfd);
        }
        close(dirfd);
    }
    return COGO_OK;
}

typedef struct conc_arg {
    int fd;
    int id;
    int ops;
} conc_arg;

static cogo_result conc_task(void *arg)
{
    conc_arg *a = (conc_arg *)arg;
    for (int i = 0; i < a->ops; i++) {
        unsigned char buf[64];
        off_t off = (off_t)((a->id * 37 + i * 13) % (1000 - 64));
        ssize_t r = pread(a->fd, buf, sizeof(buf), off);
        if (r != (ssize_t)sizeof(buf)) {
            printf("FAIL concurrent pread id=%d i=%d r=%zd errno=%d\n",
                   a->id, i, r, errno);
            g_failures++;
            break;
        }
        for (int j = 0; j < 64; j++) {
            unsigned char want = (unsigned char)((off + j) & 0xff);
            if (buf[j] != want) {
                printf("FAIL concurrent data id=%d i=%d j=%d\n", a->id, i, j);
                g_failures++;
                goto done;
            }
        }
    }
done:
    cogo_waitgroup_done(&g_conc_wg);
    return COGO_OK;
}

static cogo_result main_task(void *unused)
{
    (void)unused;
    const char *path = "/tmp/cogo_smoke_fs_hook.bin";
    unlink(path);

    cogo_result ir = cogo_hook_install(COGO_HOOK_TARGET_FILE);
    if (ir == COGO_EUNSUPPORTED) {
        printf("smoke_fs_hook: SKIPPED (FILE hook unavailable: %s)\n",
               cogo_last_error());
        cogo_waitgroup_done(&g_main_wg);
        return COGO_OK;
    }
    CHECK(ir == COGO_OK, "install FILE");
    CHECK(cogo_netio_is_installed() == 1, "is_installed");
    CHECK(cogo_netio_hook_active("open") == 1, "hook_active open");
    CHECK(cogo_netio_hook_active("pread") == 1, "hook_active pread");
    char report[1024];
    CHECK(cogo_netio_describe(report, sizeof(report)) == COGO_OK, "describe");
    CHECK(strstr(report, "io_uring (on)") != NULL, "describe shows io_uring");

    basic_task((void *)path);

    int fd = open(path, O_CREAT | O_TRUNC | O_RDWR, 0644);
    CHECK(fd >= 0, "concurrent open");
    if (fd >= 0) {
        unsigned char fill[1000];
        for (int i = 0; i < 1000; i++) fill[i] = (unsigned char)(i & 0xff);
        CHECK(pwrite(fd, fill, sizeof(fill), 0) == (ssize_t)sizeof(fill),
              "concurrent fill");
        cogo_waitgroup_init(&g_conc_wg);
        cogo_waitgroup_add(&g_conc_wg, 8);
        conc_arg args[8];
        for (int i = 0; i < 8; i++) {
            args[i].fd = fd;
            args[i].id = i;
            args[i].ops = 100;
            if (cogo_go(conc_task, &args[i]) == 0) {
                CHECK(0, "spawn concurrent task");
                cogo_waitgroup_done(&g_conc_wg);
            }
        }
        cogo_waitgroup_wait(&g_conc_wg);
        cogo_waitgroup_destroy(&g_conc_wg);
        close(fd);
    }

    CHECK(cogo_netio_uninstall() == COGO_OK, "uninstall");
    CHECK(cogo_netio_is_installed() == 0, "uninstalled state");
    CHECK(cogo_netio_hook_active("pread") == 0, "hook_active cleared");
    unlink(path);

    printf("smoke_fs_hook: %s (%d failures)\n",
           g_failures ? "FAILED" : "ALL PASSED", g_failures);
    cogo_waitgroup_done(&g_main_wg);
    return COGO_OK;
}

int main(void)
{
    if (cogo_start(1, 1, NULL) != COGO_OK) {
        printf("cogo_start failed\n");
        return 2;
    }
    cogo_waitgroup_init(&g_main_wg);
    cogo_waitgroup_add(&g_main_wg, 1);
    if (cogo_go(main_task, NULL) == 0) {
        printf("cogo_go failed\n");
        return 2;
    }
    cogo_waitgroup_wait(&g_main_wg);
    cogo_waitgroup_destroy(&g_main_wg);
    return g_failures ? 1 : 0;
}
