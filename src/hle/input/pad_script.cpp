#include "hle/input/pad_script.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool pad_script_is_separator(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == ',';
}

// ASCII case-insensitive equality of a length-bounded button name against a literal.
static bool pad_script_button_eq(const char* name, usize len, const char* want) {
    usize want_len = strlen(want);
    if (len != want_len)
        return false;
    for (usize i = 0; i < len; i++) {
        char a = name[i];
        char b = want[i];
        if (a >= 'A' && a <= 'Z')
            a = (char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z')
            b = (char)(b - 'A' + 'a');
        if (a != b)
            return false;
    }
    return true;
}

// Button/axis/trigger mapping, unchanged from the original inline parser in gameinput.cpp.
static bool pad_script_apply_button(const char* name, usize len, PadScriptEvent* ev) {
    if (pad_script_button_eq(name, len, "A")) {
        ev->button_mask = GI_BTN_A;
    } else if (pad_script_button_eq(name, len, "B")) {
        ev->button_mask = GI_BTN_B;
    } else if (pad_script_button_eq(name, len, "X")) {
        ev->button_mask = GI_BTN_X;
    } else if (pad_script_button_eq(name, len, "Y")) {
        ev->button_mask = GI_BTN_Y;
    } else if (pad_script_button_eq(name, len, "MENU") || pad_script_button_eq(name, len, "START")) {
        ev->button_mask = GI_BTN_MENU;
    } else if (pad_script_button_eq(name, len, "VIEW") || pad_script_button_eq(name, len, "BACK")) {
        ev->button_mask = GI_BTN_VIEW;
    } else if (pad_script_button_eq(name, len, "UP")) {
        ev->button_mask = GI_BTN_DPAD_UP;
    } else if (pad_script_button_eq(name, len, "DOWN")) {
        ev->button_mask = GI_BTN_DPAD_DOWN;
    } else if (pad_script_button_eq(name, len, "LEFT")) {
        ev->button_mask = GI_BTN_DPAD_LEFT;
    } else if (pad_script_button_eq(name, len, "RIGHT")) {
        ev->button_mask = GI_BTN_DPAD_RIGHT;
    } else if (pad_script_button_eq(name, len, "LB")) {
        ev->button_mask = GI_BTN_LB;
    } else if (pad_script_button_eq(name, len, "RB")) {
        ev->button_mask = GI_BTN_RB;
    } else if (pad_script_button_eq(name, len, "LS")) {
        ev->button_mask = GI_BTN_LS;
    } else if (pad_script_button_eq(name, len, "RS")) {
        ev->button_mask = GI_BTN_RS;
    } else if (pad_script_button_eq(name, len, "LT")) {
        ev->left_trigger = true;
    } else if (pad_script_button_eq(name, len, "RT")) {
        ev->right_trigger = true;
    } else if (pad_script_button_eq(name, len, "LS_UP")) {
        ev->left_y = 1.0f;
    } else if (pad_script_button_eq(name, len, "LS_DOWN")) {
        ev->left_y = -1.0f;
    } else if (pad_script_button_eq(name, len, "LS_LEFT")) {
        ev->left_x = -1.0f;
    } else if (pad_script_button_eq(name, len, "LS_RIGHT")) {
        ev->left_x = 1.0f;
    } else if (pad_script_button_eq(name, len, "RS_UP")) {
        ev->right_y = 1.0f;
    } else if (pad_script_button_eq(name, len, "RS_DOWN")) {
        ev->right_y = -1.0f;
    } else if (pad_script_button_eq(name, len, "RS_LEFT")) {
        ev->right_x = -1.0f;
    } else if (pad_script_button_eq(name, len, "RS_RIGHT")) {
        ev->right_x = 1.0f;
    } else {
        return false;
    }
    return true;
}

// Decimal digits only; rejects signs, embedded junk (including a third ':' separator) and values
// past u64 (no saturation, no wrap).
static bool pad_script_parse_u64(const char* p, usize len, u64* out) {
    if (!len)
        return false;
    u64 value = 0;
    for (usize i = 0; i < len; i++) {
        char c = p[i];
        if (c < '0' || c > '9')
            return false;
        u64 digit = (u64)(c - '0');
        if (value > (~(u64)0 - digit) / 10)
            return false;
        value = value * 10 + digit;
    }
    *out = value;
    return true;
}

// Appends one event, growing the array (64, 128, ... up to the event cap). The caller checks the cap
// first, so a false return here is an allocation failure.
static bool pad_script_append(PadScript* script, const PadScriptEvent& ev) {
    if (script->count == script->capacity) {
        u32 next_cap = script->capacity ? script->capacity * 2u : 64u;
        if (next_cap > PAD_SCRIPT_MAX_EVENTS)
            next_cap = PAD_SCRIPT_MAX_EVENTS;
        PadScriptEvent* grown =
            (PadScriptEvent*)realloc(script->events, (usize)next_cap * sizeof(PadScriptEvent));
        if (!grown)
            return false;
        script->events = grown;
        script->capacity = next_cap;
    }
    script->events[script->count++] = ev;
    return true;
}

static int pad_script_cmp_events(const void* a, const void* b) {
    const PadScriptEvent* ea = (const PadScriptEvent*)a;
    const PadScriptEvent* eb = (const PadScriptEvent*)b;
    if (ea->start_ms != eb->start_ms)
        return ea->start_ms < eb->start_ms ? -1 : 1;
    if (ea->seq != eb->seq)
        return ea->seq < eb->seq ? -1 : 1;
    return 0;
}

PadScriptParseStats parse_pad_script_text(const char* text, usize len, PadScript* script) {
    PadScriptParseStats stats;
    usize i = 0;
    while (i < len) {
        while (i < len && pad_script_is_separator(text[i]))
            i++;
        if (i >= len)
            break;
        if (text[i] == '#') {
            // A comment runs to the next CR or LF, so CR-only files comment correctly too.
            while (i < len && text[i] != '\n' && text[i] != '\r')
                i++;
            continue;
        }
        // One token: a maximal run of non-separator bytes. Fields never reach past it, so a
        // malformed token can neither swallow the next line's nor borrow its numbers.
        usize token_start = i;
        while (i < len && !pad_script_is_separator(text[i]))
            i++;
        usize token_end = i;

        // The first two colons separate the fields. Anything after the second colon is the hold
        // field, so a third colon lands in the numeric parser below and is rejected there.
        const char* colon1 = nullptr;
        const char* colon2 = nullptr;
        for (usize k = token_start; k < token_end; k++) {
            if (text[k] != ':')
                continue;
            if (!colon1)
                colon1 = text + k;
            else {
                colon2 = text + k;
                break;
            }
        }

        bool ok = colon1 && colon2;
        PadScriptEvent ev = {};
        u64 start_ms = 0;
        u64 hold_ms = PAD_SCRIPT_DEFAULT_HOLD_MS;
        if (ok)
            ok = pad_script_parse_u64(text + token_start, (usize)(colon1 - (text + token_start)), &start_ms);
        const char* btn = nullptr;
        usize btn_len = 0;
        if (ok) {
            btn = colon1 + 1;
            btn_len = (usize)(colon2 - btn);
            ok = btn_len > 0 && btn_len < sizeof(ev.name);
        }
        if (ok && colon2 + 1 != text + token_end)
            ok = pad_script_parse_u64(colon2 + 1, (usize)(text + token_end - (colon2 + 1)), &hold_ms);
        if (ok && hold_ms == 0)
            hold_ms = PAD_SCRIPT_DEFAULT_HOLD_MS;
        if (ok && hold_ms > ~(u64)0 - start_ms)
            ok = false; // the hold window would wrap past u64 max

        if (ok)
            ok = pad_script_apply_button(btn, btn_len, &ev);
        if (!ok) {
            stats.rejected++;
            if (stats.first_rejected_offset == (usize)-1)
                stats.first_rejected_offset = token_start;
            continue;
        }
        ev.start_ms = start_ms;
        ev.hold_ms = hold_ms;
        ev.seq = script->count;
        memcpy(ev.name, btn, btn_len);
        ev.name[btn_len] = 0;

        if (script->count >= PAD_SCRIPT_MAX_EVENTS) {
            stats.capped = true;
            break;
        }
        if (!pad_script_append(script, ev)) {
            stats.alloc_failed = true;
            break;
        }
        stats.accepted++;
    }
    if (script->count > 1)
        qsort(script->events, script->count, sizeof(PadScriptEvent), pad_script_cmp_events);
    return stats;
}

PadScriptParseStats parse_pad_script_source(const char* source, usize len, PadScript* script) {
    PadScriptParseStats stats;
    if (!len || source[0] != '@')
        return parse_pad_script_text(source, len, script);
    usize file_len = 0;
    char* text = pad_script_read_file(source + 1, PAD_SCRIPT_FILE_MAX_BYTES, &stats.file_status, &file_len);
    if (!text)
        return stats;
    if (!file_len) {
        stats.file_empty = true;
        free(text);
        return stats;
    }
    PadScriptParseStats inner = parse_pad_script_text(text, file_len, script);
    free(text);
    return inner;
}

char* pad_script_read_file(const char* path, usize max_bytes, PadScriptFileStatus* status, usize* out_len) {
    if (status)
        *status = PAD_SCRIPT_FILE_OK;
    if (out_len)
        *out_len = 0;
    FILE* f = fopen(path, "rb");
    if (!f) {
        if (status)
            *status = PAD_SCRIPT_FILE_OPEN_FAILED;
        return nullptr;
    }
    // One byte past the limit is allocated so an oversized file is detected by content, not size
    // metadata: fread until EOF, a read error, or the first byte beyond max_bytes.
    char* text = (char*)malloc(max_bytes + 1);
    if (!text) {
        fclose(f);
        if (status)
            *status = PAD_SCRIPT_FILE_ALLOC_FAILED;
        return nullptr;
    }
    usize got = 0;
    PadScriptFileStatus result = PAD_SCRIPT_FILE_OK;
    while (got <= max_bytes) {
        usize n = fread(text + got, 1, max_bytes + 1 - got, f);
        if (n == 0) {
            if (ferror(f))
                result = PAD_SCRIPT_FILE_READ_FAILED;
            break;
        }
        got += n;
        if (got > max_bytes) {
            result = PAD_SCRIPT_FILE_TOO_LARGE;
            break;
        }
    }
    fclose(f);
    if (result != PAD_SCRIPT_FILE_OK) {
        free(text);
        if (status)
            *status = result;
        return nullptr;
    }
    text[got] = 0;
    if (out_len)
        *out_len = got;
    return text;
}
