#include "gpu/tile_classes.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#define KEY_EMPTY   0ull
#define KEY_REMOVED 1ull

static inline u64 mix(u64 v, u64 h) {
    h ^= v;
    h *= 0x9E3779B97F4A7C15ull;
    return h ^ (h >> 29);
}

u64 target_texture_class(const D3D12_RESOURCE_DESC1& d, u32 mips, u64 start) {
    // Flags that change how texels are laid out or compressed; the rest (sharing, video, ...) don't apply
    // to the textures here.
    const u32 flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;
    u64 h = 0x5ED6E7A5C1A55ull;
    h = mix((u64)d.Dimension | (u64)d.Format << 8 | (u64)d.Layout << 40, h);
    h = mix(d.Width, h);
    h = mix((u64)d.Height | (u64)d.DepthOrArraySize << 32, h);
    h = mix((u64)mips | (u64)d.SampleDesc.Count << 16 | (u64)d.SampleDesc.Quality << 32, h);
    h = mix((u64)((u32)d.Flags & flags), h);
    h = mix(start, h);
    return h ? h : 1; // 0 means no class
}

static inline u32 slot_of_zero(u64 key, u32 mask) {
    u64 h = key * 0x9E3779B97F4A7C15ull;
    h ^= h >> 29;
    return (u32)(h >> 32) & mask;
}

static inline u32 slot_of(u64 key, u64 klass, u32 capacity) {
    u32 mask = capacity - 1;
    if (!klass)
        return slot_of_zero(key, mask);
    return (u32)(mix(klass, key * 0x9E3779B97F4A7C15ull) >> 32) & mask;
}

static inline u64* tile_find_zero(const TileClassMap* m, u64 key) {
    if (!m->capacity || key <= KEY_REMOVED)
        return nullptr;
    u32 mask = m->capacity - 1;
    for (u32 i = slot_of_zero(key, mask), n = 0; n < m->capacity; i = (i + 1) & mask, n++) {
        TileClassEntry& e = m->entries[i];
        if (e.key == key && e.klass == 0)
            return &e.value;
        if (e.key == KEY_EMPTY)
            return nullptr;
    }
    return nullptr;
}

u64* tile_class_find(const TileClassMap* m, u64 key, u64 klass) {
    if (!m->capacity || key <= KEY_REMOVED)
        return nullptr;
    if (!klass)
        return tile_find_zero(m, key);
    u32 mask = m->capacity - 1;
    for (u32 i = slot_of(key, klass, m->capacity), n = 0; n < m->capacity; i = (i + 1) & mask, n++) {
        TileClassEntry& e = m->entries[i];
        if (e.key == key && e.klass == klass)
            return &e.value;
        if (e.key == KEY_EMPTY)
            return nullptr;
    }
    return nullptr;
}

// Room for one more entry: at most half the entries in use (backward-shift deletion leaves no tombstones).
static bool make_room(TileClassMap* m) {
    if ((m->live + 1) * 2 <= m->capacity)
        return true;
    u32 capacity = 1024;
    while (capacity < (m->live + 1) * 4)
        capacity *= 2;
    TileClassEntry* entries = (TileClassEntry*)calloc(capacity, sizeof(TileClassEntry));
    if (!entries)
        return false;
    u32 mask = capacity - 1;
    for (u32 i = 0; i < m->capacity; i++) {
        const TileClassEntry& e = m->entries[i];
        if (e.key == KEY_EMPTY)
            continue;
        u32 at = slot_of(e.key, e.klass, capacity);
        while (entries[at].key != KEY_EMPTY)
            at = (at + 1) & mask;
        entries[at] = e;
    }
    free(m->entries);
    m->entries = entries;
    m->capacity = capacity;
    m->used = m->live;
    return true;
}

u64* tile_class_get(TileClassMap* m, u64 key, u64 klass) {
    if (key <= KEY_REMOVED)
        return nullptr;
    if (m->capacity) {
        u32 mask = m->capacity - 1;
        for (u32 i = slot_of(key, klass, m->capacity), n = 0; n < m->capacity; i = (i + 1) & mask, n++) {
            TileClassEntry& e = m->entries[i];
            if (e.key == key && e.klass == klass)
                return &e.value;
            if (e.key == KEY_EMPTY) {
                if ((m->live + 1) * 2 <= m->capacity) {
                    e = {key, klass, 0};
                    m->used++;
                    m->live++;
                    return &e.value;
                }
                break;
            }
        }
    }
    if (!make_room(m))
        return nullptr;
    u32 mask = m->capacity - 1;
    u32 at = slot_of(key, klass, m->capacity);
    while (m->entries[at].key != KEY_EMPTY)
        at = (at + 1) & mask;
    m->entries[at] = {key, klass, 0};
    m->used++;
    m->live++;
    return &m->entries[at].value;
}

void tile_class_erase(TileClassMap* m, u64 key, u64 klass) {
    u64* v = tile_class_find(m, key, klass);
    if (!v)
        return;
    TileClassEntry* e = (TileClassEntry*)((u8*)v - offsetof(TileClassEntry, value));
    u32 mask = m->capacity - 1;
    u32 hole = (u32)(e - m->entries);
    for (u32 scan = (hole + 1) & mask;; scan = (scan + 1) & mask) {
        const TileClassEntry& ne = m->entries[scan];
        if (ne.key == KEY_EMPTY) {
            m->entries[hole] = {};
            break;
        }
        u32 home = slot_of(ne.key, ne.klass, m->capacity);
        if (((hole - home) & mask) < ((scan - home) & mask)) {
            m->entries[hole] = ne;
            hole = scan;
        }
    }
    m->used--;
    m->live--;
}

void tile_class_map_free(TileClassMap* m) {
    free(m->entries);
    memset(m, 0, sizeof(*m));
}
