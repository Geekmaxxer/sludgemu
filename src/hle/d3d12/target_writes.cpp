// Target texture GPU-touch entry points for command list recording and submission (hle/d3d12/target_tiles.h).
//
// Since target_tiles.cpp keys every shared tile by (frame_key, class), textures of different classes never
// share a live pool tile and cross-class activation/splitting is unnecessary; these hooks ensure every
// target texture touched by clears or copies is activated before submission.

#include "hle/d3d12/target_writes.h"

#include <stdlib.h>

#include "hle/d3d12/command_list.h"
#include "hle/d3d12/target_tiles.h"
#include "hle/d3d12/views.h"

void list_targets_reset(ConsoleCommandList* self) {
    self->target_write_count = 0;
    self->target_seen_count = 0;
    self->target_layout_count = 0;
}

void list_targets_free(ConsoleCommandList* self) {
    free(self->target_writes);
    free(self->target_seen);
    free(self->target_layouts);
    self->target_writes = nullptr;
    self->target_seen = nullptr;
    self->target_layouts = nullptr;
    self->target_write_capacity = self->target_seen_capacity = self->target_layout_capacity = 0;
    list_targets_reset(self);
}

void list_targets_draw(ConsoleCommandList* self) {
    self->state.targets_pending = 0;
}

void list_targets_clear(ConsoleCommandList* self, u64 console_handle, bool depth) {
    (void)self;
    (void)depth;
    TargetViewInfo info;
    if (!view_target_info(console_handle, &info) || !info.target)
        return;
    target_tiles_touch_id(info.target);
}

void list_targets_copy(ConsoleCommandList* self, void* dst, u32 subresource, TargetWriteKind kind) {
    (void)self;
    (void)subresource;
    (void)kind;
    const ConsoleResource* r = (const ConsoleResource*)dst;
    if (!r || !r->target)
        return;
    target_tiles_touch(r);
}

void list_targets_layer_copy(ConsoleCommandList* self, const ConsoleResource* r, const TargetRange& range,
                             D3D12_BARRIER_LAYOUT layout) {
    (void)self;
    (void)range;
    (void)layout;
    if (!r || !r->target)
        return;
    target_tiles_touch(r);
}

void list_targets_note_layout_id(ConsoleCommandList* self, u32 target, D3D12_BARRIER_LAYOUT layout) {
    (void)self;
    (void)target;
    (void)layout;
}

void list_targets_note_layout(ConsoleCommandList* self, const ConsoleResource* r,
                              D3D12_BARRIER_LAYOUT layout) {
    (void)self;
    (void)r;
    (void)layout;
}

// --- submission ------------------------------------------------------------------------------------

ID3D12CommandList* list_targets_prelude(ConsoleCommandList* list, u32 segment, u32 cursor, GpuListPool* pool,
                                        u64 completed, u32* entry) {
    (void)list;
    (void)segment;
    (void)cursor;
    (void)pool;
    (void)completed;
    (void)entry;
    return nullptr;
}

void list_targets_after(ConsoleCommandList* list, u32 segment, bool ran, u32* cursor) {
    (void)segment;
    (void)ran;
    *cursor = list->target_write_count;
}
