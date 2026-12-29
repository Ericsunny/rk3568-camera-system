#define _GNU_SOURCE
#include "volume.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>

static uint64_t mono_ms(void)
{
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t)) abort();
    return (uint64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

int volume_ready(struct volume_policy *p, uint64_t now)
{
    if (now < p->sampled_ms || now - p->sampled_ms > 2 * VOL_INTERVAL_MS) {
        p->state = VOL_UNKNOWN;
        p->consecutive = 0;
        p->free_mb = -1;
    }
    return p->state == VOL_READY;
}

void volume_update(struct volume_policy *p, enum volume_check check, long mb,
                   uint64_t at, int probed)
{
    volume_ready(p, at);
    p->sampled_ms = at;
    p->free_mb = check == VOL_OK ? mb : -1;
    if (check != VOL_OK || mb < 0) {
        if (mb == 0) p->low_latched = 1;
        p->state = check == VOL_LOST ? VOL_UNKNOWN : VOL_FAILED;
        p->consecutive = 0;
    } else if ((unsigned long)mb < p->minimum ||
               (p->low_latched && (unsigned long)mb < VOL_RESUME(p->minimum))) {
        p->low_latched = 1;
        p->consecutive = 0;
        if (p->state != VOL_UNKNOWN && p->state != VOL_FAILED) p->state = VOL_LOW;
    } else if (p->state != VOL_READY) {
        if (!probed) {
            p->state = VOL_FAILED;
            p->consecutive = 0;
        } else if (p->state == VOL_LOW || ++p->consecutive >= 2) {
            p->state = VOL_READY;
            p->low_latched = 0;
            p->consecutive = 0;
        }
    }
}

/* mnt_id also distinguishes a bind mount of the very same inode. Available
 * via fdinfo on the target's pre-statx-mount-id kernel. Fail closed if absent. */
static int identify(int fd, char id[96], unsigned long *mount_id)
{
    struct stat st;
    if (fstat(fd, &st) || !S_ISDIR(st.st_mode) || st.st_uid != geteuid() ||
        (st.st_mode & 0077)) return -1;
    char path[64], line[160];
    snprintf(path, sizeof path, "/proc/self/fdinfo/%d", fd);
    FILE *f = fopen(path, "re");
    if (!f) return -1;
    unsigned long mount = 0;
    while (fgets(line, sizeof line, f))
        if (sscanf(line, "mnt_id: %lu", &mount) == 1) break;
    if (fclose(f) || !mount) return -1;
    if (mount_id) *mount_id = mount;
    int n = snprintf(id, 96, "%lu/%llu/%llu", mount,
                     (unsigned long long)st.st_dev, (unsigned long long)st.st_ino);
    return n > 0 && n < 96 ? 0 : -1;
}

static int directory_fd(const char *path)
{
    return open(path, O_DIRECTORY | O_CLOEXEC | O_RDONLY | O_NOFOLLOW);
}

int volume_matches_fd(int fd, const char *identity)
{
    char id[96];
    return !identify(fd, id, NULL) && !strcmp(id, identity);
}

int volume_same_mount(int parent, int child)
{
    char id[96];
    unsigned long a, b;
    return !identify(parent, id, &a) && !identify(child, id, &b) && a == b;
}

int volume_same(const char *directory, const char *identity)
{
    int fd = directory_fd(directory);
    if (fd < 0) return 0;
    int match = volume_matches_fd(fd, identity);
    close(fd);
    return match;
}

static int probe(int fd)
{
    char name[64], done[80], byte;
    snprintf(name, sizeof name, ".probe-%ld-%llu", (long)getpid(), (unsigned long long)mono_ms());
    snprintf(done, sizeof done, "%s.done", name);
    int tmp = openat(fd, name, O_CLOEXEC | O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (tmp < 0) return -1;
    int bad = write(tmp, "1", 1) != 1 || fdatasync(tmp);
    if (close(tmp)) bad = 1;
    int moved = !bad && !volume_publish(fd, name, done);
    if (!moved || fsync(fd)) bad = 1;
    if (!bad) {
        int check = openat(fd, done, O_CLOEXEC | O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
        if (check < 0) bad = 1;
        else {
            if (read(check, &byte, 1) != 1 || byte != '1') bad = 1;
            if (close(check)) bad = 1;
        }
    }
    if (unlinkat(fd, moved ? done : name, 0) || fsync(fd)) bad = 1;
    return bad ? -1 : 0;
}

/* fstatvfs and even the old mount identity can survive SD removal. Check
 * both the configured block alias and the original kernel device object. */
static uint64_t block_inode(const struct volume *v)
{
    struct stat dir, dev, block;
    char sys[80];
    if (fstat(v->fd, &dir) || stat(v->uuid_path, &dev) ||
        !S_ISBLK(dev.st_mode) || dev.st_rdev != dir.st_dev) return 0;
    snprintf(sys, sizeof sys, "/sys/dev/block/%u:%u", major(dir.st_dev), minor(dir.st_dev));
    return stat(sys, &block) ? 0 : block.st_ino;
}

int volume_attached(const struct volume *v)
{
    /* The run can be renamed even on fixed storage. Only the device
     * object check is SD-specific. Never reopen the path for writing. */
    return (!v->block_inode || block_inode(v) == v->block_inode) &&
           volume_same(v->directory, v->identity);
}

static enum volume_check inspect(struct volume *v, long *mb)
{
    struct statvfs fs;
    if (!volume_attached(v)) return v->block_inode ? VOL_DETACHED : VOL_LOST;
    if (fstatvfs(v->fd, &fs))
        return errno == EIO || errno == EROFS ? VOL_ERROR : VOL_LOST;
    if (fs.f_flag & ST_RDONLY) return v->block_inode ? VOL_DETACHED : VOL_ERROR;
    if (fs.f_files && !fs.f_favail) return VOL_ERROR;
    if (!fs.f_frsize || fs.f_bavail > UINT64_MAX / fs.f_frsize) return VOL_LOST;
    *mb = (long)((uint64_t)fs.f_bavail * fs.f_frsize / (1024 * 1024));
    if (!fs.f_bavail) return VOL_ERROR;
    return VOL_OK;
}

int volume_open(struct volume *v, const char *directory, unsigned minimum)
{
    return volume_open_at(v,directory,minimum,-1,NULL);
}

int volume_open_at(struct volume *v, const char *directory, unsigned minimum, int pinned,
                   const char *expected)
{
    *v = (struct volume){.fd = -1, .wake = -1};
    if (strlen(directory) >= sizeof v->directory || minimum > INT_MAX - 1100) return -1;
    strcpy(v->directory, directory);
    v->fd = pinned < 0 ? directory_fd(directory) : fcntl(pinned,F_DUPFD_CLOEXEC,0);
    if (v->fd < 0) return -1;
    long mb;
    uint64_t at = mono_ms();
    const char *mode = getenv("CAMERA_STORAGE");
    if (mode ? !strcmp(mode, "sd") : getenv("CAMERA_RETENTION_ROOT") != NULL) {
        const char *uuid = getenv("CAMERA_SD_UUID");
        if (!uuid || strlen(uuid) != 36 || strchr(uuid, '/')) goto fail;
        snprintf(v->uuid_path, sizeof v->uuid_path, "/dev/disk/by-uuid/%s", uuid);
        v->block_inode = block_inode(v);
        if (!v->block_inode) goto fail;
    }
    if (identify(v->fd, v->identity, NULL) || (expected && strcmp(expected,v->identity)) ||
        inspect(v, &mb) != VOL_OK || probe(v->fd) ||
        mono_ms() - at > 2 * VOL_INTERVAL_MS || pthread_mutex_init(&v->lock, NULL)) goto fail;
    v->policy = (struct volume_policy){.state = VOL_READY, .minimum = minimum, .sampled_ms = at};
    volume_update(&v->policy, VOL_OK, mb, at, 1);
    return 0;
fail:
    close(v->fd);
    v->fd = -1;
    return -1;
}

long volume_space(struct volume *v, uint64_t now, int *allowed)
{
    pthread_mutex_lock(&v->lock);
    /* A newer result may have arrived between the caller's clock read and lock. */
    if (now < v->policy.sampled_ms) now = v->policy.sampled_ms;
    int ok = volume_ready(&v->policy, now);
    long mb = v->policy.free_mb;
    pthread_mutex_unlock(&v->lock);
    if (allowed) *allowed = ok;
    return mb;
}

/* A writer failure fences both in-flight samples and queued new segments.
 * Protocol, lock and queue errors do not describe the medium. */
int volume_fault(struct volume *v, int error, const char *stage)
{
    int space = error == ENOSPC || error == EDQUOT;
    int lost = error == ENODEV || error == ENXIO || error == ESTALE || error == EROFS;
    if (!v || (!space && !lost && error != EIO)) return 0;
    pthread_mutex_lock(&v->lock);
    ++v->fault_seq;
    if (!v->first_error) v->first_error = error;
    if (lost && v->block_inode) v->detached = 1;
    if (space) v->policy.low_latched = 1;
    /* A later quota error must not shorten recovery from a media error. */
    int pressure = space && !v->detached &&
                   (v->policy.state == VOL_READY || v->policy.state == VOL_LOW);
    v->policy.state = pressure ? VOL_LOW : VOL_FAILED;
    v->policy.consecutive = 0;
    v->policy.free_mb = -1;
    v->policy.sampled_ms = mono_ms();
    pthread_mutex_unlock(&v->lock);
    fprintf(stderr, "volume write failure stage=%s errno=%d\n", stage, error);
    return 1;
}

int volume_sample(struct volume *v)
{
    pthread_mutex_lock(&v->lock);
    struct volume_policy prior = v->policy;
    uint64_t seq = v->fault_seq;
    int detached = v->detached;
    pthread_mutex_unlock(&v->lock);
    uint64_t at = mono_ms();
    long mb = -1;
    enum volume_check check = detached ? VOL_DETACHED : inspect(v, &mb);
    /* Zero available blocks on an otherwise verified mount is pressure.
     * Preserve the low watermark so the managed cleaner can still run. */
    if (check == VOL_ERROR && mb == 0 && prior.minimum) check = VOL_OK;
    int tested = 0;
    if (check == VOL_OK && !volume_ready(&prior, at) &&
        mb >= (long)(prior.low_latched ? VOL_RESUME(prior.minimum) : prior.minimum)) {
        tested = !probe(v->fd);
        check = tested ? inspect(v, &mb) : VOL_ERROR;
    }
    pthread_mutex_lock(&v->lock);
    if (seq != v->fault_seq) {
        pthread_mutex_unlock(&v->lock);
        return 0;
    }
    if (check == VOL_DETACHED) v->detached = 1;
    volume_update(&v->policy, check, mb, at, tested);
    volume_ready(&v->policy, mono_ms());
    struct volume_policy next = v->policy;
    if (prior.state == VOL_READY && next.state != VOL_READY) ++v->fault_seq;
    if (next.state == VOL_READY) v->first_error = 0;
    pthread_mutex_unlock(&v->lock);
    if (next.state != prior.state)
        fprintf(stderr, "volume transition=%d->%d mb=%ld sample_ms=%llu\n",
                prior.state, next.state, next.free_mb, (unsigned long long)at);
    return next.state == VOL_READY;
}

static void *sampler(void *arg)
{
    struct volume *v = arg;
    struct pollfd p = {.fd = v->wake, .events = POLLIN};
    for (;;) {
        int n = poll(&p, 1, VOL_INTERVAL_MS);
        if (n < 0 && errno == EINTR) continue;
        if (n != 0) break;
        volume_sample(v);
    }
    return NULL;
}

/* The recorder owns one static volume. No camera buffers in the sampler. */
int volume_monitor(struct volume *v)
{
    if (v->wake >= 0) return -1;
    v->wake = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (v->wake < 0) return -1;
    if (!pthread_create(&v->thread, NULL, sampler, v)) return 0;
    close(v->wake);
    v->wake = -1;
    return -1;
}

int volume_close(struct volume *v)
{
    if (v->wake >= 0) {
        struct timespec deadline;
        if (clock_gettime(CLOCK_REALTIME, &deadline)) return -1;
        deadline.tv_sec += 2;
        int rc;
        do { rc = eventfd_write(v->wake, 1); } while (rc && errno == EINTR);
        if (rc || pthread_timedjoin_np(v->thread, NULL, &deadline)) return -1;
        close(v->wake);
        v->wake = -1;
    }
    if (pthread_mutex_destroy(&v->lock)) return -1;
    int fd = v->fd;
    v->fd = -1;
    return close(fd);
}

static const char *leaf(const char *path)
{
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

int volume_unused(int dirfd, const char *base)
{
    static const char *const suffix[] = {
        ".part", ".packets.part", ".pending.json", ".h264", ".packets.csv",
        ".json", ".mp4", ".pending.mp4", ".delivery.json", ".delivery.json.part",
        ".retiring", ".keep"
    };
    char name[256];
    struct stat st;
    for (size_t i = 0; i < sizeof suffix / sizeof suffix[0]; ++i) {
        int n = snprintf(name, sizeof name, "%s%s", leaf(base), suffix[i]);
        if (n < 0 || n >= (int)sizeof name) { errno = ENAMETOOLONG; return 0; }
        if (!fstatat(dirfd, name, &st, AT_SYMLINK_NOFOLLOW)) { errno = EEXIST; return 0; }
        if (errno != ENOENT) return 0;
    }
    return 1;
}

FILE *volume_create(int dirfd, const char *path)
{
    int fd = openat(dirfd, leaf(path), O_WRONLY | O_CLOEXEC | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (fd < 0) return NULL;
    FILE *f = fdopen(fd, "w");
    if (!f) { int error = errno; close(fd); errno = error; }
    return f;
}

int volume_publish(int dirfd, const char *source, const char *dest)
{
    return (int)syscall(SYS_renameat2, dirfd, leaf(source), dirfd, leaf(dest), RENAME_NOREPLACE);
}
