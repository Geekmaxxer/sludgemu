#include "gpu/reuse_order.h"

#include <stdlib.h>
#include <string.h>

static bool grow(ReuseOrder* r) {
    u32 capacity = r->capacity ? r->capacity * 2 : 4;
    u32* order = (u32*)realloc(r->order, capacity * sizeof(u32));
    if (!order)
        return false;
    r->order = order;
    u64* submissions = (u64*)realloc(r->submissions, capacity * sizeof(u64));
    if (!submissions)
        return false;
    r->submissions = submissions;
    r->capacity = capacity;
    return true;
}

u32 reuse_take(ReuseOrder* r, u64 completed, bool* created) {
    if (r->count) {
        u32 entry = r->order[r->oldest];
        if (r->submissions[entry] <= completed) {
            *created = false;
            return entry;
        }
    }
    if (r->count == r->capacity && !grow(r))
        return ~0u;
    // The new entry goes where the oldest is, ahead of it: once submitted it is the newest use.
    u32 entry = r->count;
    memmove(r->order + r->oldest + 1, r->order + r->oldest, (r->count - r->oldest) * sizeof(u32));
    r->order[r->oldest] = entry;
    r->submissions[entry] = 0;
    r->count++;
    *created = true;
    return entry;
}

void reuse_submitted(ReuseOrder* r, u32 entry, u64 number) {
    r->submissions[entry] = number;
    r->oldest = (r->oldest + 1) % r->count;
}

bool reuse_drop_oldest(ReuseOrder* r, u64 completed, u32* dropped, u32* moved_from) {
    if (!r->count)
        return false;
    u32 e = r->order[r->oldest];
    if (r->submissions[e] > completed)
        return false;
    u32 tail = r->count - 1 - r->oldest;
    if (tail)
        memmove(r->order + r->oldest, r->order + r->oldest + 1, tail * sizeof(u32));
    r->count--;
    if (!r->count || r->oldest == r->count)
        r->oldest = 0;
    u32 last = r->count;
    if (e != last) {
        r->submissions[e] = r->submissions[last];
        for (u32 i = 0; i < r->count; i++) {
            if (r->order[i] == last) {
                r->order[i] = e;
                break;
            }
        }
    }
    *dropped = e;
    *moved_from = last;
    return true;
}

void reuse_free(ReuseOrder* r) {
    free(r->order);
    free(r->submissions);
    memset(r, 0, sizeof(*r));
}
