#pragma once

#include <d3d12.h>

#include "gpu/page_entries.h"

// Writes scattered runs of dwords into a page of video memory with one dispatch, leaving the dwords between
// them alone. A copy per run costs the GPU microseconds each: a load that changes every other dword of a
// hundred pages made half a million, which held the GPU for two seconds, where Windows resets it.

// What a page stages: its contents, then a bit per dword to write.
#define PAGE_WRITE_STAGED_BYTES ((u32)PT_PAGE_SIZE + PT_PAGE_DWORDS / 8)

// Makes the pass; once. False (nothing logged) on failure.
bool page_write_init(ID3D12Device* device);

// Fills `staged` (PAGE_WRITE_STAGED_BYTES of an upload heap) to write the dwords of `runs` from `contents`.
void page_write_stage(u8* staged, const u32* contents, const PageRun* runs, u32 count);

// Records the write of the page at GPU address `page` from what was staged at GPU address `staged` (both
// dword aligned). Sets the list's compute root signature and pipeline.
void page_write_record(ID3D12GraphicsCommandList* list, u64 page, u64 staged);
