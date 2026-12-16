#pragma once

#include "common/types.h"

// Destination swizzling of Xbox Series DirectStorage: the last step of the console's decoder.
//
// The source holds whole streams one after the other (all first endpoints, all second endpoints, all
// indices...), which compresses better; the destination interleaves them in groups of 16 or 32 KiB that
// each hold a chunk of every stream, which the title's shaders finish unpacking in place.
//
// mode: 1-4, the console's swizzle modes. size: must be a multiple of the mode's group size.
// The buffers must not overlap. Returns false for invalid arguments.
bool dstorage_swizzle(u32 mode, const void* src, void* dst, u64 size);
