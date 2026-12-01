/* SPDX-License-Identifier: MIT
 *
 * The root file system: an in-memory tree filled lazily from the read-only
 * lximg image (tools/mklximg.py writes it; its format is described there).
 *
 *   - A directory reads its entries from the image the first time it is
 *     looked into; from then on the tree in memory is the truth, so files
 *     can be created, renamed and deleted anywhere.
 *   - A file's contents are in one of three places: the image, until it is
 *     first changed; memory, from then on; and, once persist.c has saved
 *     them, a blob in the state directory, which they are read from after
 *     the memory copy is dropped (at once for big files; small ones stay
 *     while they are few). A save writing a file out shares its memory
 *     with it: a change to the part being written copies it first.
 *   - Hard links in the image share one node.
 *
 * What differs from the image is tracked for persist.c, which saves it as a
 * manifest that rootfs_save_prepare describes and rootfs_load applies at
 * boot. Nothing below /tmp and /run is saved (both are tmpfs on Ubuntu).
 *
 * The manifest's body (persist.c adds a header and a checksum; integers are
 * little-endian):
 *   'N' records first, one for each node it names, numbered from 1:
 *     u8 'N', u32 number, u8 origin (0 new, 1 the image's),
 *     u8 contents (0 none, or the image's; 1 a blob; 2 a symlink's target;
 *       3 empty where the image has contents), u64 inode number,
 *     [image] u32 image inode, u16 length (0xffff: unknown), the node's path
 *       in the image ("usr/bin"; "" for the root),
 *     u32 mode, uid, gid, nlink, s64 atime, mtime, ctime, u64 size, rdev,
 *     [blob] u64 blob, u64 offset in it    [target] u16 length, the target
 *   then 'D' records, one for each directory whose entries differ:
 *     u8 'D', u32 the directory's number, u8 flags (1: the whole list;
 *       0: changes to the image's entries), u32 count, count x (u8 length,
 *       name, u32 node number), u32 removed, removed x (u8 length, name):
 *       the image's entries that are gone.
 * An image node is found by its inode number when the manifest was made
 * over this very image, by its path otherwise (a new image keeps the
 * changes made over the old one, as overlayfs would).
 *
 * A file mapped MAP_SHARED gets a page cache (shm.h). While only read-only
 * mappings show it, it holds the pages they show (a 4 KiB window of a big
 * file costs 4 KiB), and the contents stay where they were (buf, a blob or
 * the image), which nothing changes meanwhile. A mapping that may write,
 * a write() or a truncation makes it whole first (pc_complete: the same
 * cost as a file's first write without one, which reads it all into
 * memory): from then on the contents are the pages every mapping shows,
 * read() and write() use them, and a save copies them, a piece at a time
 * (rootfs_save_copy). Stores made through mappings say nothing, so the
 * cache's hash is compared with the last one known (at msync, when the last
 * mapping that may write goes, every 30 s while one exists, at sync() and
 * at the quit), when a writable mapping has shown it since: a change has
 * the file saved, an unchanged one costs no blob. A cache whose file
 * nothing maps stays while such caches take PC_KEEP bytes at most
 * (fontconfig's and the icon caches are mapped by every program), the
 * least recently used going first, as soon as its contents can be had
 * again (from the image, a blob, or buf).
 */
#include "kernel.h"
#include "hooks.h"
#include "shm.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* persist.c's side. Without persist.c (these weak defaults) nothing is saved. */
void persist_note_change(void);
long persist_read(uint64_t blob, uint64_t off, void *buf, size_t len);

__attribute__((weak)) void persist_note_change(void) {}
__attribute__((weak)) long persist_read(uint64_t blob, uint64_t off, void *buf, size_t len)
{
    (void)blob;
    (void)off;
    (void)buf;
    (void)len;
    return -LX_EIO;
}

/* ---- the image -------------------------------------------------------- */

#pragma pack(push, 1)
typedef struct {
    uint8_t magic[8];
    uint32_t version, count;
    uint64_t inode_off, dirent_off, str_off, data_off, total;
    uint32_t root, reserved;
} lx_hdr;
typedef struct {
    uint32_t mode, uid, gid, nlink;
    uint64_t size;
    int64_t mtime;
    uint64_t where, reserved;
} lx_inode;
typedef struct {
    uint32_t name_off;
    uint16_t name_len, pad;
    uint32_t ino, reserved;
} lx_dirent;
#pragma pack(pop)

static FILE *g_img;
static ao_lock_t g_img_lock;
static lx_hdr g_hdr;
static lx_inode *g_inodes;
static lx_dirent *g_dirents;
static char *g_strings;
static uint64_t g_ndirents, g_strsize;

static long img_pread(void *buf, size_t len, uint64_t off)
{
    ao_lock(&g_img_lock);
    long r = -LX_EIO;
    if (fseeko(g_img, (off_t)off, SEEK_SET) == 0)
        r = (long)fread(buf, 1, len, g_img);
    ao_unlock(&g_img_lock);
    return r;
}

static void *img_load(uint64_t off, uint64_t len)
{
    void *p = malloc(len ? len : 1);
    if (p && img_pread(p, len, off) != (long)len) {
        free(p);
        return NULL;
    }
    return p;
}

/* The image's tree upwards, for the paths of image nodes in a manifest:
 * an inode's directory, and the entry that names it. */
static uint32_t *g_img_dir, *g_img_dent;

static int img_index(void)
{
    if (g_img_dir)
        return 0;
    uint32_t *dir = calloc((size_t)g_hdr.count + 1, sizeof(*dir));
    uint32_t *dent = calloc((size_t)g_hdr.count + 1, sizeof(*dent));
    if (!dir || !dent) {
        free(dir);
        free(dent);
        return -1;
    }
    for (uint32_t ino = 1; ino <= g_hdr.count; ino++) {
        const lx_inode *li = &g_inodes[ino - 1];
        if (!LX_S_ISDIR(li->mode))
            continue;
        for (uint64_t k = 0; k < li->size && li->where + k < g_ndirents; k++) {
            uint32_t c = g_dirents[li->where + k].ino;
            if (c && c <= g_hdr.count && !dir[c] && c != g_hdr.root) {
                dir[c] = ino;
                dent[c] = (uint32_t)(li->where + k);
            }
        }
    }
    g_img_dir = dir;
    g_img_dent = dent;
    return 0;
}

/* An image inode's path, "a/b" ("" for the root): its length, or -1. */
static int img_path(uint32_t ino, char *buf, size_t len)
{
    if (img_index() || len < 2)
        return -1;
    size_t pos = len - 1;
    buf[pos] = 0;
    for (int guard = 0; ino != g_hdr.root; guard++) {
        if (guard > 1024 || !ino || ino > g_hdr.count || !g_img_dir[ino])
            return -1;
        const lx_dirent *e = &g_dirents[g_img_dent[ino]];
        size_t l = e->name_len;
        if (e->name_off + l > g_strsize || l + 1 > pos)
            return -1;
        pos -= l;
        memcpy(buf + pos, g_strings + e->name_off, l);
        buf[--pos] = '/';
        ino = g_img_dir[ino];
    }
    if (buf[pos] == '/')
        pos++;
    size_t l = len - 1 - pos;
    memmove(buf, buf + pos, l + 1);
    return (int)l;
}

/* The entry name in image directory dir (its entries are sorted by bytes). */
static uint32_t img_lookup(uint32_t dir, const char *name, size_t nl)
{
    if (!dir || dir > g_hdr.count)
        return 0;
    const lx_inode *li = &g_inodes[dir - 1];
    if (!LX_S_ISDIR(li->mode))
        return 0;
    uint64_t lo = 0, hi = li->size;
    while (lo < hi) {
        uint64_t mid = lo + (hi - lo) / 2;
        if (li->where + mid >= g_ndirents)
            return 0;
        const lx_dirent *e = &g_dirents[li->where + mid];
        size_t el = e->name_len;
        if (e->name_off + el > g_strsize)
            return 0;
        int c = memcmp(g_strings + e->name_off, name, el < nl ? el : nl);
        if (!c)
            c = el < nl ? -1 : el > nl ? 1 : 0;
        if (!c)
            return e->ino <= g_hdr.count ? e->ino : 0;
        if (c < 0)
            lo = mid + 1;
        else
            hi = mid;
    }
    return 0;
}

static uint32_t img_resolve(const char *path, size_t len)
{
    uint32_t ino = g_hdr.root;
    for (size_t i = 0; i < len;) {
        size_t j = i;
        while (j < len && path[j] != '/')
            j++;
        if (j > i && !(ino = img_lookup(ino, path + i, j - i)))
            return 0;
        i = j + 1;
    }
    return ino;
}

/* ---- file contents in memory --------------------------------------------- */

typedef struct fbuf {
    int refs;       /* the node's, and a save's while it writes the contents */
    size_t cap;
    size_t frozen;  /* a save is writing bytes [0, frozen): they must not change */
    uint8_t d[];
} fbuf;

static size_t g_mem;   /* bytes of file contents held in memory */

static fbuf *fbuf_new(size_t cap)
{
    fbuf *b = malloc(sizeof(*b) + cap);
    if (!b)
        return NULL;
    b->refs = 1;
    b->cap = cap;
    b->frozen = 0;
    g_mem += cap;
    return b;
}

static void fbuf_put(fbuf *b)
{
    if (b && --b->refs == 0) {
        g_mem -= b->cap;
        free(b);
    }
}

/* ---- nodes ------------------------------------------------------------ */

typedef struct fsnode fsnode;
typedef struct fsdent {
    char *name;
    fsnode *node;
    struct fsdent *next, *prev;   /* the directory's order (readdir's) */
    struct fsdent *hnext;         /* the name index's chain */
    uint32_t hash;
    uint64_t seq;                 /* readdir's cookie: it stays while the entry does */
} fsdent;

enum {
    P_META = 1,      /* attributes differ from the image's */
    P_DATA = 2,      /* contents differ from the image's */
    P_DIR = 4,       /* entries differ from the image's (new directories: always) */
    P_VOLATILE = 8,  /* /tmp, /run: nothing below is saved */
    P_LISTED = 16,   /* on the change list */
};

struct fsnode {
    vnode vn;
    uint32_t uid, gid, nlink;
    int64_t mtime, ctime, atime;
    uint64_t size;
    uint64_t rdev;
    uint32_t lx_ino;            /* the image inode behind it, or 0 */
    uint8_t loaded;             /* directory: entries read from the image */
    uint8_t pflags;             /* P_* */
    uint8_t gone;               /* no longer in the tree */
    fbuf *buf;                  /* file: the contents in memory, or NULL */
    shmobj *pc;                 /* file: its page cache; the contents are there when pc_full (buf is NULL) */
    uint64_t pc_hash;           /* ...their hash when last saved or known to have changed */
    uint8_t pc_wrote;           /* ...write() or truncate changed them since (and said so) */
    uint8_t pc_full;            /* ...it holds the whole file (else the pages read-only mappings needed) */
    fsnode *lru_prev, *lru_next;   /* the page caches, the last used first */
    uint64_t blob, blob_off;    /* file: its saved contents (blob 0: none) */
    uint32_t cgen, saved_cgen;  /* contents: changes so far, and the saved copy's */
    char *target;               /* symlink */
    fsdent *children, *tail;
    size_t nchildren;
    fsdent **ht;                /* big directories: the name index */
    uint32_t htcap;
    uint64_t seq;               /* the next entry's cookie */
    fsdent *rd_pos;             /* readdir's place: the entry after cookie rd_cookie */
    uint64_t rd_cookie;
    int rd_valid;
    fsnode *parent;
    char *name;
    fsnode *ch_next, *ch_prev;  /* the change list */
    uint32_t save_gen, save_id, dir_gen;   /* marks of the save being described */
};

static const vops root_vops;
static fsnode **g_by_lx;   /* image inode -> node, so hard links share one */
static uint64_t g_next_ino = 1 << 24;
static fsnode *g_root;
/* Nodes a save must look at: image nodes that changed, directories whose
 * entries changed, and files whose contents are in a blob. */
static fsnode *g_changes;

static int64_t now_s(void) { return (int64_t)(k_realtime_ns() / 1000000000ULL); }

static char *str_ndup(const char *s, size_t n)
{
    char *p = malloc(n + 1);
    if (p) {
        memcpy(p, s, n);
        p[n] = 0;
    }
    return p;
}

/* ---- tests on the PC ---------------------------------------------------------- */

#ifdef AO_HOST
/* AO_TEST_DIRLOAD_FAIL=PATH:N: while the image's directory PATH ("usr/lib")
 * is read, the Nth allocation for its entries fails, once. The PC's malloc
 * does not fail; the console's loader reserve can run out. */
static struct {
    int read;         /* the variable was looked at */
    char path[256];
    long left;        /* allocations until the failing one (0: none to fail) */
    int on;           /* PATH's entries are being read */
} g_tf;

static void tf_begin(const fsnode *dir)
{
    if (!g_tf.read) {
        g_tf.read = 1;
        const char *v = getenv("AO_TEST_DIRLOAD_FAIL");
        const char *colon = v ? strrchr(v, ':') : NULL;
        if (colon && (size_t)(colon - v) < sizeof(g_tf.path)) {
            memcpy(g_tf.path, v, (size_t)(colon - v));
            g_tf.left = atol(colon + 1);
        }
    }
    char p[K_PATH_MAX];
    g_tf.on = g_tf.left > 0 && img_path(dir->lx_ino, p, sizeof(p)) >= 0 && !strcmp(p, g_tf.path);
}

static int tf_fails(void) { return g_tf.on && --g_tf.left == 0; }
#define TF_BEGIN(dir) tf_begin(dir)
#define TF_END() (g_tf.on = 0)
#define ALLOC_FAILS() tf_fails()
#else
#define TF_BEGIN(dir) ((void)0)
#define TF_END() ((void)0)
#define ALLOC_FAILS() 0
#endif

static fsnode *node_new(uint32_t mode)
{
    fsnode *n = ALLOC_FAILS() ? NULL : calloc(1, sizeof(*n));
    if (!n)
        return NULL;
    n->vn.refs = 1;  /* the tree's reference */
    n->vn.mode = mode;
    n->vn.ino = g_next_ino++;
    n->vn.dev = 0x801;
    n->vn.ops = &root_vops;
    n->vn.priv = n;
    n->nlink = LX_S_ISDIR(mode) ? 2 : 1;
    n->mtime = n->ctime = n->atime = now_s();
    return n;
}

static fsnode *node_from_image(uint32_t ino)
{
    if (!ino || ino > g_hdr.count)
        return NULL;
    if (g_by_lx[ino])
        return g_by_lx[ino];
    const lx_inode *li = &g_inodes[ino - 1];
    fsnode *n = node_new(li->mode);
    if (!n)
        return NULL;
    n->vn.ino = ino;
    n->uid = li->uid;
    n->gid = li->gid;
    n->nlink = li->nlink;
    n->mtime = n->ctime = n->atime = li->mtime;
    n->lx_ino = ino;
    if (LX_S_ISREG(li->mode))
        n->size = li->size;
    else if (LX_S_ISLNK(li->mode)) {
        n->size = li->size;
        n->target = malloc(li->size + 1);
        if (!n->target) {
            /* Not a link without its target: no node, and the directory
             * reading it tries again later (dir_load). */
            free(n);
            return NULL;
        }
        if (li->where + li->size <= g_strsize)
            memcpy(n->target, g_strings + li->where, li->size);
        else
            memset(n->target, 0, li->size);
        n->target[li->size] = 0;
    } else if ((li->mode & LX_S_IFMT) == LX_S_IFCHR || (li->mode & LX_S_IFMT) == LX_S_IFBLK)
        n->rdev = li->where;
    g_by_lx[ino] = n;
    return n;
}

/* ---- the change list ------------------------------------------------------ */

static void ch_list(fsnode *n)
{
    if (n->pflags & P_LISTED)
        return;
    n->pflags |= P_LISTED;
    n->ch_prev = NULL;
    n->ch_next = g_changes;
    if (g_changes)
        g_changes->ch_prev = n;
    g_changes = n;
}

static void ch_unlist(fsnode *n)
{
    if (!(n->pflags & P_LISTED))
        return;
    if (n->ch_prev)
        n->ch_prev->ch_next = n->ch_next;
    else
        g_changes = n->ch_next;
    if (n->ch_next)
        n->ch_next->ch_prev = n->ch_prev;
    n->ch_next = n->ch_prev = NULL;
    n->pflags &= ~P_LISTED;
}

/* Something about n changed (P_META, P_DATA, P_DIR). New files need no
 * place on the list: their directories lead to them. */
static void changed(fsnode *n, int what)
{
    n->pflags |= (uint8_t)what;
    if (n->lx_ino || LX_S_ISDIR(n->vn.mode))
        ch_list(n);
    if (!(n->pflags & P_VOLATILE) && !(n->parent && (n->parent->pflags & P_VOLATILE)))
        persist_note_change();
}

/* ---- directories ---------------------------------------------------------- */

#define HT_MIN 32   /* directories with more entries get a name index */

static uint32_t name_hash(const char *s)
{
    uint32_t h = 2166136261u;
    while (*s)
        h = (h ^ (uint8_t)*s++) * 16777619u;
    return h;
}

static int ht_fill(fsnode *dir, uint32_t cap)
{
    fsdent **t = calloc(cap, sizeof(*t));
    if (!t)
        return -1;
    free(dir->ht);
    dir->ht = t;
    dir->htcap = cap;
    for (fsdent *d = dir->children; d; d = d->next) {
        d->hnext = t[d->hash & (cap - 1)];
        t[d->hash & (cap - 1)] = d;
    }
    return 0;
}

/* Appends entry d (its name and node set) to dir. */
static void dir_link(fsnode *dir, fsdent *d)
{
    d->hash = name_hash(d->name);
    d->seq = dir->seq++;
    d->next = NULL;
    d->hnext = NULL;
    d->prev = dir->tail;
    if (dir->tail)
        dir->tail->next = d;
    else
        dir->children = d;
    dir->tail = d;
    dir->nchildren++;
    if (dir->rd_valid && !dir->rd_pos)
        dir->rd_pos = d;
    if (dir->ht && dir->nchildren <= dir->htcap) {
        d->hnext = dir->ht[d->hash & (dir->htcap - 1)];
        dir->ht[d->hash & (dir->htcap - 1)] = d;
    } else if (dir->nchildren > HT_MIN) {
        uint32_t cap = 64;
        while (cap < dir->nchildren * 2)
            cap *= 2;
        if (ht_fill(dir, cap) && dir->ht) {
            /* No memory for a bigger index: the old one takes longer chains. */
            d->hnext = dir->ht[d->hash & (dir->htcap - 1)];
            dir->ht[d->hash & (dir->htcap - 1)] = d;
        }
    }
}

/* Removes entry d from dir and frees it (not its node). */
static void dir_unlink(fsnode *dir, fsdent *d)
{
    if (d->prev)
        d->prev->next = d->next;
    else
        dir->children = d->next;
    if (d->next)
        d->next->prev = d->prev;
    else
        dir->tail = d->prev;
    if (dir->ht) {
        fsdent **p = &dir->ht[d->hash & (dir->htcap - 1)];
        while (*p && *p != d)
            p = &(*p)->hnext;
        if (*p)
            *p = d->hnext;
    }
    if (dir->rd_pos == d)
        dir->rd_pos = d->next;
    dir->nchildren--;
    free(d->name);
    free(d);
}

static int dir_add(fsnode *dir, const char *name, fsnode *child)
{
    fsdent *d = ALLOC_FAILS() ? NULL : malloc(sizeof(*d));
    char *nm = ALLOC_FAILS() ? NULL : strdup(name);
    if (!d || !nm) {
        free(d);
        free(nm);
        return -LX_ENOMEM;
    }
    d->name = nm;
    d->node = child;
    dir_link(dir, d);
    if (!child->parent || LX_S_ISDIR(child->vn.mode)) {
        child->parent = dir;
        free(child->name);
        child->name = strdup(name);
    }
    if (LX_S_ISDIR(child->vn.mode))
        dir->nlink++;
    return 0;
}

/* Reads dir's entries from the image: all of them, or none (0, or
 * -LX_ENOMEM; the next look tries again). A directory missing some would
 * lose them for good: its next change has them saved as deleted. */
static int dir_load(fsnode *dir)
{
    if (dir->loaded)
        return 0;
    if (!dir->lx_ino) {
        dir->loaded = 1;
        return 0;
    }
    const lx_inode *li = &g_inodes[dir->lx_ino - 1];
    uint32_t links = dir->nlink;
    fsdent *last = dir->tail;   /* the entries after it are this load's */
    int rc = 0;
    TF_BEGIN(dir);
    for (uint64_t k = 0; k < li->size && !rc; k++) {
        if (li->where + k >= g_ndirents)
            break;
        const lx_dirent *e = &g_dirents[li->where + k];
        char name[256];
        size_t nl = e->name_len < 255 ? e->name_len : 255;
        if (e->name_off + nl > g_strsize || !e->ino || e->ino > g_hdr.count)
            continue;   /* a damaged entry: never there */
        memcpy(name, g_strings + e->name_off, nl);
        name[nl] = 0;
        fsnode *c = node_from_image(e->ino);
        rc = c ? dir_add(dir, name, c) : -LX_ENOMEM;
    }
    TF_END();
    if (rc) {
        /* Out of memory: what this load added goes (its nodes stay in
         * g_by_lx for the next try). */
        while (dir->tail != last)
            dir_unlink(dir, dir->tail);
        if (!dir->children) {
            free(dir->ht);
            dir->ht = NULL;
            dir->htcap = 0;
        }
    } else {
        dir->loaded = 1;
    }
    dir->nlink = links;   /* the image counted subdirectories already */
    return rc;
}

/* name's entry in dir, which is loaded (NULL: none). */
static fsdent *dir_get(fsnode *dir, const char *name)
{
    if (dir->ht) {
        uint32_t h = name_hash(name);
        for (fsdent *d = dir->ht[h & (dir->htcap - 1)]; d; d = d->hnext)
            if (d->hash == h && !strcmp(d->name, name))
                return d;
        return NULL;
    }
    for (fsdent *d = dir->children; d; d = d->next)
        if (!strcmp(d->name, name))
            return d;
    return NULL;
}

/* name's entry in dir: *out (NULL: none) and 0, or -LX_ENOMEM when dir's
 * entries cannot be read from the image now (then whether name is there is
 * not known: a caller must not act as if it were not). */
static int dir_find(fsnode *dir, const char *name, fsdent **out)
{
    *out = NULL;
    int rc = dir_load(dir);
    if (!rc)
        *out = dir_get(dir, name);
    return rc;
}

/* ---- file contents -------------------------------------------------------- */

#define KEEP_SMALL (16u << 10)   /* saved files up to this size stay in memory... */
#define KEEP_TOTAL (64u << 20)   /* ...while all file contents in memory are less */

/* Bytes [off, off + len) of n's current contents (len fits in its size). */
static long content_read(fsnode *n, void *buf, size_t len, uint64_t off)
{
    if (!len)
        return 0;
    if (n->pc && n->pc_full)
        return shm_pread(n->pc, buf, len, off);
    if (n->buf)
        return memcpy(buf, n->buf->d + off, len), (long)len;
    if (n->blob)
        return persist_read(n->blob, n->blob_off + off, buf, len);
    if (n->lx_ino && !(n->pflags & P_DATA))
        return img_pread(buf, len, g_inodes[n->lx_ino - 1].where + off);
    static int told;
    if (!told++)
        klog("rootfs: a file's contents are lost (inode %llu)", (unsigned long long)n->vn.ino);
    return -LX_EIO;
}

/* Makes n's contents changeable in memory, newsize bytes big, keeping its
 * first keep bytes; bytes from touch on are about to change. */
static int make_mem(fsnode *n, uint64_t newsize, uint64_t keep, uint64_t touch)
{
    if (newsize != (size_t)newsize)
        return -LX_EFBIG;
    if (keep > n->size)
        keep = n->size;
    fbuf *b = n->buf;
    if (!b) {
        fbuf *nb = fbuf_new(newsize > 64 ? newsize : 64);
        if (!nb)
            return -LX_ENOSPC;
        if (keep) {
            long r = content_read(n, nb->d, keep, 0);
            if (r != (long)keep) {
                fbuf_put(nb);
                return r < 0 ? (int)r : -LX_EIO;
            }
        }
        n->buf = nb;
        return 0;
    }
    int shared = b->refs > 1;
    if (newsize <= b->cap && !(shared && touch < b->frozen))
        return 0;
    size_t cap = b->cap;
    if (newsize > cap)
        cap = newsize <= cap * 2 ? cap * 2 : newsize;
    if (!shared) {
        fbuf *nb = realloc(b, sizeof(*b) + cap);
        if (!nb && cap > newsize)
            nb = realloc(b, sizeof(*b) + (cap = newsize));
        if (!nb)
            return -LX_ENOSPC;
        g_mem += cap - nb->cap;
        nb->cap = cap;
        n->buf = nb;
        return 0;
    }
    /* A save is writing these bytes out: the node gets its own copy. */
    fbuf *nb = fbuf_new(cap);
    if (!nb && cap > newsize)
        nb = fbuf_new(cap = newsize);
    if (!nb)
        return -LX_ENOSPC;
    memcpy(nb->d, b->d, keep);
    fbuf_put(b);
    n->buf = nb;
    return 0;
}

static void content_changed(fsnode *n)
{
    n->mtime = n->ctime = now_s();
    n->cgen++;
    changed(n, P_DATA | P_META);
}

/* ---- page caches (see the top) ------------------------------------------------ */

#define PC_KEEP (64u << 20)   /* page caches of files nothing maps */

/* PC_KEEP, or (tests on the PC) AO_PC_KEEP_MB. */
static size_t pc_keep(void)
{
#ifdef AO_HOST
    static size_t keep;
    static int have;
    if (!have) {
        const char *v = getenv("AO_PC_KEEP_MB");
        keep = v ? (size_t)atol(v) << 20 : PC_KEEP;
        have = 1;
    }
    return keep;
#else
    return PC_KEEP;
#endif
}

static fsnode *g_lru, *g_lru_tail;   /* the nodes with a page cache, the last used first */
static int in_volatile(fsnode *n);

static void lru_del(fsnode *n)
{
    if (n->lru_prev)
        n->lru_prev->lru_next = n->lru_next;
    else
        g_lru = n->lru_next;
    if (n->lru_next)
        n->lru_next->lru_prev = n->lru_prev;
    else
        g_lru_tail = n->lru_prev;
    n->lru_prev = n->lru_next = NULL;
}

static void lru_add(fsnode *n)
{
    n->lru_prev = NULL;
    n->lru_next = g_lru;
    if (g_lru)
        g_lru->lru_prev = n;
    else
        g_lru_tail = n;
    g_lru = n;
}

static void lru_touch(fsnode *n)
{
    if (g_lru != n) {
        lru_del(n);
        lru_add(n);
    }
}

/* Have stores made through mappings changed n's contents? Then they are
 * saved as any change is (content_changed). 1 when the contents differ from
 * the last ones known (now known), whoever changed them. */
static int pc_note(fsnode *n)
{
    if (!n->pc_full)
        return 0;   /* (read-only mappings only: nothing changed it) */
    uint64_t lo, hi;
    shm_take_wspan(n->pc, &lo, &hi);
    if (lo >= hi && !n->pc_wrote)
        return 0;   /* no writable mapping showed it since: no store */
    uint64_t h = shm_hash(n->pc);
    if (h == n->pc_hash && !n->pc_wrote)
        return 0;
    int told = n->pc_wrote;   /* (write() and truncate said so themselves) */
    n->pc_hash = h;
    n->pc_wrote = 0;
    if (!told)
        content_changed(n);
    return 1;
}

static int pc_path(void *owner, char *buf, size_t len);

/* The page cache goes; n's contents are read from the image or their blob
 * again (or the node itself goes). */
static void pc_drop(fsnode *n)
{
    shmobj *o = n->pc;
    lru_del(n);
    n->pc = NULL;
    /* Mappings that outlive the file (shm_unlink while mapped) keep its name
     * in /proc/PID/maps: "/NAME (deleted)". */
    char path[256];
    if (shm_nmaps(o) && pc_path(n, path, sizeof(path)) > 1)
        shm_set_name(o, path + 1);
    shm_set_owner(o, NULL, NULL);
    shm_put(o);   /* (mappings still showing it keep it) */
}

/* A cache nothing maps, of a file that is saved: what PC_KEEP counts. (A
 * file open but not mapped reads as well from its image or blob. A file in
 * /tmp or /run is never saved: its cache is its only copy, as a tmpfs
 * file's pages are, and does not count.) */
static int pc_idle(fsnode *n) { return !n->gone && !shm_nmaps(n->pc) && !in_volatile(n); }

/* The page caches of files nothing maps take PC_KEEP bytes at most: beyond,
 * the least recently used go, if their contents can be had again (the
 * image's, or saved in a blob since their last change). The others wait
 * for their save. */
static void pc_trim(void)
{
    size_t idle = 0;
    for (fsnode *n = g_lru; n; n = n->lru_next)
        if (pc_idle(n))
            idle += shm_bytes(n->pc);
    for (fsnode *n = g_lru_tail, *prev; n && idle > pc_keep(); n = prev) {
        prev = n->lru_prev;
        if (!pc_idle(n) || pc_note(n))
            continue;
        if (n->pc_full && !((n->blob && n->saved_cgen == n->cgen) || (n->lx_ino && !(n->pflags & P_DATA))))
            continue;   /* (whole, and its contents' only copy: one that is not whole can always go) */
        idle -= shm_bytes(n->pc);
        pc_drop(n);
    }
}

/* The page cache's owner (shm.h): stores through mappings to look at (a
 * file in /tmp or /run is never saved: nothing to do), and its last mapping
 * gone. */
static void pc_flush(void *owner, shmobj *o, int why)
{
    fsnode *n = owner;
    (void)o;
    /* msync(MS_SYNC) asks for a save within a second, as fsync does; so does
     * the 30 s scan, which comes late enough. */
    if (!n->gone && !in_volatile(n) && pc_note(n) && (why == SHM_FLUSH_SYNC || why == SHM_FLUSH_SCAN))
        persist_sync(0);
    /* A last mapping went a moment ago (pc_unmapped): the caches nothing maps
     * are trimmed now, on the flusher, not in the middle of the munmap,
     * mremap or MAP_FIXED that let it go (mremap shows the pages again at
     * once: dropped meanwhile, its mapping would no longer be the file). */
    if (why == SHM_FLUSH_UNMAP)
        pc_trim();
}

static void pc_unmapped(void *owner, shmobj *o)
{
    lru_touch(owner);
    shm_flush_later(o);   /* (the trim, above) */
}

static int pc_path(void *owner, char *buf, size_t len)
{
    fsnode *n = owner;
    int l = vfs_path_of(&n->vn, buf, len);
    if (l >= 0 && n->gone && (size_t)l + 11 < len) {
        memcpy(buf + l, " (deleted)", 11);
        l += 10;
    }
    return l;
}

/* The pages of [off, off + len) inside the file that the cache does not hold
 * yet, read in from where the contents are (the cache is not whole: they
 * are elsewhere). 0, or -LX_ENOSPC (memory is short) or the read's error. */
#define PC_PG 0x1000ULL   /* the object's page (the arena's) */

static int pc_read_in(fsnode *n, uint64_t off, uint64_t len)
{
    shmobj *o = n->pc;
    uint64_t fend = (n->size + PC_PG - 1) & ~(PC_PG - 1), end = off + len < fend ? off + len : fend;
    for (uint64_t p = off & ~(PC_PG - 1); p < end;) {
        if (shm_page_addr(o, p)) {
            p += PC_PG;
            continue;
        }
        uint64_t q = p + PC_PG;
        while (q < end && !shm_page_addr(o, q))
            q += PC_PG;
        if (shm_fill(o, p, q - p))
            return -LX_ENOSPC;
        uint64_t want = (q < n->size ? q : n->size) - p;
        long r = content_read(n, shm_page_addr(o, p), (size_t)want, p);
        if (r != (long)want) {
            shm_zero(o, p, q - p);   /* (not read in after all: holes again) */
            return r < 0 ? (int)r : -LX_EIO;
        }
        p = q;
    }
    return 0;
}

/* The cache takes the whole file: from now on something may change it
 * through the cache (a mapping that may write, write(), a truncation).
 * Where the contents were (buf) goes; a save under way keeps its own
 * reference to it. */
static int pc_complete(fsnode *n)
{
    if (n->pc_full)
        return 0;
    int rc = pc_read_in(n, 0, n->size);
    if (rc)
        return rc;
    n->pc_full = 1;
    n->pc_hash = shm_hash(n->pc);
    n->pc_wrote = 0;
    fbuf_put(n->buf);
    n->buf = NULL;
    return 0;
}

/* A mapping's pages (shm.h): a read-only one's are read in, a writable one
 * makes the cache whole. */
static int pc_load(void *owner, shmobj *o, uint64_t off, size_t len, int maywrite)
{
    fsnode *n = owner;
    (void)o;
    int rc = maywrite ? pc_complete(n) : pc_read_in(n, off, len);
    return rc == -LX_ENOSPC ? -LX_ENOMEM : rc;
}

static const shm_owner_ops pc_ops = {.flush = pc_flush, .unmapped = pc_unmapped, .path = pc_path, .load = pc_load};

/* ---- operations ------------------------------------------------------- */

#define N(v) ((fsnode *)(v)->priv)

static int r_lookup(vnode *dir, const char *name, vnode **out)
{
    fsdent *d;
    int rc = dir_find(N(dir), name, &d);
    if (rc)
        return rc;
    if (!d)
        return -LX_ENOENT;
    *out = vn_get(&d->node->vn);
    return 0;
}

static int r_readdir(vnode *dir, uint64_t *cookie, kdirent *out)
{
    fsnode *n = N(dir);
    int rc = dir_load(n);
    if (rc)
        return rc;
    fsdent *d;
    if (n->rd_valid && n->rd_cookie == *cookie)
        d = n->rd_pos;
    else
        for (d = n->children; d && d->seq < *cookie; d = d->next)
            ;
    if (!d)
        return 1;
    snprintf(out->name, sizeof(out->name), "%s", d->name);
    out->ino = d->node->vn.ino;
    uint32_t m = d->node->vn.mode & LX_S_IFMT;
    out->type = m == LX_S_IFDIR ? LX_DT_DIR : m == LX_S_IFREG ? LX_DT_REG : m == LX_S_IFLNK ? LX_DT_LNK
              : m == LX_S_IFCHR ? LX_DT_CHR : m == LX_S_IFBLK ? LX_DT_BLK : m == LX_S_IFIFO ? LX_DT_FIFO
              : m == LX_S_IFSOCK ? LX_DT_SOCK : LX_DT_UNKNOWN;
    *cookie = d->seq + 1;
    n->rd_valid = 1;
    n->rd_cookie = *cookie;
    n->rd_pos = d->next;
    return 0;
}

static int r_readlink(vnode *v, char *buf, size_t len)
{
    fsnode *n = N(v);
    if (!LX_S_ISLNK(v->mode) || !n->target)
        return -LX_EINVAL;
    size_t l = strlen(n->target);
    if (l > len)
        l = len;
    memcpy(buf, n->target, l);
    return (int)l;
}

static long r_pread(vnode *v, void *buf, size_t len, uint64_t off)
{
    fsnode *n = N(v);
    if (LX_S_ISDIR(v->mode))
        return -LX_EISDIR;
    if (!LX_S_ISREG(v->mode) || off >= n->size)
        return 0;
    if (len > n->size - off)
        len = n->size - off;
    return content_read(n, buf, len, off);
}

static long r_pwrite(vnode *v, const void *buf, size_t len, uint64_t off)
{
    fsnode *n = N(v);
    if (!LX_S_ISREG(v->mode))
        return -LX_EINVAL;
    if (!len)
        return 0;
    uint64_t end = off + len;
    if (end < off)
        return -LX_EFBIG;
    if (n->pc) {
        int rc = pc_complete(n);
        if (rc)
            return rc;
        long r = shm_pwrite(n->pc, buf, len, off);
        if (r > 0) {
            n->size = shm_size(n->pc);
            n->pc_wrote = 1;
            lru_touch(n);
            content_changed(n);
        }
        return r;
    }
    uint64_t newsize = end > n->size ? end : n->size;
    /* What was there stays, unless this write covers all of it. */
    uint64_t keep = off == 0 && end >= n->size ? 0 : n->size;
    int rc = make_mem(n, newsize, keep, off < n->size ? off : n->size);
    if (rc)
        return rc;
    if (off > n->size)
        memset(n->buf->d + n->size, 0, off - n->size);
    memcpy(n->buf->d + off, buf, len);
    n->size = newsize;
    content_changed(n);
    return (long)len;
}

static int r_truncate(vnode *v, uint64_t len)
{
    fsnode *n = N(v);
    if (!LX_S_ISREG(v->mode))
        return -LX_EINVAL;
    if (n->pc) {
        int r = pc_complete(n);
        if (!r)
            r = shm_truncate(n->pc, len);
        if (!r) {
            n->size = len;
            n->pc_wrote = 1;
            content_changed(n);
        }
        return r;
    }
    uint64_t keep = len < n->size ? len : n->size;
    /* Shrinking changes no byte (a save may go on reading them); growing
     * zeroes from the old end. */
    int rc = make_mem(n, len, keep, len > n->size ? n->size : UINT64_MAX);
    if (rc)
        return rc;
    fbuf *b = n->buf;
    if (len > n->size)
        memset(b->d + n->size, 0, len - n->size);
    else if (b->refs == 1 && b->cap > (64u << 10) && len < b->cap / 4) {
        /* Most of the memory is no longer needed. */
        size_t cap = len > 64 ? len : 64;
        fbuf *nb = realloc(b, sizeof(*b) + cap);
        if (nb) {
            g_mem -= nb->cap - cap;
            nb->cap = cap;
            n->buf = nb;
        }
    }
    n->size = len;
    content_changed(n);
    return 0;
}

static int r_create(vnode *dir, const char *name, uint32_t mode, const char *symlink, vnode **out)
{
    fsnode *d = N(dir);
    if (d->gone)
        return -LX_ENOENT;
    /* (Not in a directory whose entries cannot be read: loaded later, they
     * could hold the name twice.) */
    fsdent *e;
    int rc = dir_find(d, name, &e);
    if (rc)
        return rc;
    if (e)
        return -LX_EEXIST;
    fsnode *n = node_new(mode);
    if (!n)
        return -LX_ENOMEM;
    if (LX_S_ISDIR(mode))
        n->loaded = 1;
    if (symlink) {
        n->target = strdup(symlink);
        n->size = strlen(symlink);
    }
    if (dir_add(d, name, n)) {
        free(n->target);
        free(n->name);
        free(n);
        return -LX_ENOMEM;
    }
    d->mtime = d->ctime = now_s();
    if (LX_S_ISDIR(mode))
        changed(n, P_DIR);
    changed(d, P_DIR | P_META);
    if (out)
        *out = vn_get(&n->vn);
    return 0;
}

/* n's last name is gone: the tree lets go of it (open files keep it). */
static void node_gone(fsnode *n)
{
    n->gone = 1;
    if (!n->blob)
        ch_unlist(n);   /* one with a blob stays listed while it exists, so that the blob is kept */
    vn_put(&n->vn);     /* the tree's reference */
}

static int r_unlink(vnode *dir, const char *name, int dir_wanted)
{
    fsnode *d = N(dir);
    fsdent *e;
    int rc = dir_find(d, name, &e);
    if (rc)
        return rc;
    if (!e)
        return -LX_ENOENT;
    fsnode *n = e->node;
    int is_dir = LX_S_ISDIR(n->vn.mode);
    if (dir_wanted && !is_dir)
        return -LX_ENOTDIR;
    if (!dir_wanted && is_dir)
        return -LX_EISDIR;
    if (n->vn.mounted)
        return -LX_EBUSY;
    if (is_dir) {
        if ((rc = dir_load(n)))
            return rc;   /* whether it is empty is not known */
        if (n->children)
            return -LX_ENOTEMPTY;
        d->nlink--;
    }
    dir_unlink(d, e);
    d->mtime = d->ctime = now_s();
    changed(d, P_DIR | P_META);
    if (n->parent == d && !is_dir)
        n->parent = NULL;   /* (a hard link elsewhere may keep it) */
    if (is_dir)
        n->nlink = 0;
    else if (n->nlink)
        n->nlink--;
    n->ctime = now_s();
    if (n->nlink && n->lx_ino)
        changed(n, P_META);
    if (!n->nlink)
        node_gone(n);
    return 0;
}

static int r_rename(vnode *odir, const char *oname, vnode *ndir, const char *nname)
{
    fsnode *od = N(odir), *nd = N(ndir);
    fsdent *p, *q;
    int rc = dir_find(od, oname, &p);
    if (rc)
        return rc;
    if (!p)
        return -LX_ENOENT;
    fsnode *n = p->node;
    if (nd->gone)
        return -LX_ENOENT;
    if ((rc = dir_find(nd, nname, &q)))
        return rc;
    if (q && q->node == n)
        return 0;
    /* A directory may not move into itself. */
    if (LX_S_ISDIR(n->vn.mode))
        for (fsnode *a = nd; a; a = a->parent)
            if (a == n)
                return -LX_EINVAL;
    if (n->vn.mounted)
        return -LX_EBUSY;
    if (q && LX_S_ISDIR(q->node->vn.mode) != LX_S_ISDIR(n->vn.mode))
        return LX_S_ISDIR(q->node->vn.mode) ? -LX_EISDIR : -LX_ENOTDIR;
    char *nm = strdup(nname);
    fsdent *e = malloc(sizeof(*e));
    if (!nm || !e) {
        free(nm);
        free(e);
        return -LX_ENOMEM;
    }
    if (q) {
        rc = r_unlink(ndir, nname, LX_S_ISDIR(q->node->vn.mode));
        if (rc) {
            free(nm);
            free(e);
            return rc;
        }
    }
    dir_unlink(od, p);
    if (LX_S_ISDIR(n->vn.mode))
        od->nlink--;
    if (n->parent == od)
        n->parent = NULL;
    e->name = nm;
    e->node = n;
    dir_link(nd, e);
    if (!n->parent || LX_S_ISDIR(n->vn.mode)) {
        n->parent = nd;
        free(n->name);
        n->name = strdup(nname);
    }
    if (LX_S_ISDIR(n->vn.mode))
        nd->nlink++;
    int64_t t = now_s();
    od->mtime = od->ctime = nd->mtime = nd->ctime = n->ctime = t;
    changed(od, P_DIR | P_META);
    changed(nd, P_DIR | P_META);
    if (n->lx_ino)
        changed(n, P_META);
    return 0;
}

static int r_link(vnode *dir, const char *name, vnode *target)
{
    fsnode *d = N(dir);
    if (target->ops != &root_vops)
        return -LX_EXDEV;
    if (LX_S_ISDIR(target->mode))
        return -LX_EPERM;
    if (d->gone)
        return -LX_ENOENT;
    fsdent *e;
    int rc = dir_find(d, name, &e);
    if (rc)
        return rc;
    if (e)
        return -LX_EEXIST;
    fsnode *n = N(target);
    if (dir_add(d, name, n))
        return -LX_ENOMEM;
    if (n->gone) {
        /* A file with no name left (open still) gets one again. */
        n->gone = 0;
        vn_get(&n->vn);
    }
    n->nlink++;
    n->ctime = d->mtime = d->ctime = now_s();
    changed(n, P_META);
    changed(d, P_DIR | P_META);
    return 0;
}

static void r_getattr(vnode *v, lx_stat *st)
{
    fsnode *n = N(v);
    st->st_dev = v->dev;
    st->st_ino = v->ino;
    st->st_mode = v->mode;
    st->st_nlink = n->nlink;
    st->st_uid = n->uid;
    st->st_gid = n->gid;
    st->st_rdev = n->rdev;
    st->st_size = LX_S_ISDIR(v->mode) ? 4096 : (int64_t)n->size;
    st->st_blksize = 4096;
    st->st_blocks = (st->st_size + 511) / 512;
    st->st_atime_ = n->atime;
    st->st_mtime_ = n->mtime;
    st->st_ctime_ = n->ctime;
}

static int r_setattr(vnode *v, int what, uint32_t mode, uint32_t uid, uint32_t gid, const lx_timespec *t)
{
    fsnode *n = N(v);
    if (what & SETATTR_MODE)
        v->mode = (v->mode & LX_S_IFMT) | (mode & 07777);
    if (what & SETATTR_OWNER) {
        if (uid != (uint32_t)-1)
            n->uid = uid;
        if (gid != (uint32_t)-1)
            n->gid = gid;
    }
    if (what & SETATTR_TIMES) {
        const int64_t omit = (1L << 30) - 2;   /* UTIME_OMIT: leave that one */
        if (t[0].tv_nsec != omit)
            n->atime = t[0].tv_sec;
        if (t[1].tv_nsec != omit)
            n->mtime = t[1].tv_sec;
    }
    n->ctime = now_s();
    changed(n, P_META);
    return 0;
}

/* The last reference to a node no longer in the tree is gone. */
static void r_release(vnode *v)
{
    fsnode *n = N(v);
    if (!n->gone)
        return;
    ch_unlist(n);
    fbuf_put(n->buf);
    n->buf = NULL;
    if (n->pc)
        pc_drop(n);   /* (mappings keep the pages: shm_unlink while mapped) */
    n->blob = 0;
    if (LX_S_ISDIR(n->vn.mode)) {
        /* Kept: other nodes' parent may still point here. */
        free(n->ht);
        n->ht = NULL;
        n->htcap = 0;
        return;
    }
    if (n->lx_ino && g_by_lx[n->lx_ino] == n)
        g_by_lx[n->lx_ino] = NULL;
    free(n->target);
    free(n->name);
    free(n);
}

static const vops root_vops = {
    .lookup = r_lookup,
    .readdir = r_readdir,
    .readlink = r_readlink,
    .pread = r_pread,
    .pwrite = r_pwrite,
    .truncate = r_truncate,
    .create = r_create,
    .unlink = r_unlink,
    .rename = r_rename,
    .link = r_link,
    .getattr = r_getattr,
    .setattr = r_setattr,
    .release = r_release,
};

/* ---- the rest of the vfs needs these ------------------------------------ */

vnode *rootfs_parent(vnode *v)
{
    if (v->ops != &root_vops)
        return NULL;
    fsnode *n = N(v);
    return n->parent ? &n->parent->vn : &n->vn;
}

const char *rootfs_name(vnode *v)
{
    return v->ops == &root_vops && N(v)->name ? N(v)->name : NULL;
}

int rootfs_is(vnode *v) { return v && v->ops == &root_vops; }

shmobj *rootfs_pagecache(vnode *v, int make)
{
    if (!rootfs_is(v) || !LX_S_ISREG(v->mode))
        return NULL;
    fsnode *n = N(v);
    if (n->pc || !make) {
        if (n->pc)
            lru_touch(n);
        return n->pc;
    }
    /* Empty: the mapping's load reads its pages in, or makes it whole
     * (pc_load); the contents stay where they are until then. */
    shmobj *o = shm_new(SHM_FILE, "");
    if (!o || n->size != (size_t)n->size || shm_truncate(o, n->size)) {
        if (o)
            shm_put(o);
        return NULL;
    }
    shm_set_ident(o, v->dev, v->ino);
    n->pc = o;
    n->pc_full = 0;
    n->pc_wrote = 0;
    if (!n->size)
        pc_complete(n);   /* (nothing to read in: whole already) */
    shm_set_owner(o, &pc_ops, n);
    lru_add(n);   /* (trimmed once nothing maps it: pc_unmapped) */
    return o;
}

/* Makes sure a directory exists (for mount points). */
vnode *rootfs_mkdir_p(const char *name, uint32_t mode)
{
    fsdent *d;
    if (!dir_find(g_root, name, &d) && d)
        return &d->node->vn;
    vnode *out = NULL;   /* (r_create fails too when the root's entries cannot be read) */
    r_create(&g_root->vn, name, LX_S_IFDIR | mode, NULL, &out);
    if (out)
        out->refs--;
    return out;
}

/* Bytes of file contents held in memory (persist.c logs it). */
size_t rootfs_mem_bytes(void) { return g_mem; }

static void mark_volatile(void);

vnode *rootfs_init(const char *image_path, char *err, size_t errlen)
{
    ao_lock_init(&g_img_lock);
    g_img = fopen(image_path, "rb");
    if (!g_img) {
        snprintf(err, errlen, "cannot open %s", image_path);
        return NULL;
    }
    if (img_pread(&g_hdr, sizeof(g_hdr), 0) != sizeof(g_hdr) || memcmp(g_hdr.magic, "LXIMG\0\0\1", 8) ||
        g_hdr.version != 1 || !g_hdr.count) {
        snprintf(err, errlen, "%s is not an lximg (version 1) image", image_path);
        return NULL;
    }
    g_ndirents = (g_hdr.str_off - g_hdr.dirent_off) / sizeof(lx_dirent);
    g_strsize = g_hdr.data_off - g_hdr.str_off;
    g_inodes = img_load(g_hdr.inode_off, (uint64_t)g_hdr.count * sizeof(lx_inode));
    g_dirents = img_load(g_hdr.dirent_off, g_ndirents * sizeof(lx_dirent));
    g_strings = img_load(g_hdr.str_off, g_strsize);
    g_by_lx = calloc(g_hdr.count + 1, sizeof(*g_by_lx));
    if (!g_inodes || !g_dirents || !g_strings || !g_by_lx) {
        snprintf(err, errlen, "cannot read the image's tables");
        return NULL;
    }
    g_root = node_from_image(g_hdr.root);
    if (!g_root || !LX_S_ISDIR(g_root->vn.mode)) {
        snprintf(err, errlen, "the image's root is not a directory");
        return NULL;
    }
    g_root->parent = NULL;
    mark_volatile();
    return &g_root->vn;
}

/* ==== saving: what differs from the image (persist.c) ===================== */

struct rsave;
void rootfs_save_finish(struct rsave *s, int ok);

/* The image's fingerprint: a manifest made over another image finds the
 * image's nodes by path instead of by inode number. */
uint64_t rootfs_image_fp(void)
{
    static uint64_t fp;
    if (fp)
        return fp;
    uint64_t h = 0xcbf29ce484222325ULL;
    const uint8_t *p = (const uint8_t *)&g_hdr;
    for (size_t i = 0; i < sizeof(g_hdr); i++)
        h = (h ^ p[i]) * 0x100000001b3ULL;
    p = (const uint8_t *)g_inodes;
    size_t n = (size_t)g_hdr.count * sizeof(lx_inode);
    for (size_t i = 0; i + 8 <= n; i += 8) {
        uint64_t w;
        memcpy(&w, p + i, 8);
        h = (h ^ w) * 0x100000001b3ULL;
        h ^= h >> 31;
    }
    fp = h ? h : 1;
    return fp;
}

/* A growing buffer for the records. */
typedef struct {
    uint8_t *p;
    size_t len, cap;
    int bad;   /* out of memory */
} bbuf;

static void bb_put(bbuf *b, const void *d, size_t n)
{
    if (b->bad)
        return;
    if (b->len + n > b->cap) {
        size_t c = b->cap ? b->cap * 2 : 65536;
        while (c < b->len + n)
            c *= 2;
        uint8_t *q = realloc(b->p, c);
        if (!q) {
            b->bad = 1;
            return;
        }
        b->p = q;
        b->cap = c;
    }
    memcpy(b->p + b->len, d, n);
    b->len += n;
}

static void bb_le(bbuf *b, uint64_t v, int bytes)
{
    uint8_t t[8];
    for (int i = 0; i < bytes; i++)
        t[i] = (uint8_t)(v >> (8 * i));
    bb_put(b, t, (size_t)bytes);
}

static void bb_patch32(bbuf *b, size_t at, uint32_t v)
{
    if (!b->bad && at + 4 <= b->len)
        for (int i = 0; i < 4; i++)
            b->p[at + i] = (uint8_t)(v >> (8 * i));
}

enum { C_NONE = 0, C_BLOB = 1, C_TARGET = 2, C_EMPTY = 3 };
/* Contents up to PACK_MAX, saved together, share a blob (a pack) of up to
 * PACK_LIMIT bytes: one file on the card instead of thousands (a FAT
 * cluster and a directory entry each). A pack stays while any of its
 * files does, so it is not made bigger. */
#define PACK_MAX (256u << 10)
#define PACK_LIMIT (16u << 20)

typedef struct {
    fsnode *n;
    fbuf *buf;
    shmobj *pc;   /* (instead of buf: a page cache, copied a piece at a time: rootfs_save_copy) */
    uint64_t len, blob, off;
    uint32_t cgen;
} rjob;

struct rsave {
    bbuf nrec, drec;            /* the 'N' and the 'D' records */
    uint32_t nnodes, ndirs, gen;
    rjob *jobs;                 /* contents to write */
    size_t njobs, jcap;
    uint64_t *blobs;            /* the blobs still needed */
    size_t nblobs, bcap;
    uint64_t pack, pack_len;    /* this save's blob for small contents */
    uint64_t *next_blob;
    uint64_t bytes;             /* of contents to write */
    int nomem;
};

static uint32_t g_save_gen;

static void blob_ref(struct rsave *s, uint64_t blob)
{
    if (s->nblobs == s->bcap) {
        size_t c = s->bcap ? s->bcap * 2 : 1024;
        uint64_t *b = realloc(s->blobs, c * sizeof(*b));
        if (!b) {
            s->nomem = 1;
            return;
        }
        s->blobs = b;
        s->bcap = c;
    }
    s->blobs[s->nblobs++] = blob;
}

/* Where n's contents go in this save; their memory is shared until it ends. */
static int add_job(struct rsave *s, fsnode *n, uint64_t *blob, uint64_t *off)
{
    if (s->njobs == s->jcap) {
        size_t c = s->jcap ? s->jcap * 2 : 256;
        rjob *j = realloc(s->jobs, c * sizeof(*j));
        if (!j) {
            s->nomem = 1;
            return -1;
        }
        s->jobs = j;
        s->jcap = c;
    }
    /* A page cache (whole: else buf has the contents) is copied while the
     * save writes it, a piece at a time with k_lock held (rootfs_save_copy):
     * no copy of a big file in memory at once. Stores through mappings
     * meanwhile may or may not be in it: its hash is the one of now, so
     * that the next look (pc_note) sees any of them and saves again. */
    shmobj *pc = n->pc && n->pc_full ? n->pc : NULL;
    if (pc) {
        uint64_t lo, hi;
        shm_take_wspan(pc, &lo, &hi);
        if (lo < hi || n->pc_wrote)
            n->pc_hash = shm_hash(pc);
        n->pc_wrote = 0;
        shm_get(pc);
    }
    if (n->size <= PACK_MAX) {
        if (!s->pack || s->pack_len + n->size > PACK_LIMIT) {
            s->pack = (*s->next_blob)++;
            s->pack_len = 0;
        }
        *blob = s->pack;
        *off = s->pack_len;
        s->pack_len += n->size;
    } else {
        *blob = (*s->next_blob)++;
        *off = 0;
    }
    rjob *j = &s->jobs[s->njobs++];
    j->n = n;
    j->buf = pc ? NULL : n->buf;
    j->pc = pc;
    j->len = n->size;
    j->blob = *blob;
    j->off = *off;
    j->cgen = n->cgen;
    if (!pc) {
        n->buf->refs++;
        if (j->buf->frozen < n->size)
            j->buf->frozen = n->size;
    }
    vn_get(&n->vn);
    s->bytes += n->size;
    return 0;
}

static int in_volatile(fsnode *n)
{
    for (int i = 0; n && i < 4096; i++, n = n->parent)
        if (n->pflags & P_VOLATILE)
            return 1;
    return 0;
}

static void mark_volatile(void)
{
    static const char *const names[] = {"tmp", "run"};
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        fsdent *d;
        if (!dir_find(g_root, names[i], &d) && d && LX_S_ISDIR(d->node->vn.mode))
            d->node->pflags |= P_VOLATILE;
    }
}

/* Sockets are not kept: whoever made one binds it again. */
static int keeps(fsnode *n) { return (n->vn.mode & LX_S_IFMT) != LX_S_IFSOCK; }

/* n's number in the manifest; the first time, its 'N' record. */
static uint32_t node_id(struct rsave *s, fsnode *n)
{
    if (n->save_gen == s->gen)
        return n->save_id;
    n->save_gen = s->gen;
    n->save_id = ++s->nnodes;
    bbuf *b = &s->nrec;
    uint32_t mode = n->vn.mode;
    int image = n->lx_ino != 0;
    int ck = C_NONE;
    uint64_t blob = 0, off = 0;
    if (LX_S_ISREG(mode)) {
        if (!image || (n->pflags & P_DATA)) {
            if (!n->size)
                ck = image ? C_EMPTY : C_NONE;
            else if (n->blob && n->saved_cgen == n->cgen) {
                ck = C_BLOB;
                blob = n->blob;
                off = n->blob_off;
            } else if ((n->buf || (n->pc && n->pc_full)) && !add_job(s, n, &blob, &off)) {
                ck = C_BLOB;
            } else {
                ck = image ? C_EMPTY : C_NONE;   /* (out of memory) */
            }
        }
    } else if (LX_S_ISLNK(mode) && n->target) {
        ck = C_TARGET;
    }
    bb_le(b, 'N', 1);
    bb_le(b, n->save_id, 4);
    bb_le(b, (uint64_t)image, 1);
    bb_le(b, (uint64_t)ck, 1);
    bb_le(b, n->vn.ino, 8);
    if (image) {
        char path[K_PATH_MAX];
        int l = img_path(n->lx_ino, path, sizeof(path));
        bb_le(b, n->lx_ino, 4);
        bb_le(b, l < 0 ? 0xffff : (uint64_t)l, 2);
        if (l > 0)
            bb_put(b, path, (size_t)l);
    }
    bb_le(b, mode, 4);
    bb_le(b, n->uid, 4);
    bb_le(b, n->gid, 4);
    bb_le(b, n->nlink, 4);
    bb_le(b, (uint64_t)n->atime, 8);
    bb_le(b, (uint64_t)n->mtime, 8);
    bb_le(b, (uint64_t)n->ctime, 8);
    bb_le(b, n->size, 8);
    bb_le(b, n->rdev, 8);
    if (ck == C_BLOB) {
        bb_le(b, blob, 8);
        bb_le(b, off, 8);
        blob_ref(s, blob);
    } else if (ck == C_TARGET) {
        size_t tl = strlen(n->target);
        if (tl > 0xfffe)
            tl = 0xfffe;
        bb_le(b, tl, 2);
        bb_put(b, n->target, tl);
    }
    return n->save_id;
}

/* The 'D' record of directory d: all its entries (a new directory), or how
 * they differ from the image's. Nothing when they do not. */
static void emit_dir(struct rsave *s, fsnode *d)
{
    if (d->dir_gen == s->gen)
        return;
    d->dir_gen = s->gen;
    if (dir_load(d)) {
        /* Described without the image's entries, they would be saved as
         * deleted: the save waits for memory instead. */
        s->nomem = 1;
        return;
    }
    int whole = d->lx_ino == 0;
    const lx_inode *li = whole ? NULL : &g_inodes[d->lx_ino - 1];
    bbuf *b = &s->drec;
    size_t mark = b->len;
    bb_le(b, 'D', 1);
    size_t at_id = b->len;
    bb_le(b, 0, 4);
    bb_le(b, (uint64_t)whole, 1);
    size_t at_count = b->len;
    bb_le(b, 0, 4);
    uint32_t count = 0, removed = 0;
    for (fsdent *e = d->children; e; e = e->next) {
        if (!keeps(e->node))
            continue;
        if (!whole) {
            uint32_t ino = img_lookup(d->lx_ino, e->name, strlen(e->name));
            if (ino && e->node->lx_ino == ino)
                continue;   /* as in the image */
        }
        size_t nl = strlen(e->name);
        bb_le(b, nl, 1);
        bb_put(b, e->name, nl);
        bb_le(b, node_id(s, e->node), 4);
        count++;
    }
    size_t at_removed = b->len;
    bb_le(b, 0, 4);
    if (!whole) {
        for (uint64_t k = 0; k < li->size && li->where + k < g_ndirents; k++) {
            const lx_dirent *ie = &g_dirents[li->where + k];
            size_t nl = ie->name_len < 255 ? ie->name_len : 255;
            if (ie->name_off + nl > g_strsize)
                continue;
            char name[256];
            memcpy(name, g_strings + ie->name_off, nl);
            name[nl] = 0;
            fsdent *e = dir_get(d, name);
            if (e && keeps(e->node))
                continue;
            bb_le(b, nl, 1);
            bb_put(b, name, nl);
            removed++;
        }
    }
    if (!whole && !count && !removed) {
        /* The same entries as the image's after all. */
        b->len = mark;
        d->pflags &= ~P_DIR;
        return;
    }
    bb_patch32(b, at_id, node_id(s, d));
    bb_patch32(b, at_count, count);
    bb_patch32(b, at_removed, removed);
    s->ndirs++;
}

static int cmp_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

/* Describes what differs from the image; k_lock held. The contents to
 * write stay shared until rootfs_save_finish. NULL: out of memory. */
struct rsave *rootfs_save_prepare(uint64_t *next_blob)
{
    struct rsave *s = calloc(1, sizeof(*s));
    if (!s)
        return NULL;
    s->gen = ++g_save_gen;
    if (!s->gen)
        s->gen = ++g_save_gen;
    s->next_blob = next_blob;
    mark_volatile();
    for (fsnode *n = g_changes, *next; n; n = next) {
        next = n->ch_next;
        if (n->blob)
            blob_ref(s, n->blob);   /* it reads from there, saved or not */
        if (n->gone || in_volatile(n))
            continue;
        if (LX_S_ISDIR(n->vn.mode) && (n->pflags & P_DIR))
            emit_dir(s, n);
        if (n->lx_ino && (n->pflags & (P_META | P_DATA)))
            node_id(s, n);
        if (!(n->pflags & (P_META | P_DATA | P_DIR)) && !n->blob)
            ch_unlist(n);
    }
    if (s->nrec.bad || s->drec.bad)
        s->nomem = 1;
    if (!s->nomem) {
        /* The body: the 'N' records, then the 'D' records. */
        bb_put(&s->nrec, s->drec.p, s->drec.len);
        if (s->nrec.bad)
            s->nomem = 1;
    }
    if (s->nblobs) {
        qsort(s->blobs, s->nblobs, sizeof(uint64_t), cmp_u64);
        size_t k = 1;
        for (size_t i = 1; i < s->nblobs; i++)
            if (s->blobs[i] != s->blobs[k - 1])
                s->blobs[k++] = s->blobs[i];
        s->nblobs = k;
    }
    if (s->nomem) {
        rootfs_save_finish(s, 0);
        return NULL;
    }
    return s;
}

const uint8_t *rootfs_save_body(const struct rsave *s, size_t *len, uint32_t *nnodes, uint32_t *ndirs)
{
    *len = s->nrec.len;
    *nnodes = s->nnodes;
    *ndirs = s->ndirs;
    return s->nrec.p ? s->nrec.p : (const uint8_t *)"";
}

size_t rootfs_save_njobs(const struct rsave *s) { return s->njobs; }
uint64_t rootfs_save_bytes(const struct rsave *s) { return s->bytes; }
/* Job i: len bytes at data, for blob at off. The jobs of one pack come one
 * after the other, at growing offsets, and the packs in turn. */
void rootfs_save_job(const struct rsave *s, size_t i, const uint8_t **data, uint64_t *len, uint64_t *blob,
                     uint64_t *off, int *packed)
{
    const rjob *j = &s->jobs[i];
    *data = j->buf ? j->buf->d : NULL;   /* (NULL: rootfs_save_copy) */
    *len = j->len;
    *blob = j->blob;
    *off = j->off;
    *packed = j->len <= PACK_MAX;
}

void rootfs_save_copy(const struct rsave *s, size_t i, uint64_t at, void *buf, size_t len)
{
    const rjob *j = &s->jobs[i];
    long r = j->pc ? shm_pread(j->pc, buf, len, at) : 0;
    if (r < 0)
        r = 0;
    if ((size_t)r < len)
        memset((uint8_t *)buf + r, 0, len - (size_t)r);   /* (cut short meanwhile) */
}

/* The blobs this state needs (sorted): what the manifest names, and what
 * files read from. */
const uint64_t *rootfs_save_blobs(const struct rsave *s, size_t *n)
{
    *n = s->nblobs;
    return s->blobs;
}

/* The blobs files read from now (sorted, malloc'd): after a boot, what the
 * loaded manifest still needs. */
uint64_t *rootfs_blobs(size_t *n)
{
    size_t k = 0, cap = 256;
    uint64_t *v = malloc(cap * sizeof(*v));
    for (fsnode *x = g_changes; v && x; x = x->ch_next) {
        if (!x->blob)
            continue;
        if (k == cap) {
            uint64_t *w = realloc(v, (cap *= 2) * sizeof(*v));
            if (!w) {
                free(v);
                v = NULL;
                break;
            }
            v = w;
        }
        v[k++] = x->blob;
    }
    if (!v) {
        *n = 0;
        return NULL;
    }
    qsort(v, k, sizeof(*v), cmp_u64);
    size_t u = 0;
    for (size_t i = 0; i < k; i++)
        if (!u || v[i] != v[u - 1])
            v[u++] = v[i];
    *n = u;
    return v;
}

/* The save ended (ok: its manifest is complete on the card); k_lock held.
 * Saved contents that did not change meanwhile now come from their blob,
 * and the memory copy of the big ones goes. */
void rootfs_save_finish(struct rsave *s, int ok)
{
    for (size_t i = 0; i < s->njobs; i++) {
        rjob *j = &s->jobs[i];
        fsnode *n = j->n;
        /* A file deleted meanwhile (open still) keeps reading from memory:
         * the next save lets its blob go. */
        if (ok && !n->gone) {
            n->blob = j->blob;
            n->blob_off = j->off;
            n->saved_cgen = j->cgen;
            ch_list(n);   /* while it reads from its blob, the blob is kept */
            if (j->buf && n->cgen == j->cgen && n->buf == j->buf && (n->size > KEEP_SMALL || g_mem > KEEP_TOTAL)) {
                fbuf_put(n->buf);
                n->buf = NULL;
            }
        }
        if (j->buf) {
            j->buf->frozen = 0;
            fbuf_put(j->buf);
        }
        shm_put(j->pc);
        vn_put(&n->vn);
    }
    free(s->jobs);
    free(s->blobs);
    free(s->nrec.p);
    free(s->drec.p);
    free(s);
    if (ok)
        pc_trim();   /* page caches that waited for this save may go now */
}

/* ---- loading a manifest at boot -------------------------------------------- */

typedef struct {
    const uint8_t *p, *end;
    int bad;
} rd;

static uint64_t rd_le(rd *r, int bytes)
{
    if (r->bad || r->end - r->p < bytes) {
        r->bad = 1;
        return 0;
    }
    uint64_t v = 0;
    for (int i = 0; i < bytes; i++)
        v |= (uint64_t)r->p[i] << (8 * i);
    r->p += bytes;
    return v;
}

static const char *rd_bytes(rd *r, size_t n)
{
    if (r->bad || (size_t)(r->end - r->p) < n) {
        r->bad = 1;
        return NULL;
    }
    const char *s = (const char *)r->p;
    r->p += n;
    return s;
}

static int name_ok(const char *s, size_t n)
{
    if (!s || !n || (n == 1 && s[0] == '.') || (n == 2 && s[0] == '.' && s[1] == '.'))
        return 0;
    for (size_t i = 0; i < n; i++)
        if (s[i] == '/' || !s[i])
            return 0;
    return 1;
}

typedef struct {
    uint32_t id, mode, uid, gid, nlink, lx_ino;
    int image, ck;
    uint64_t ino, size, rdev, blob, off;
    int64_t atime, mtime, ctime;
    const char *path, *target;
    size_t plen, tlen;   /* plen 0xffff: unknown */
} nrec;

static int read_nrec(rd *r, nrec *x)
{
    memset(x, 0, sizeof(*x));
    if (rd_le(r, 1) != 'N')
        r->bad = 1;
    x->id = (uint32_t)rd_le(r, 4);
    x->image = (int)rd_le(r, 1);
    x->ck = (int)rd_le(r, 1);
    x->ino = rd_le(r, 8);
    if (x->image == 1) {
        x->lx_ino = (uint32_t)rd_le(r, 4);
        x->plen = (size_t)rd_le(r, 2);
        x->path = x->plen == 0xffff ? "" : rd_bytes(r, x->plen);
    } else if (x->image) {
        r->bad = 1;
    }
    x->mode = (uint32_t)rd_le(r, 4);
    x->uid = (uint32_t)rd_le(r, 4);
    x->gid = (uint32_t)rd_le(r, 4);
    x->nlink = (uint32_t)rd_le(r, 4);
    x->atime = (int64_t)rd_le(r, 8);
    x->mtime = (int64_t)rd_le(r, 8);
    x->ctime = (int64_t)rd_le(r, 8);
    x->size = rd_le(r, 8);
    x->rdev = rd_le(r, 8);
    if (x->ck == C_BLOB) {
        x->blob = rd_le(r, 8);
        x->off = rd_le(r, 8);
        if (!x->blob || !LX_S_ISREG(x->mode))
            r->bad = 1;
    } else if (x->ck == C_TARGET) {
        x->tlen = (size_t)rd_le(r, 2);
        x->target = rd_bytes(r, x->tlen);
        if (!LX_S_ISLNK(x->mode))
            r->bad = 1;
    } else if (x->ck == C_EMPTY) {
        if (!LX_S_ISREG(x->mode))
            r->bad = 1;
    } else if (x->ck != C_NONE) {
        r->bad = 1;
    }
    switch (x->mode & LX_S_IFMT) {
    case LX_S_IFREG: case LX_S_IFDIR: case LX_S_IFLNK: case LX_S_IFIFO: case LX_S_IFCHR: case LX_S_IFBLK:
        break;
    default:
        r->bad = 1;
    }
    return r->bad ? -1 : 0;
}

/* One 'D' record: calls fn for each entry (name, id) and each removed name
 * (id 0). */
static int read_drec(rd *r, uint32_t nnodes, uint32_t *dir, int *whole,
                     void (*fn)(void *arg, const char *name, size_t nl, uint32_t id), void *arg)
{
    if (rd_le(r, 1) != 'D')
        r->bad = 1;
    *dir = (uint32_t)rd_le(r, 4);
    *whole = (int)rd_le(r, 1);
    if (!*dir || *dir > nnodes || *whole > 1)
        r->bad = 1;
    for (int pass = 0; pass < 2 && !r->bad; pass++) {
        uint32_t count = (uint32_t)rd_le(r, 4);
        for (uint32_t i = 0; i < count && !r->bad; i++) {
            size_t nl = (size_t)rd_le(r, 1);
            const char *name = rd_bytes(r, nl);
            uint32_t id = pass == 0 ? (uint32_t)rd_le(r, 4) : 0;
            if (!name_ok(name, nl) || (pass == 0 && (!id || id > nnodes)))
                r->bad = 1;
            else if (fn)
                fn(arg, name, nl, id);
        }
    }
    return r->bad ? -1 : 0;
}

typedef struct {
    fsnode **nodes;
    fsnode *dir;
    int fixup;
    int nomem;   /* memory ran out: some of it is not applied */
} apply_ctx;

static void apply_entry(void *arg, const char *name, size_t nl, uint32_t id)
{
    apply_ctx *a = arg;
    char nm[256];
    memcpy(nm, name, nl);
    nm[nl] = 0;
    fsnode *d = a->dir, *child = id ? a->nodes[id] : NULL;
    if (a->fixup) {
        /* A directory's place is the one its final entry says. */
        if (child && LX_S_ISDIR(child->vn.mode)) {
            child->parent = d;
            free(child->name);
            child->name = strdup(nm);
        }
        return;
    }
    fsdent *e;
    if (dir_find(d, nm, &e)) {
        a->nomem = 1;
        return;
    }
    /* (A node's parent link goes with the entry that made it.) */
    int linked = e && e->node->parent == d && e->node->name && !strcmp(e->node->name, nm);
    if (!id) {   /* removed */
        if (e) {
            if (linked)
                e->node->parent = NULL;
            dir_unlink(d, e);
        }
        return;
    }
    if (!child)
        return;
    if (e) {
        if (linked && e->node != child)
            e->node->parent = NULL;
        e->node = child;
        if (!child->parent) {
            child->parent = d;
            free(child->name);
            child->name = strdup(nm);
        }
    } else if (dir_add(d, nm, child)) {
        a->nomem = 1;
    }
}

/* Applies a saved manifest over the image (at boot, before anything runs).
 * same_image: it was made over this image. -1 when it does not parse
 * (nothing changed then); -2 when memory ran out (some of it may be
 * applied: the tree is not the saved state, and must not be saved over
 * it). */
int rootfs_load(const uint8_t *body, size_t len, uint32_t nnodes, uint32_t ndirs, int same_image)
{
    /* First all of it is checked, so that a bad one changes nothing. */
    rd r = {body, body + len, 0};
    nrec x;
    for (uint32_t k = 1; k <= nnodes; k++)
        if (read_nrec(&r, &x) || x.id != k || (x.ck == C_TARGET && !x.target))
            return -1;
    uint32_t dir;
    int whole;
    for (uint32_t k = 0; k < ndirs; k++)
        if (read_drec(&r, nnodes, &dir, &whole, NULL, NULL))
            return -1;
    if (r.p != r.end)
        return -1;

    fsnode **nodes = calloc((size_t)nnodes + 1, sizeof(*nodes));
    uint32_t *nlinks = calloc((size_t)nnodes + 1, sizeof(*nlinks));
    if (!nodes || !nlinks) {
        free(nodes);
        free(nlinks);
        return -2;   /* (nothing applied; but the other slot is no answer to this) */
    }
    unsigned lost = 0;
    int nomem = 0;
    r = (rd){body, body + len, 0};
    for (uint32_t k = 1; k <= nnodes; k++) {
        read_nrec(&r, &x);
        uint32_t type = x.mode & LX_S_IFMT;
        fsnode *n = NULL;
        if (x.image) {
            uint32_t ino = 0;
            if (same_image && x.lx_ino && x.lx_ino <= g_hdr.count)
                ino = x.lx_ino;
            else if (x.plen != 0xffff)
                ino = img_resolve(x.path, x.plen);
            if (ino && (g_inodes[ino - 1].mode & LX_S_IFMT) != type)
                ino = 0;
            if (ino)
                n = node_from_image(ino);
            /* Not in this image: what stands on its own is made anew. */
            else if ((type != LX_S_IFREG || x.ck == C_BLOB || x.ck == C_EMPTY) && (type != LX_S_IFLNK || x.target))
                n = node_new(x.mode);
            else {
                lost++;
                continue;
            }
            if (!n) {
                nomem = 1;
                continue;
            }
        } else {
            n = node_new(x.mode);
            if (!n) {
                nomem = 1;
                continue;
            }
            n->vn.ino = x.ino;
            if (x.ino >= g_next_ino && x.ino < (1ULL << 40))
                g_next_ino = x.ino + 1;
        }
        nodes[k] = n;
        nlinks[k] = x.nlink;
        n->vn.mode = x.mode;
        n->uid = x.uid;
        n->gid = x.gid;
        n->atime = x.atime;
        n->mtime = x.mtime;
        n->ctime = x.ctime;
        n->rdev = x.rdev;
        if (x.ck == C_BLOB) {
            n->size = x.size;
            n->blob = x.blob;
            n->blob_off = x.off;
            n->cgen = n->saved_cgen = 0;
            n->pflags |= P_DATA;
        } else if (x.ck == C_EMPTY) {
            n->size = 0;
            n->pflags |= P_DATA;
        } else if (x.ck == C_TARGET) {
            free(n->target);
            n->target = str_ndup(x.target, x.tlen);
            n->size = x.tlen;
            if (!n->target)
                nomem = 1;
        } else if (type == LX_S_IFREG && !n->lx_ino) {
            n->size = 0;
        }
        if (n->lx_ino)
            n->pflags |= P_META;
        if (LX_S_ISDIR(x.mode) && !n->lx_ino) {
            n->loaded = 1;
            n->pflags |= P_DIR;
        }
        if (n->lx_ino || LX_S_ISDIR(x.mode) || n->blob)
            ch_list(n);
    }
    const uint8_t *dstart = r.p;
    apply_ctx a = {nodes, NULL, 0, nomem};
    for (uint32_t k = 0; k < ndirs; k++) {
        rd save = r;
        if (read_drec(&r, nnodes, &dir, &whole, NULL, NULL))
            break;
        fsnode *d = nodes[dir];
        if (!d || !LX_S_ISDIR(d->vn.mode))
            continue;
        if (whole || !d->lx_ino) {
            d->loaded = 1;   /* the record has all of it */
        } else if (dir_load(d)) {
            a.nomem = 1;
            continue;
        }
        a.dir = d;
        r = save;
        read_drec(&r, nnodes, &dir, &whole, apply_entry, &a);
        d->pflags |= P_DIR | P_META;
        ch_list(d);
    }
    r = (rd){dstart, body + len, 0};
    a.fixup = 1;
    for (uint32_t k = 0; k < ndirs; k++) {
        rd save = r;
        if (read_drec(&r, nnodes, &dir, &whole, NULL, NULL))
            break;
        if (!nodes[dir] || !LX_S_ISDIR(nodes[dir]->vn.mode))
            continue;
        a.dir = nodes[dir];
        r = save;
        read_drec(&r, nnodes, &dir, &whole, apply_entry, &a);
    }
    for (uint32_t k = 1; k <= nnodes; k++)
        if (nodes[k])
            nodes[k]->nlink = nlinks[k];
    g_root->parent = NULL;
    mark_volatile();
    if (lost)
        klog("rootfs: %u saved node(s) are not in this image and were left out", lost);
    free(nodes);
    free(nlinks);
    return a.nomem ? -2 : 0;
}
