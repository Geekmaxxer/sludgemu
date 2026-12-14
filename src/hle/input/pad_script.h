#pragma once

#include "common/types.h"
#include "hle/input/gameinput.h" // GI_BTN_* button masks, shared with gameinput.cpp

// Scripted virtual-gamepad input for SLUDGE_PAD_SCRIPT (see parse_pad_script in gameinput.cpp).
//
// The env var holds either inline script text or `@<path>` to load the text from a file. A script is a
// sequence of tokens separated by commas and/or whitespace (space, tab, CR, LF); a token starting with
// '#' comments out the rest of its line (LF, CR or CRLF). Each token is one event, entirely within
// the token:
//
//     <start_ms>:<BUTTON>:<hold_ms>
//
// start/hold are decimal digits only (no sign, no overflow; start+hold must not wrap). An empty hold
// field, or 0, means PAD_SCRIPT_DEFAULT_HOLD_MS. At most PAD_SCRIPT_MAX_EVENTS events are taken, and a
// file script is at most PAD_SCRIPT_FILE_MAX_BYTES bytes. Malformed tokens are counted in the parse
// stats and skipped; parsing continues with the next token.
//
// Buttons are case-insensitive: A B X Y MENU START VIEW BACK UP DOWN LEFT RIGHT LB RB LS RS LT RT
// LS_UP LS_DOWN LS_LEFT LS_RIGHT RS_UP RS_DOWN RS_LEFT RS_RIGHT. Simultaneous events combine in the
// consumer (button masks OR together, axes add and clamp); events taken at the same start_ms keep
// their script order, so simultaneous input is deterministic.

static const u32 PAD_SCRIPT_MAX_EVENTS = 4096;
static const usize PAD_SCRIPT_FILE_MAX_BYTES = 256u * 1024u;
static const u64 PAD_SCRIPT_DEFAULT_HOLD_MS = 200;

struct PadScriptEvent {
    u64 start_ms;
    u64 hold_ms;
    u32 button_mask;
    float left_x;
    float left_y;
    float right_x;
    float right_y;
    bool left_trigger;
    bool right_trigger;
    bool logged;
    char name[12];
    u32 seq; // script order among accepted events; sort tie-break for simultaneous events
};

// Whether `elapsed_ms` is inside the event's hold window. Overflow-safe for any start/hold.
inline bool pad_script_event_active(const PadScriptEvent& ev, u64 elapsed_ms) {
    return elapsed_ms >= ev.start_ms && elapsed_ms - ev.start_ms < ev.hold_ms;
}

enum PadScriptFileStatus : u8 {
    PAD_SCRIPT_FILE_OK,
    PAD_SCRIPT_FILE_OPEN_FAILED,
    PAD_SCRIPT_FILE_READ_FAILED,
    PAD_SCRIPT_FILE_TOO_LARGE, // more than the byte limit of content
    PAD_SCRIPT_FILE_ALLOC_FAILED,
};

struct PadScriptParseStats {
    u32 accepted = 0;
    u32 rejected = 0;                        // malformed tokens skipped
    usize first_rejected_offset = (usize)-1; // byte offset of the first rejected token
    bool capped = false;                     // stopped at PAD_SCRIPT_MAX_EVENTS with events left over
    bool alloc_failed = false;               // stopped: the event array could not grow
    bool file_empty = false;                 // an @file source read as zero bytes
    PadScriptFileStatus file_status = PAD_SCRIPT_FILE_OK;
};

// The dynamically grown event array production (and tests) parse into. Zero-initialized means no
// allocation; `events` is freed with free() when the owner is done with the script.
struct PadScript {
    PadScriptEvent* events = nullptr;
    u32 count = 0;
    u32 capacity = 0;
};

// Parses text[0, len) (not assumed NUL-terminated within len), appending accepted events to `script`
// and leaving it sorted by (start_ms, seq). Parsing is token-bounded: a field can never consume
// characters past its token's separator.
PadScriptParseStats parse_pad_script_text(const char* text, usize len, PadScript* script);

// Parses a SLUDGE_PAD_SCRIPT value: inline text, or the file at source+1 when source[0] == '@' (the
// path runs to the NUL at source[len], as in the environment buffer and string literals). A failed or
// empty @file yields no events and reports through the stats' file_status/file_empty.
PadScriptParseStats parse_pad_script_source(const char* source, usize len, PadScript* script);

// Reads a whole file of at most max_bytes bytes (streamed, so the size need not be seekable), returning
// a malloc'd buffer the caller frees. The buffer is NUL-terminated at *out_len (when given), but the
// content may itself contain NULs, so *out_len is authoritative. nullptr on failure, with *status set.
char* pad_script_read_file(const char* path, usize max_bytes, PadScriptFileStatus* status, usize* out_len);
