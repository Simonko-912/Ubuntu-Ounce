/* SPDX-License-Identifier: MIT
 *
 * Saving the root file system's changes on the SD card, so that they
 * survive restarts (k_state_dir; on the console sdmc:/switch/ubuntu-ounce/state).
 *
 * The state directory:
 *   manifest.0, manifest.1   two slots, each a complete description of what
 *                            differs from the image (rootfs.c's format) with
 *                            a generation number and a checksum;
 *   data/XX/<16 hex digits>  blobs of file contents (XX: the id's low byte).
 *                            Contents up to 256 KiB saved together share a
 *                            blob; bigger ones have one each.
 *
 * A save writes the new contents first, then the manifest into the slot
 * that does not hold the newest complete one, and only then deletes the
 * blobs nothing needs any more. Whenever the game dies, mid-write included,
 * the other slot is still complete: boot loads the newest slot whose
 * checksum holds, never a torn one, and deletes the blobs no manifest needs
 * (those of a save that did not finish). FAT32/exFAT need no rename, link
 * or permission for any of this.
 *
 * When: sync(), syncfs() and the shutdown save at once (persist_sync(1));
 * fsync() asks for a save within a second; anything else is saved 30 s
 * after the first unsaved change, by the saver thread. A save holds k_lock
 * while rootfs.c describes the changes and while it takes the result back,
 * not while it writes: a file changed meanwhile gets its own copy of the
 * bytes being written. There is no fsync per file: the PC flushes once
 * before the manifest; the console's file system commits each file when it
 * is closed (each costs milliseconds on the card).
 */
#ifdef AO_HOST
#define _GNU_SOURCE   /* syncfs */
#endif
#include "kernel.h"
#include "hooks.h"
#include "shm.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

/* rootfs.c */
struct rsave;
struct rsave *rootfs_save_prepare(uint64_t *next_blob);
const uint8_t *rootfs_save_body(const struct rsave *s, size_t *len, uint32_t *nnodes, uint32_t *ndirs);
size_t rootfs_save_njobs(const struct rsave *s);
uint64_t rootfs_save_bytes(const struct rsave *s);
void rootfs_save_job(const struct rsave *s, size_t i, const uint8_t **data, uint64_t *len, uint64_t *blob,
                     uint64_t *off, int *packed);
void rootfs_save_copy(const struct rsave *s, size_t i, uint64_t at, void *buf, size_t len);
const uint64_t *rootfs_save_blobs(const struct rsave *s, size_t *n);
void rootfs_save_finish(struct rsave *s, int ok);
uint64_t *rootfs_blobs(size_t *n);
int rootfs_load(const uint8_t *body, size_t len, uint32_t nnodes, uint32_t ndirs, int same_image);
uint64_t rootfs_image_fp(void);
size_t rootfs_mem_bytes(void);
int rootfs_is(vnode *v);
/* hostfs.c (weak: a build may leave it out) */
int hostfs_is(vnode *v) __attribute__((weak));

void persist_note_change(void);
long persist_read(uint64_t blob, uint64_t off, void *buf, size_t len);

#define SAVE_DELAY_NS (30ULL * 1000000000ULL)   /* after the first unsaved change */
#define SOON_NS 1000000000ULL                    /* after an fsync */
#define RETRY_NS (30ULL * 1000000000ULL)         /* after a failed save */
#define FROZEN_WAIT_NS (5ULL * 1000000000ULL)    /* the final save, for one under way (see persist_sync) */
#define CHUNK (4u << 20)                         /* one write() */
#define STAGE (1u << 20)                         /* small contents are gathered this much at a time */

#define M_MAGIC "NX2STAT1"
#define M_END "NX2END\0\0"
#define M_HDR 64
#define M_TRAILER 16
#define M_SEED 0x6e7832737461746eULL

static int g_on;                  /* saving */
static char g_dir[512];
static uint64_t g_gen;            /* the newest complete manifest's generation (0: none) */
static int g_slot = -1;           /* ...and its slot */
static uint64_t g_next_blob = 1;
static uint64_t g_fp;             /* the image's fingerprint */
static uint64_t g_body_hash;      /* the newest manifest's body: the same again is not written */
static uint64_t *g_live;          /* the blobs it needs, sorted (NULL: not known) */
static size_t g_nlive;
static uint64_t *g_trash;         /* blobs to delete */
static size_t g_ntrash, g_trashcap;
static int g_saving;              /* a save (or the boot's sweep) is under way */
static int g_dirty;               /* changes since the last save took its picture */
static uint64_t g_due;            /* when the saver saves (k_now_ns); 0: nothing waits */
static kcond_t g_cv;
static int g_saver;               /* the saver thread runs */
static int g_sweep;               /* the boot's sweep of unneeded blobs is to do */
static unsigned g_test_delay_ms;  /* tests on the PC: a pause after each piece written */

/* ---- small things ----------------------------------------------------------- */

static uint64_t hash64(const void *data, size_t n, uint64_t h)
{
    const uint8_t *p = data;
    h ^= 0x9e3779b97f4a7c15ULL;
    while (n >= 8) {
        uint64_t w;
        memcpy(&w, p, 8);
        h = (h ^ w) * 0xff51afd7ed558ccdULL;
        h ^= h >> 33;
        p += 8;
        n -= 8;
    }
    uint64_t w = 0;
    memcpy(&w, p, n);
    h = (h ^ w ^ ((uint64_t)n << 59)) * 0xc4ceb9fe1a85ec53ULL;
    return h ^ (h >> 33);
}

static void le_put(uint8_t *p, uint64_t v, int bytes)
{
    for (int i = 0; i < bytes; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}

static uint64_t le_get(const uint8_t *p, int bytes)
{
    uint64_t v = 0;
    for (int i = 0; i < bytes; i++)
        v |= (uint64_t)p[i] << (8 * i);
    return v;
}

static void blob_path(char *buf, size_t len, uint64_t id)
{
    snprintf(buf, len, "%s/data/%02x/%016llx", g_dir, (unsigned)(id & 0xff), (unsigned long long)id);
}

static void slot_path(char *buf, size_t len, int slot) { snprintf(buf, len, "%s/manifest.%d", g_dir, slot); }

static void test_pause(void)
{
#ifdef AO_HOST
    if (g_test_delay_ms)
        usleep(g_test_delay_ms * 1000);
#endif
}

/* Who a save is for, which says when it stops part-way (save_stops). */
enum {
    SAVE_FINAL,   /* the loader's last one (no program): never */
    SAVE_TIMER,   /* the saver thread's: when the loader is leaving, or the quit
                     gave up on the programs (the final save writes it then) */
    SAVE_SYNC,    /* a program's sync() or syncfs(), on its thread: when it is
                     killed, or the quit gave up on the programs (the thread
                     is to end; the final save writes it then) */
};

/* A save stopped part-way leaves the newest complete state as it was: its
 * blobs are nobody's, and a manifest it began is torn (boot ignores it). */
static int save_stops(int who)
{
    if (who == SAVE_TIMER)
        return k_stopping || k_frozen;
    if (who == SAVE_SYNC)
        return k_frozen || k_should_die(k_task());
    return 0;
}

/* All of p, in pieces of chunk bytes. 0, or -1 with errno (ECANCELED: the
 * save stops, save_stops). That is looked at before each piece, never
 * after the last: a manifest written to its end is a complete one, and the
 * blobs it names must then be kept. */
static int write_all(int fd, const void *data, size_t n, size_t chunk, int who)
{
    const uint8_t *p = data;
    while (n) {
        if (save_stops(who)) {
            errno = ECANCELED;
            return -1;
        }
        size_t c = n > chunk ? chunk : n;
        ssize_t w = write(fd, p, c);
        if (w < 0 && errno == EINTR)
            continue;
        if (w <= 0) {
            if (!w)
                errno = ENOSPC;
            return -1;
        }
        p += w;
        n -= (size_t)w;
        test_pause();
    }
    return 0;
}

/* ---- reading saved contents (k_lock held) -------------------------------------- */

#define FDC_N 8
static struct {
    uint64_t blob;   /* 0: free */
    int fd;
    uint64_t used;
} g_fdc[FDC_N];
static uint64_t g_fdc_tick;

static int fdc_get(uint64_t blob)
{
    int victim = 0;
    for (int i = 0; i < FDC_N; i++) {
        if (g_fdc[i].blob == blob) {
            g_fdc[i].used = ++g_fdc_tick;
            return g_fdc[i].fd;
        }
        if (!g_fdc[i].blob || (g_fdc[victim].blob && g_fdc[i].used < g_fdc[victim].used))
            victim = i;
    }
    char p[640];
    blob_path(p, sizeof(p), blob);
    int fd = open(p, O_RDONLY);
    if (fd < 0)
        return -1;
    if (g_fdc[victim].blob)
        close(g_fdc[victim].fd);
    g_fdc[victim].blob = blob;
    g_fdc[victim].fd = fd;
    g_fdc[victim].used = ++g_fdc_tick;
    return fd;
}

static void fdc_drop(uint64_t blob)
{
    for (int i = 0; i < FDC_N; i++)
        if (g_fdc[i].blob == blob) {
            close(g_fdc[i].fd);
            g_fdc[i].blob = 0;
        }
}

static void fdc_close_all(void)
{
    for (int i = 0; i < FDC_N; i++)
        if (g_fdc[i].blob) {
            close(g_fdc[i].fd);
            g_fdc[i].blob = 0;
        }
}

long persist_read(uint64_t blob, uint64_t off, void *buf, size_t len)
{
    int fd = fdc_get(blob);
    if (fd < 0 || lseek(fd, (off_t)off, SEEK_SET) < 0) {
        klog("persist: cannot read blob %016llx: %s", (unsigned long long)blob, strerror(errno));
        return -LX_EIO;
    }
    size_t done = 0;
    while (done < len) {
        ssize_t r = read(fd, (uint8_t *)buf + done, len - done);
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
            break;
        done += (size_t)r;
    }
    if (done < len)
        klog("persist: blob %016llx is shorter than it should be", (unsigned long long)blob);
    return done ? (long)done : -LX_EIO;
}

/* ---- the blobs no manifest needs --------------------------------------------- */

static void trash_add(uint64_t id)
{
    if (g_ntrash == g_trashcap) {
        size_t c = g_trashcap ? g_trashcap * 2 : 256;
        uint64_t *t = realloc(g_trash, c * sizeof(*t));
        if (!t)
            return;   /* left for the next boot's sweep */
        g_trash = t;
        g_trashcap = c;
    }
    g_trash[g_ntrash++] = id;
    fdc_drop(id);
}

/* Deletes them; k_lock held, released meanwhile. Nothing reads or writes
 * them any more: no file reads from a blob the newest state does not need,
 * and ids are never used twice. When the save they come from stops
 * (save_stops), the rest is left for the next boot's sweep. */
static void empty_trash(int who)
{
    if (!g_ntrash)
        return;
    uint64_t *t = g_trash;
    size_t n = g_ntrash, i = 0;
    g_trash = NULL;
    g_ntrash = g_trashcap = 0;
    ao_unlock(&k_lock);
    for (; i < n && !save_stops(who); i++) {
        char p[640];
        blob_path(p, sizeof(p), t[i]);
        unlink(p);
    }
    ao_lock(&k_lock);
    /* What a stopped save did not get to waits for the next save (or, at
     * the quit, for the next boot's sweep): otherwise a killed sync() would
     * leave its blobs on the card for the rest of the session. */
    if (!k_stopping && !k_frozen)
        for (; i < n; i++)
            trash_add(t[i]);
    free(t);
}

static int in_set(const uint64_t *v, size_t n, uint64_t id)
{
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (v[mid] == id)
            return 1;
        if (v[mid] < id)
            lo = mid + 1;
        else
            hi = mid;
    }
    return 0;
}

/* At boot (the saver thread, k_lock held): deletes every blob the loaded
 * state does not need: left by a save that never finished, or by a file
 * still open (or in /tmp) when the last session ended. No save runs
 * meanwhile. It stops as the saver's saves do (the next boot does the
 * rest). */
static void sweep(void)
{
    g_sweep = 0;
    while (g_saving && !save_stops(SAVE_TIMER))
        kcond_wait(&g_cv, 200000000);   /* a sync() came first */
    if (save_stops(SAVE_TIMER) || (!g_live && g_gen))
        return;   /* (what is needed is not known) */
    g_saving = 1;
    size_t nlive = g_nlive;
    uint64_t *live = nlive ? malloc(nlive * sizeof(*live)) : NULL;
    if (nlive && !live) {
        g_saving = 0;
        kcond_broadcast(&g_cv);
        return;
    }
    if (nlive)
        memcpy(live, g_live, nlive * sizeof(*live));
    ao_unlock(&k_lock);
    unsigned removed = 0;
    uint64_t *dead = NULL;
    size_t ndead = 0, cap = 0;
    for (unsigned b = 0; b < 256 && !save_stops(SAVE_TIMER); b++) {
        char d[600];
        snprintf(d, sizeof(d), "%s/data/%02x", g_dir, b);
        DIR *dp = opendir(d);
        if (!dp)
            continue;
        ndead = 0;
        struct dirent *e;
        while ((e = readdir(dp))) {
            const char *s = e->d_name;
            if (strlen(s) != 16 || strspn(s, "0123456789abcdefABCDEF") != 16)
                continue;   /* not a blob: not ours to delete */
            uint64_t id = strtoull(s, NULL, 16);
            if (in_set(live, nlive, id))
                continue;
            if (ndead == cap) {
                size_t c = cap ? cap * 2 : 64;
                uint64_t *v = realloc(dead, c * sizeof(*v));
                if (!v)
                    break;
                dead = v;
                cap = c;
            }
            dead[ndead++] = id;
        }
        closedir(dp);
        for (size_t i = 0; i < ndead && !save_stops(SAVE_TIMER); i++) {
            char p[640];
            snprintf(p, sizeof(p), "%s/%016llx", d, (unsigned long long)dead[i]);
            if (!unlink(p))
                removed++;
        }
    }
    free(dead);
    free(live);
    ao_lock(&k_lock);
    g_saving = 0;
    kcond_broadcast(&g_cv);
    if (removed)
        klog("persist: removed %u blob(s) the saved state does not need", removed);
}

/* ---- the manifest ------------------------------------------------------------ */

typedef struct {
    uint8_t *buf;
    uint64_t gen, next_blob, fp;
    const uint8_t *body;
    size_t body_len;
    uint32_t nnodes, ndirs;
} manifest;

/* 1: a complete manifest; 0: none; -1: damaged or torn. */
static int read_slot(int slot, manifest *m)
{
    memset(m, 0, sizeof(*m));
    char p[600];
    slot_path(p, sizeof(p), slot);
    int fd = open(p, O_RDONLY);
    if (fd < 0)
        return errno == ENOENT ? 0 : -1;
    struct stat st;
    if (fstat(fd, &st) || st.st_size < M_HDR + M_TRAILER || st.st_size > (1LL << 31)) {
        close(fd);
        return -1;
    }
    size_t len = (size_t)st.st_size, got = 0;
    uint8_t *b = malloc(len);
    if (!b) {
        close(fd);
        return -2;   /* not damaged: no memory to read it (persist_boot keeps it) */
    }
    while (got < len) {
        ssize_t r = read(fd, b + got, len - got);
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
            break;
        got += (size_t)r;
    }
    close(fd);
    if (!b || got != len || memcmp(b, M_MAGIC, 8) || le_get(b + 8, 4) != 1 || le_get(b + 12, 4) != M_HDR ||
        le_get(b + 40, 8) != len - M_HDR - M_TRAILER || memcmp(b + len - 8, M_END, 8)) {
        free(b);
        return -1;
    }
    size_t body_len = len - M_HDR - M_TRAILER;
    uint64_t h = hash64(b + M_HDR, body_len, hash64(b, M_HDR, M_SEED));
    if (h != le_get(b + len - M_TRAILER, 8)) {
        free(b);
        return -1;
    }
    m->buf = b;
    m->gen = le_get(b + 16, 8);
    m->next_blob = le_get(b + 24, 8);
    m->fp = le_get(b + 32, 8);
    m->body = b + M_HDR;
    m->body_len = body_len;
    m->nnodes = (uint32_t)le_get(b + 48, 4);
    m->ndirs = (uint32_t)le_get(b + 52, 4);
    return 1;
}

static int write_slot(int slot, uint64_t gen, uint64_t next_blob, const uint8_t *body, size_t len, uint32_t nnodes,
                      uint32_t ndirs, int who)
{
    if (save_stops(who)) {
        errno = ECANCELED;   /* (before the older slot is cut short for nothing) */
        return -1;
    }
    uint8_t hdr[M_HDR], tr[M_TRAILER];
    memset(hdr, 0, sizeof(hdr));
    memcpy(hdr, M_MAGIC, 8);
    le_put(hdr + 8, 1, 4);
    le_put(hdr + 12, M_HDR, 4);
    le_put(hdr + 16, gen, 8);
    le_put(hdr + 24, next_blob, 8);
    le_put(hdr + 32, g_fp, 8);
    le_put(hdr + 40, len, 8);
    le_put(hdr + 48, nnodes, 4);
    le_put(hdr + 52, ndirs, 4);
    le_put(tr, hash64(body, len, hash64(hdr, M_HDR, M_SEED)), 8);
    memcpy(tr + 8, M_END, 8);
    char p[600];
    slot_path(p, sizeof(p), slot);
    int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0)
        return -1;
    if (g_test_delay_ms)
        klog("persist: writing manifest.%d (generation %llu)", slot, (unsigned long long)gen);
    /* (The tests' pauses come in small pieces, so that a kill can land
     * in the middle.) */
    size_t chunk = g_test_delay_ms ? 4096 : CHUNK;
    int rc = write_all(fd, hdr, sizeof(hdr), chunk, who) || write_all(fd, body, len, chunk, who) ||
             write_all(fd, tr, sizeof(tr), chunk, who) || fsync(fd) ? -1 : 0;
    int e = errno;
    if (close(fd) && !rc) {
        rc = -1;
        e = errno;
    }
    /* A save that stopped leaves no torn manifest (boot would ignore it,
     * but report it as damaged). This slot never holds the newest one. */
    if (rc && e == ECANCELED)
        unlink(p);
    errno = e;
    return rc;
}

/* ---- writing contents ------------------------------------------------------------ */

static int open_blob(uint64_t id)
{
    char p[640];
    blob_path(p, sizeof(p), id);
    int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0 && errno == ENOENT) {
        char d[600];
        snprintf(d, sizeof(d), "%s/data", g_dir);
        mkdir(d, 0777);
        snprintf(d, sizeof(d), "%s/data/%02x", g_dir, (unsigned)(id & 0xff));
        mkdir(d, 0777);
        fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    }
    return fd;
}

/* Closes a blob written to; rc: how the writing went. 0, or -1 with errno. */
static int close_blob(int fd, int rc)
{
    int e = errno;
    if (close(fd) && !rc)
        return -1;
    errno = e;
    return rc;
}

/* Bytes [at, at + len) of job i into buf: from its data, or (no data: a
 * file's page cache, which stores through mappings change) copied by
 * rootfs_save_copy with k_lock held. */
static void job_copy(const struct rsave *s, size_t i, const uint8_t *data, uint64_t at, uint8_t *buf, size_t len)
{
    if (data) {
        memcpy(buf, data + at, len);
        return;
    }
    ao_lock(&k_lock);
    rootfs_save_copy(s, i, at, buf, len);
    ao_unlock(&k_lock);
}

/* All len bytes of job i to fd: its data at once, or a piece at a time
 * through stage (job_copy). 0, or -1 with errno. */
static int write_job(int fd, const struct rsave *s, size_t i, const uint8_t *data, uint64_t len, uint8_t *stage,
                     int who)
{
    if (data)
        return write_all(fd, data, len, CHUNK, who);
    if (!stage) {
        errno = ENOMEM;
        return -1;
    }
    for (uint64_t at = 0; at < len;) {
        size_t c = len - at < STAGE ? (size_t)(len - at) : STAGE;
        if (save_stops(who)) {
            errno = ECANCELED;
            return -1;
        }
        job_copy(s, i, NULL, at, stage, c);
        if (write_all(fd, stage, c, CHUNK, who))
            return -1;
        at += c;
    }
    return 0;
}

/* The save's contents (no k_lock): the small ones gathered into packs,
 * then each big one. 0, or -1 with errno. */
static int write_blobs(const struct rsave *s, int who)
{
    size_t n = rootfs_save_njobs(s);
    const uint8_t *data;
    uint64_t len, blob, off;
    int packed, rc = 0, fd = -1;
    uint64_t pack = 0;
    uint8_t *stage = malloc(STAGE);
    size_t used = 0;
    for (size_t i = 0; i < n && !rc; i++) {
        rootfs_save_job(s, i, &data, &len, &blob, &off, &packed);
        if (!packed)
            continue;
        if (blob != pack) {
            if (fd >= 0) {
                if (used)
                    rc = write_all(fd, stage, used, CHUNK, who);
                used = 0;
                rc = close_blob(fd, rc);
                fd = -1;
                if (rc)
                    break;
            }
            pack = blob;
            if ((fd = open_blob(pack)) < 0) {
                rc = -1;
                break;
            }
        }
        if (stage && len <= STAGE) {
            if (used + len > STAGE) {
                rc = write_all(fd, stage, used, CHUNK, who);
                used = 0;
            }
            job_copy(s, i, data, 0, stage + used, len);
            used += len;
        } else {
            if (used)
                rc = write_all(fd, stage, used, CHUNK, who);
            used = 0;
            if (!rc)
                rc = write_job(fd, s, i, data, len, stage, who);
        }
    }
    if (fd >= 0) {
        if (!rc && used)
            rc = write_all(fd, stage, used, CHUNK, who);
        rc = close_blob(fd, rc);
    }
    for (size_t i = 0; i < n && !rc; i++) {
        rootfs_save_job(s, i, &data, &len, &blob, &off, &packed);
        if (packed)
            continue;
        if ((fd = open_blob(blob)) < 0) {
            rc = -1;
            break;
        }
        rc = close_blob(fd, write_job(fd, s, i, data, len, stage, who));
    }
    free(stage);
    return rc;
}

/* Blobs out before the manifest that names them: one flush for all (the PC;
 * the console's file system commits a file as it is closed). */
static void flush_card(void)
{
#ifdef AO_HOST
    int fd = open(g_dir, O_RDONLY);
    if (fd >= 0) {
        syncfs(fd);
        close(fd);
    }
#endif
}

/* ---- a save --------------------------------------------------------------------- */

/* k_lock held (released while writing); who: SAVE_*. 0 when the state is
 * saved. */
static int do_save(int who)
{
    uint64_t t0 = k_now_ns();
    g_saving = 1;
    g_dirty = 0;
    g_due = 0;
    uint64_t first = g_next_blob, next = g_next_blob;
    struct rsave *s = rootfs_save_prepare(&next);
    if (!s) {
        klog("persist: out of memory describing the changes; trying again later");
        g_dirty = 1;
        g_due = k_now_ns() + RETRY_NS;
        g_saving = 0;
        kcond_broadcast(&g_cv);
        return -1;
    }
    size_t len;
    uint32_t nnodes, ndirs;
    const uint8_t *body = rootfs_save_body(s, &len, &nnodes, &ndirs);
    uint64_t bh = hash64(body, len, M_SEED);
    size_t njobs = rootfs_save_njobs(s);
    uint64_t bytes = rootfs_save_bytes(s);
    if (!njobs && g_slot >= 0 && bh == g_body_hash) {
        /* The newest manifest says all of it already (changes in /tmp). */
        rootfs_save_finish(s, 1);
        g_saving = 0;
        kcond_broadcast(&g_cv);
        return 0;
    }
    int slot = g_slot == 0 ? 1 : 0;
    uint64_t gen = g_gen + 1;
    int loud = bytes >= (1u << 20) || njobs >= 1000 || g_test_delay_ms;
    if (loud)
        klog("persist: saving generation %llu: %zu file(s), %.1f MiB", (unsigned long long)gen, njobs,
             (double)bytes / 1048576.0);
    ao_unlock(&k_lock);
    int rc = write_blobs(s, who);
    if (!rc) {
        flush_card();
        rc = write_slot(slot, gen, next, body, len, nnodes, ndirs, who);
    }
    int err = errno;
    ao_lock(&k_lock);
    if (!rc) {
        size_t nb;
        const uint64_t *live = rootfs_save_blobs(s, &nb);
        /* What the last state needed and this one does not goes. */
        for (size_t i = 0; g_live && i < g_nlive; i++)
            if (!in_set(live, nb, g_live[i]))
                trash_add(g_live[i]);
        free(g_live);
        g_live = malloc((nb ? nb : 1) * sizeof(*g_live));
        g_nlive = g_live ? nb : 0;
        if (g_live && nb)
            memcpy(g_live, live, nb * sizeof(*g_live));
        g_gen = gen;
        g_slot = slot;
        g_body_hash = bh;
    } else {
        /* What it wrote is nobody's. */
        for (uint64_t id = first; id < next; id++)
            trash_add(id);
        g_dirty = 1;
        uint64_t retry = k_now_ns() + RETRY_NS;
        if (!g_due || g_due > retry)
            g_due = retry;
    }
    g_next_blob = next;
    rootfs_save_finish(s, !rc);
    uint64_t ms = (k_now_ns() - t0) / 1000000ULL;
    if (rc && err == ECANCELED)
        klog("persist: generation %llu was not finished: %s", (unsigned long long)gen,
             who == SAVE_SYNC ? "the program that asked for it is ending" : "the loader is leaving");
    else if (rc)
        klog("persist: saving generation %llu failed: %s; the last saved state stays (trying again in 30 s)",
             (unsigned long long)gen, strerror(err));
    else if (loud || ms >= 2000)
        klog("persist: saved generation %llu in manifest.%d: %zu file(s), %.1f MiB, %llu ms; file contents in "
             "memory: %.1f MiB",
             (unsigned long long)gen, slot, njobs, (double)bytes / 1048576.0, (unsigned long long)ms,
             (double)rootfs_mem_bytes() / 1048576.0);
    g_saving = 0;
    kcond_broadcast(&g_cv);
    empty_trash(who);
    return rc;
}

void persist_note_change(void)
{
    if (!g_on)
        return;
    g_dirty = 1;
    if (!g_due)
        g_due = k_now_ns() + SAVE_DELAY_NS;
}

void persist_sync(int wait)
{
    /* sync(), syncfs() and the final save: stores made through shared
     * mappings first (shm.c: the root file system's page caches are looked
     * at, /mnt/sd's written back, with or without a state directory). */
    if (wait)
        shm_flush_all(SHM_FLUSH_QUIT);
    if (!g_on)
        return;
    if (!wait) {
        if (g_dirty) {
            uint64_t soon = k_now_ns() + SOON_NS;
            if (!g_due || g_due > soon)
                g_due = soon;
        }
        return;
    }
    /* A save under way may have taken its picture before the caller's
     * changes: wait for it, then save again. */
    task *t = k_task();
    uint64_t give_up = 0;
    while (g_saving) {
        if (k_should_die(t))
            return;
        if (!t && k_frozen) {
            /* The final save, after the quit gave up on the programs: the
             * save under way stops at its next piece (save_stops), unless
             * its thread is stuck in the card or was paused. */
            uint64_t now = k_now_ns();
            if (!give_up) {
                give_up = now + FROZEN_WAIT_NS;
            } else if (now >= give_up) {
                klog("persist: a save is still under way %llu s into the shutdown: the last changes are not saved",
                     FROZEN_WAIT_NS / 1000000000ULL);
                return;
            }
        }
        kcond_wait(&g_cv, 200000000);
    }
    if (g_dirty)
        do_save(t ? SAVE_SYNC : SAVE_FINAL);
}

static void saver_main(void *arg)
{
    (void)arg;
    ao_lock(&k_lock);
    g_saver = 1;
    if (g_sweep)
        sweep();
    while (!k_stopping) {
        /* (None once the quit gave up on the programs: the final save
         * comes.) */
        if (!g_saving && g_dirty && g_due && k_now_ns() >= g_due && !k_frozen) {
            do_save(SAVE_TIMER);
            continue;
        }
        kcond_wait(&g_cv, 200000000);
    }
    g_saver = 0;
    kcond_broadcast(&g_cv);
    ao_unlock(&k_lock);
}

/* With k_lock not held (k_shutdown_run), after the final persist_sync(1). */
static void persist_shutdown(void *arg)
{
    (void)arg;
    ao_lock(&k_lock);
    kcond_broadcast(&g_cv);
    uint64_t end = k_now_ns() + 3000000000ULL;
    while (g_saver && k_now_ns() < end)
        kcond_wait(&g_cv, 50000000);
    fdc_close_all();
    ao_unlock(&k_lock);
}

/* ---- boot ---------------------------------------------------------------------- */

int persist_boot(void)
{
    kcond_init(&g_cv);
    if (!k_state_dir || !k_state_dir[0])
        return 0;
    snprintf(g_dir, sizeof(g_dir), "%s", k_state_dir);
    size_t l = strlen(g_dir);
    while (l > 1 && g_dir[l - 1] == '/' && g_dir[l - 2] != ':')
        g_dir[--l] = 0;
    mkdir(g_dir, 0777);
    struct stat st;
    if (stat(g_dir, &st) || !S_ISDIR(st.st_mode)) {
        klog("persist: %s is not a directory: changes will not be saved", g_dir);
        return -1;
    }
#ifdef AO_HOST
    const char *td = getenv("AO_PERSIST_TEST_DELAY");
    if (td)
        g_test_delay_ms = (unsigned)atoi(td);
#endif
    g_fp = rootfs_image_fp();
    uint64_t t0 = k_now_ns();
    manifest m[2];
    int got[2] = {read_slot(0, &m[0]), read_slot(1, &m[1])};
    if (got[0] == -2 || got[1] == -2) {
        /* A manifest that could not even be read must not be taken for a
         * damaged one: the older slot would be loaded, the newest's blobs
         * swept, and the next save would go over it. */
        klog("persist: out of memory reading the saved state: it is not applied, and nothing is saved this time");
        free(m[0].buf);
        free(m[1].buf);
        k_on_shutdown(persist_shutdown, NULL);
        return -1;
    }
    for (int i = 0; i < 2; i++)
        if (got[i] < 0)
            klog("persist: manifest.%d is incomplete or damaged: ignored", i);
    int order[2] = {0, 1};
    if (got[1] > 0 && (got[0] <= 0 || m[1].gen > m[0].gen)) {
        order[0] = 1;
        order[1] = 0;
    }
    int loaded = -1, bad = 0;
    for (int k = 0; k < 2 && loaded < 0; k++) {
        int i = order[k];
        if (got[i] <= 0)
            continue;
        int same = m[i].fp == g_fp;
        if (!same)
            klog("persist: the image is not the one these changes were saved over: they are applied by path");
        int rc = rootfs_load(m[i].body, m[i].body_len, m[i].nnodes, m[i].ndirs, same);
        if (rc == -2) {
            /* Applied in part: a save would replace the saved state with
             * what is missing, and the older slot is no answer (it would go
             * over this one, and be saved over the newest). */
            klog("persist: out of memory applying manifest.%d (generation %llu): some saved changes are missing "
                 "this time, and nothing is saved (the saved state stays for the next start)",
                 i, (unsigned long long)m[i].gen);
            free(m[0].buf);
            free(m[1].buf);
            /* Files of the part applied read their contents from blobs:
             * the shutdown closes the cached blob files. */
            k_on_shutdown(persist_shutdown, NULL);
            return -1;
        }
        if (rc) {
            klog("persist: manifest.%d (generation %llu) does not make sense: not loaded", i,
                 (unsigned long long)m[i].gen);
            bad++;
            continue;
        }
        loaded = i;
    }
    if (loaded >= 0) {
        g_gen = m[loaded].gen;
        g_slot = loaded;
        g_next_blob = m[loaded].next_blob ? m[loaded].next_blob : 1;
        g_body_hash = hash64(m[loaded].body, m[loaded].body_len, M_SEED);
        g_live = rootfs_blobs(&g_nlive);
        g_sweep = g_live != NULL;
        klog("persist: loaded generation %llu from %s/manifest.%d: %u node(s), %u directorie(s), %zu blob(s), "
             "%llu ms",
             (unsigned long long)g_gen, g_dir, loaded, m[loaded].nnodes, m[loaded].ndirs, g_nlive,
             (unsigned long long)((k_now_ns() - t0) / 1000000ULL));
    } else if (bad || (got[0] < 0 && got[1] < 0)) {
        /* Nothing usable, but something was there: keep it for a person to
         * look at rather than save over it. */
        klog("persist: no usable saved state in %s: nothing is saved this time (move the directory away to "
             "start again)",
             g_dir);
        free(m[0].buf);
        free(m[1].buf);
        return -1;
    } else {
        /* Nothing saved yet, or the first save never finished. */
        g_sweep = 1;
        klog("persist: saving changes in %s", g_dir);
    }
    free(m[0].buf);
    free(m[1].buf);
    g_on = 1;
    kplat_service_thread(saver_main, NULL);
    k_on_shutdown(persist_shutdown, NULL);
    return 0;
}

/* ---- statfs ---------------------------------------------------------------------- */

#define OVERLAYFS_SUPER_MAGIC 0x794c7630
#define MSDOS_SUPER_MAGIC 0x4d44

long persist_statfs(task *t, uint64_t nr, const uint64_t a[6], int *handled)
{
    *handled = 0;
    if (!g_on && !k_hostfs_dir)
        return 0;
    vnode *vn = NULL;
    if (nr == NR_statfs) {
        char path[K_PATH_MAX];
        int r = strncpy_from_user(path, a[0], sizeof(path));
        if (!r)
            r = -LX_ENOENT;
        if (r >= 0)
            r = vfs_lookup(t, LX_AT_FDCWD, path, 1, &vn);
        if (r < 0) {
            *handled = 1;
            return r;
        }
    } else {
        kfile *f = fd_get(t, (int)a[0]);
        if (!f) {
            *handled = 1;
            return -LX_EBADF;
        }
        vn = vn_get(f->vn);
        kfile_put(f);
        if (!vn)
            return 0;   /* pipes and sockets: the core's answer */
    }
    const char *host = NULL;
    uint64_t type = 0;
    if (g_on && rootfs_is(vn)) {
        host = g_dir;
        type = OVERLAYFS_SUPER_MAGIC;
    } else if (k_hostfs_dir && hostfs_is && hostfs_is(vn)) {
        host = k_hostfs_dir;
        type = MSDOS_SUPER_MAGIC;
    }
    vn_put(vn);
    struct statvfs sv;
    if (!host || statvfs(host, &sv))
        return 0;
    uint64_t unit = sv.f_frsize ? sv.f_frsize : sv.f_bsize ? sv.f_bsize : 1;
    uint64_t st[15];
    memset(st, 0, sizeof(st));
    st[0] = type;
    st[1] = 4096;                                   /* f_bsize */
    st[2] = (uint64_t)sv.f_blocks * unit / 4096;   /* f_blocks */
    st[3] = (uint64_t)sv.f_bfree * unit / 4096;    /* f_bfree */
    st[4] = (uint64_t)sv.f_bavail * unit / 4096;   /* f_bavail */
    st[5] = 1 << 24;                                /* f_files: FAT has no inode table */
    st[6] = 1 << 23;                                /* f_ffree */
    st[7] = type == MSDOS_SUPER_MAGIC ? 0xb301 : 0x801;   /* f_fsid */
    st[8] = 255;                                    /* f_namelen */
    st[9] = 4096;                                   /* f_frsize */
    *handled = 1;
    return copy_to_user(a[1], st, 120) ? -LX_EFAULT : 0;
}
