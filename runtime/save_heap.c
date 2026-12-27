// The save heap: the game keeps one buffer per save file, as large as the served GameDataList says (MetaData,
// SaveDataSize), in the heap "SaveLoad" of the HeapDef table: 3072 KiB on 1.4.3, of which the game's own list takes all
// but 195 KiB. A mod or a merge of mods that adds more save data than that leaves no room for the last buffers, and the
// game then skips those files without an error; footprint.sav (Hero's Path) is the first one lost (#1773). So the port
// reads the sizes of the served list at start and, when they do not fit, serves a HeapDef table with SaveLoad and the
// heaps around it grown by what is missing (romfs.c heapdef_overlay, resolution.c save_heap_grow).
//
// The application pool is sized before the RomFS is there (memory.c mem_init), and the list needs a dictionary from it.
// So the pool grows by a fixed SAVE_HEAP_MAX_KIB, the most the heap may grow by, as soon as a switched-on mod ships a
// GameDataList. Without such a mod, or with TOTK_MODS_SAVE_HEAP=0, nothing changes. Only 1.4.3 gets this: which heaps lie
// around SaveLoad is checked there alone, and a wrong one makes the game abort at start.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <zstd.h>

#include "cfg.h"
#include "host.h"
#include "mods.h"
#include "platform/platform.h"

#define MAX_RAW (64u << 20)
#define MAX_FILES 64              // save files in a list; the game's has 7
#define RESERVE (16u << 10)       // for the heap's own records: about 3 KiB with the game's four buffers

// Any case, as the overlay loader takes a mod's paths (romfs.c index_any_case).
int save_heap_is_list(const char *rel) {
    size_t n = strlen(rel), p = sizeof SAVE_HEAP_LIST - 1, s = sizeof ".byml.zs" - 1;
    return n > p + s && !strncasecmp(rel, SAVE_HEAP_LIST, p) && !strcasecmp(rel + n - s, ".byml.zs");
}

typedef struct { const char *romfs; int found; } Look;

static int list_cb(const char *name, int kind, uint64_t size, void *ctx) {
    (void)size;
    char rel[2100];
    if (kind != PLAT_FS_DIR && snprintf(rel, sizeof rel, "GameData/%s", name) < (int)sizeof rel && save_heap_is_list(rel))
        ((Look *)ctx)->found = 1;
    return 1;
}

static int root_cb(const char *name, int kind, uint64_t size, void *ctx) {
    (void)size;
    char dir[2400];
    if (kind == PLAT_FS_DIR && !strcasecmp(name, "GameData") &&
        snprintf(dir, sizeof dir, "%s/%s", ((Look *)ctx)->romfs, name) < (int)sizeof dir)
        plat_fs_list(dir, list_cb, ctx);
    return 1;
}

static void mod_cb(const char *name, const char *romfs, void *ctx) {
    (void)name;
    Look look = {romfs, 0};
    plat_fs_list(romfs, root_cb, &look);
    if (look.found) *(int *)ctx = 1;
}

// Added to the application pool and the heap cap; first called by mem_init, once totk.ini is read.
uint64_t save_heap_extra_bytes(void) {
    static int found = -1;
    if (found < 0) {
        found = 0;
        if (RT_V143 && cfg_bool("TOTK_MODS_SAVE_HEAP")) mods_peek_romfs(mod_cb, &found);
    }
    return found ? (uint64_t)SAVE_HEAP_MAX_KIB << 10 : 0;
}

// ---- the list: BYML 2 to 7 of either byte order (the game's is big endian, "BY")
typedef struct { const uint8_t *p; size_t n; int big; } List;

static int rd(const List *l, size_t off, unsigned bytes, uint32_t *v) {
    if (off > l->n || l->n - off < bytes) return 0;
    *v = 0;
    for (unsigned i = 0; i < bytes; i++) *v |= (uint32_t)l->p[off + i] << 8 * (l->big ? bytes - 1 - i : i);
    return 1;
}

// The value of the entry `name` with type `type` in the hash node at `node`; 0 when there is none.
static int entry_of(const List *l, uint32_t keys, uint32_t node, const char *name, uint8_t type, uint32_t *v) {
    uint32_t count, k, at;
    if (!rd(l, (size_t)node + 1, 3, &count) || l->p[node] != 0xc1) return 0;
    for (uint32_t i = 0; i < count; i++) {
        size_t e = (size_t)node + 4 + 8 * (size_t)i, len = strlen(name) + 1;
        if (!rd(l, e, 3, &k) || !rd(l, e + 4, 4, v) || !rd(l, (size_t)keys + 4 + 4 * (size_t)k, 4, &at)) return 0;
        size_t s = (size_t)keys + at;
        if (s < l->n && l->n - s >= len && !memcmp(l->p + s, name, len)) return l->p[e + 3] == type;
    }
    return 0;
}

// The sum of MetaData's SaveDataSize; 0 when p is not such a list.
static uint64_t sizes_sum(const uint8_t *p, size_t n) {
    List l = {p, n, n > 1 && p[0] == 'B'};
    uint32_t ver, keys, root, md, a, count, v;
    if (n < 16 || memcmp(p, l.big ? "BY" : "YB", 2) || !rd(&l, 2, 2, &ver) || ver < 2 || ver > 7 ||
        !rd(&l, 4, 4, &keys) || !rd(&l, 12, 4, &root) || !entry_of(&l, keys, root, "MetaData", 0xc1, &md) ||
        !entry_of(&l, keys, md, "SaveDataSize", 0xc0, &a) || !rd(&l, (size_t)a + 1, 3, &count) || p[a] != 0xc0 ||
        !count || count > MAX_FILES)
        return 0;
    size_t types = (size_t)a + 4, values = types + ((count + 3) & ~3u);   // a type byte each, padded, then the values
    uint64_t sum = 0;
    for (uint32_t i = 0; i < count; i++) {
        if (!rd(&l, values + 4 * (size_t)i, 4, &v) || p[types + i] != 0xd1 || v > INT32_MAX) return 0;
        sum += v;
    }
    return sum;
}

// The member `name` of the SARC archive p[0..n) (little endian); NULL when it is not there.
static const uint8_t *member(const uint8_t *p, size_t n, const char *name, size_t *size) {
    List l = {p, n, 0};
    uint32_t head, bom, data, count, attr, lo, hi;
    if (n < 20 || memcmp(p, "SARC", 4) || !rd(&l, 4, 2, &head) || !rd(&l, 6, 2, &bom) || bom != 0xfeff ||
        !rd(&l, 12, 4, &data) || !rd(&l, (size_t)head + 6, 2, &count))
        return NULL;
    size_t names = (size_t)head + 12 + 16 * (size_t)count + 8, len = strlen(name) + 1;
    for (uint32_t i = 0; i < count; i++) {
        size_t e = (size_t)head + 12 + 16 * (size_t)i;
        if (!rd(&l, e + 4, 4, &attr) || !rd(&l, e + 8, 4, &lo) || !rd(&l, e + 12, 4, &hi)) return NULL;
        size_t s = names + 4 * (size_t)(attr & 0xffffff);
        if (s > n || n - s < len || memcmp(p + s, name, len)) continue;
        if (lo > hi || data > n || hi > n - data) return NULL;
        *size = hi - lo;
        return p + data + lo;
    }
    return NULL;
}

// zstd frame in[0..n) with its content size, and with the dictionary dic when it names one: malloc'd, NULL on failure.
static uint8_t *unpack(const void *in, size_t n, const void *dic, size_t dic_n, size_t *raw_n) {
    unsigned long long rn = ZSTD_getFrameContentSize(in, n);
    if (rn == ZSTD_CONTENTSIZE_UNKNOWN || rn == ZSTD_CONTENTSIZE_ERROR || !rn || rn > MAX_RAW) return NULL;
    uint8_t *raw = malloc((size_t)rn);
    ZSTD_DCtx *d = ZSTD_createDCtx();
    size_t got = raw && d ? ZSTD_decompress_usingDict(d, raw, (size_t)rn, in, n, dic, dic_n) : 0;
    ZSTD_freeDCtx(d);
    if (got != rn) {   // an error code is never the content size
        free(raw);
        return NULL;
    }
    *raw_n = (size_t)rn;
    return raw;
}

uint64_t save_heap_need(const char *who, const void *in, size_t n, const void *zsdic, size_t zsdic_n) {
    size_t dics_n = 0, dic_n = 0, raw_n = 0;
    uint8_t *dics = ZSTD_getDictID_fromFrame(in, n) ? unpack(zsdic, zsdic_n, NULL, 0, &dics_n) : NULL;
    const uint8_t *dic = dics ? member(dics, dics_n, "zs.zsdic", &dic_n) : NULL;
    uint8_t *raw = unpack(in, n, dic, dic_n, &raw_n);
    uint64_t sum = raw ? sizes_sum(raw, raw_n) : 0;
    free(raw);
    free(dics);
    if (!sum) {
        rt_log("save heap: cannot read the save file sizes of %s's GameDataList; the save heap keeps its size", who);
        return 0;
    }
    rt_log("save heap: %s's GameDataList asks for %llu bytes of save files", who, (unsigned long long)sum);
    return sum + RESERVE;
}
