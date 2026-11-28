/*
 * init.c - controllable guest init for the RandomX WHPX lightweight VM.
 *
 * Goals:
 *   1. Fully under our control (no opaque prebuilt Android init).
 *   2. Highly observable: every step prints a [RVM-INIT] marker so the host
 *      can tell exactly where the guest is and never faces a black box.
 *   3. Do the *minimum* Android-compatible first-stage work: mount /proc,
 *      /sys, /dev, scan virtio-blk partitions, then hand off to /bin/sh or
 *      a test binary from /system.
 *
 * Built statically (musl via zig cc, or gcc -static) and packed into a newc
 * cpio initramfs by the GitHub Actions workflow.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <dirent.h>
#ifndef __linux__
#error "This init must be built for Linux (glibc/musl). Use the GitHub Actions workflow."
#endif
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/sysmacros.h>

#define MARK "[RVM-INIT] "
/* Write markers directly to the serial port so they appear even when the
 * kernel console loglevel is 0. This keeps the guest observable without
 * allowing the kernel's own verbose printk flood. */
static int rvm_serial_fd = -1;
static void rvm_log_init(void) {
    rvm_serial_fd = open("/dev/ttyS0", O_WRONLY | O_CLOEXEC);
    if (rvm_serial_fd < 0) rvm_serial_fd = 2; /* fallback to stderr */
}
#define log(...) do { \
    if (rvm_serial_fd < 0) rvm_log_init(); \
    dprintf(rvm_serial_fd, MARK __VA_ARGS__); \
    dprintf(rvm_serial_fd, "\n"); \
} while (0)
#define fail(...) do { log("FATAL: " __VA_ARGS__); exit(1); } while (0)

static void read_cmdline(void) {
    char buf[8192];
    int fd = open("/proc/cmdline", O_RDONLY);
    if (fd < 0) { log("cannot open /proc/cmdline"); return; }
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n < 0) n = 0;
    buf[n] = '\0';
    log("cmdline: %s", buf);
}

static int exists(const char *path) {
    struct stat st;
    return stat(path, &st) == 0;
}

static void setup_fs(void) {
    log("setting up basic filesystems");
    if (mount("proc", "/proc", "proc", 0, NULL) != 0) log("mount /proc: %s", strerror(errno));
    if (mount("sysfs", "/sys", "sysfs", 0, NULL) != 0) log("mount /sys: %s", strerror(errno));
    if (mount("tmpfs", "/dev", "tmpfs", 0, "mode=0755") != 0) log("mount /dev: %s", strerror(errno));
    if (mount("devpts", "/dev/pts", "devpts", 0, NULL) != 0) log("mount /dev/pts: %s", strerror(errno));
    mknod("/dev/null", S_IFCHR | 0666, makedev(1, 3));
    mknod("/dev/kmsg", S_IFCHR | 0600, makedev(1, 11));
    mknod("/dev/zero", S_IFCHR | 0666, makedev(1, 5));
    mknod("/dev/random", S_IFCHR | 0666, makedev(1, 8));
    mknod("/dev/urandom", S_IFCHR | 0666, makedev(1, 9));
    /* ttyS0 major 4 minor 64 — our observability channel. */
    mknod("/dev/ttyS0", S_IFCHR | 0600, makedev(4, 64));
    rvm_log_init(); /* (re)open now that /dev/ttyS0 exists */
}

/* Enumerate /sys/block and report every block device + partition. This is
 * the exact information Android init derives from netlink uevents; printing
 * it here turns the old "black box" into a direct observation. */
static void enumerate_block(void) {
    log("enumerating block devices from /sys/block");
    DIR *d = opendir("/sys/block");
    if (!d) { log("cannot open /sys/block: %s", strerror(errno)); return; }
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') continue;
        char path[512];
        snprintf(path, sizeof(path), "/sys/block/%s/size", de->d_name);
        FILE *f = fopen(path, "r");
        char size[64] = "?";
        if (f) { if (fgets(size, sizeof(size), f) == NULL) strcpy(size, "?"); fclose(f); }
        log("block device: /dev/%-12s size(sectors)=%s", de->d_name, size);

        /* list partitions of this disk */
        snprintf(path, sizeof(path), "/sys/block/%s", de->d_name);
        DIR *pd = opendir(path);
        if (!pd) continue;
        struct dirent *pe;
        while ((pe = readdir(pd)) != NULL) {
            if (pe->d_name[0] == '.') continue;
            if (strncmp(pe->d_name, de->d_name, strlen(de->d_name)) == 0 &&
                pe->d_name[strlen(de->d_name)] >= '0' &&
                pe->d_name[strlen(de->d_name)] <= '9') {
                char ppath[512];
                snprintf(ppath, sizeof(ppath), "%s/%s/partition_name", path, pe->d_name);
                FILE *pf = fopen(ppath, "r");
                char pname[64] = "?";
                if (pf) { if (fgets(pname, sizeof(pname), pf) == NULL) strcpy(pname, "?"); fclose(pf); }
                /* strip newline */
                pname[strcspn(pname, "\r\n")] = '\0';
                log("  partition: /dev/%-12s PARTNAME=%s", pe->d_name, pname);
            }
        }
        closedir(pd);
    }
    closedir(d);
}

static int mount_super_partition(void) {
    /* The GPT on vda should produce vda1=vbmeta, vda2=super. Try to mount
     * the logical partition's metadata directly if present. */
    const char *candidates[] = {"/dev/vda2", "/dev/vda1", "/dev/sdb1", "/dev/vdb1"};
    for (unsigned i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
        if (!exists(candidates[i])) continue;
        log("found candidate partition: %s", candidates[i]);
        /* Just verify it is readable; full logical-partition mapping is the
         * next stage. Reading the first sector proves I/O works end-to-end. */
        int fd = open(candidates[i], O_RDONLY);
        if (fd < 0) { log("  open failed: %s", strerror(errno)); continue; }
        unsigned char buf[512];
        ssize_t n = read(fd, buf, sizeof(buf));
        close(fd);
        if (n == (ssize_t)sizeof(buf)) {
            log("  read OK: first bytes %02x %02x %02x %02x", buf[0], buf[1], buf[2], buf[3]);
            return 0;
        }
        log("  short read (%zd)", n);
    }
    log("no usable partition found yet");
    return -1;
}

int main(int argc, char **argv) {
    (void)argc; (void)argv;
    log("=== controllable guest init started ===");
    log("kernel: ");
    {
        FILE *f = fopen("/proc/version", "r");
        char line[512];
        if (f && fgets(line, sizeof(line), f)) {
            line[strcspn(line, "\r\n")] = '\0';
            fprintf(stderr, MARK "  %s\n", line);
        }
        if (f) fclose(f);
    }
    read_cmdline();
    setup_fs();
    enumerate_block();
    if (mount_super_partition() == 0) {
        log("block-I/O verification PASSED");
    } else {
        log("block-I/O verification INCOMPLETE (continue for diagnostics)");
    }
    log("=== init handoff: spawning shell ===");
    /* Keep the guest alive and observable. */
    execl("/bin/sh", "sh", NULL);
    execl("/sbin/sh", "sh", NULL);
    log("no shell available; sleeping");
    while (1) sleep(1);
    return 0;
}
