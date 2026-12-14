// Tests for the SLUDGE_PAD_SCRIPT parser (hle/input/pad_script): the same parse_pad_script_text /
// parse_pad_script_source / pad_script_read_file code gameinput.cpp runs, filling the same PadScript
// dynamic event array.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hle/input/pad_script.h"
#include "test.h"

static PadScriptParseStats parse_text(const char* text, PadScript& script) {
    return parse_pad_script_text(text, strlen(text), &script);
}

static void free_script(PadScript& script) {
    free(script.events);
    script = PadScript{};
}

// "<0>:A:100,<10>:A:100,..." for `events` events (starts are i*10, already in script order).
static char* make_script(u32 events) {
    usize cap = (usize)events * 16 + 1;
    char* text = (char*)malloc(cap);
    usize len = 0;
    for (u32 i = 0; i < events; i++)
        len += (usize)snprintf(text + len, cap - len, "%u:A:100,", i * 10u);
    return text;
}

static bool write_test_file(const char* path, const char* data, usize len) {
    FILE* f = fopen(path, "wb");
    if (!f)
        return false;
    bool ok = fwrite(data, 1, len, f) == len;
    return fclose(f) == 0 && ok;
}

static void test_basic() {
    PadScript script;
    // Comma/whitespace separators, LF and CR-only comments, CRLF line endings.
    PadScriptParseStats stats =
        parse_text("# heading\r1000:A:200,2000:B:300\t3000:X:100  4000:Y:50\r\n5000:menu:10 # tail\n",
                   script);
    CHECK(stats.accepted == 5 && stats.rejected == 0 && script.count == 5);
    if (script.count == 5) {
        CHECK(script.events[0].button_mask == GI_BTN_A && script.events[0].hold_ms == 200);
        CHECK(script.events[4].button_mask == GI_BTN_MENU); // case-insensitive button names
        CHECK(strcmp(script.events[4].name, "menu") == 0);  // script spelling kept for logs
    }
    free_script(script);

    // Empty/0 holds keep the 200 ms default; MENU/START and VIEW/BACK are aliases, as before.
    stats = parse_text("1000:A:,2000:A:0,0:MENU:1,1:START:1,2:VIEW:1,3:BACK:1,4:LT:1", script);
    CHECK(stats.accepted == 7 && stats.rejected == 0);
    if (script.count == 7) { // sorted by start: MENU, START, VIEW, BACK, LT, A, A
        CHECK(script.events[0].button_mask == GI_BTN_MENU && script.events[1].button_mask == GI_BTN_MENU);
        CHECK(script.events[2].button_mask == GI_BTN_VIEW && script.events[3].button_mask == GI_BTN_VIEW);
        CHECK(script.events[4].left_trigger && script.events[4].button_mask == 0);
        CHECK(script.events[5].hold_ms == 200 && script.events[6].hold_ms == 200);
    }
    free_script(script);

    // Axis directions, unchanged from the original parser: LS_UP/DOWN/LEFT/RIGHT then RS_*.
    stats = parse_text("0:LS_UP:1,1:LS_DOWN:1,2:LS_LEFT:1,3:LS_RIGHT:1,4:RS_UP:1,5:RS_DOWN:1,6:RS_LEFT:1,"
                       "7:RS_RIGHT:1,8:RS:1,9:LB:1,10:RB:1,11:LS:1",
                       script);
    CHECK(stats.accepted == 12 && stats.rejected == 0);
    if (script.count == 12) {
        const float want[8][4] = {{0, 1, 0, 0}, {0, -1, 0, 0}, {-1, 0, 0, 0}, {1, 0, 0, 0},
                                  {0, 0, 0, 1}, {0, 0, 0, -1}, {0, 0, -1, 0}, {0, 0, 1, 0}};
        for (u32 i = 0; i < 8; i++)
            CHECK(script.events[i].left_x == want[i][0] && script.events[i].left_y == want[i][1] &&
                  script.events[i].right_x == want[i][2] && script.events[i].right_y == want[i][3]);
        CHECK(script.events[8].button_mask == GI_BTN_RS && script.events[9].button_mask == GI_BTN_LB &&
              script.events[10].button_mask == GI_BTN_RB && script.events[11].button_mask == GI_BTN_LS);
    }
    free_script(script);

    stats = parse_text(" # only a comment\n,,\r\n", script);
    CHECK(stats.accepted == 0 && stats.rejected == 0 && script.count == 0 && script.events == nullptr);
    free_script(script);
}

static void test_malformed() {
    // Each malformed token is skipped and counted; the next token still parses, and no field ever
    // borrows characters from across a separator (the next line's colon or numbers).
    const struct {
        const char* text;
        u32 accepted;
        u32 rejected;
    } cases[] = {
        {"1000:A\n2000:B:200", 1, 1},        // missing hold field
        {"1000:\n2000:B:200", 1, 1},         // empty button field
        {"1000:A:200junk,2000:B:200", 1, 1}, // junk after the hold digits
        {"1000:A:200:300,2000:B:200", 1, 1}, // third separator lands in the hold field
        {"junk,1000:A:200", 1, 1},
        {"-1000:A:200,1000:B:200,+5:X:1", 1, 2}, // signs are not digits (strtoull used to wrap them)
        {"1000:A:-5,1000:B:200", 1, 1},
        {"1000:A,2000:B:200", 1, 1},             // two fields only
        {"1000::200,2000:B:200", 1, 1},          // empty button
        {":A:200,2000:B:200", 1, 1},             // empty start
        {"1000:NOPE:200,2000:B:200", 1, 1},      // unknown button
        {"0:LS_RIGHTXXXXXXXXXXXX:100,1:A:100", 1, 1}, // over-long name: rejected, never truncated
        {"18446744073709551616:A:1,2000:B:200", 1, 1}, // start past u64 max
        {"0:A:18446744073709551616,2000:B:200", 1, 1}, // hold past u64 max
        {"18446744073709551615:A:200,2000:B:200", 1, 1}, // start + hold would wrap
    };
    for (const auto& c : cases) {
        PadScript script;
        PadScriptParseStats stats = parse_text(c.text, script);
        CHECK(stats.accepted == c.accepted && stats.rejected == c.rejected && script.count == c.accepted);
        CHECK(stats.first_rejected_offset != (usize)-1 && !stats.capped && !stats.alloc_failed);
        free_script(script);
    }

    // Empty hold at a line end keeps hold 200 and must not steal the next line's start time.
    PadScript script;
    CHECK(parse_text("1000:A:\n2000:B:200", script).accepted == 2);
    if (script.count == 2)
        CHECK(script.events[0].hold_ms == 200 && script.events[1].start_ms == 2000 &&
              script.events[1].hold_ms == 200);
    free_script(script);

    // The largest window that fits exactly, and an active window that cannot wrap.
    CHECK(parse_text("18446744073709551415:A:200", script).accepted == 1);
    if (script.count == 1)
        CHECK(script.events[0].start_ms + script.events[0].hold_ms == ~(u64)0);
    free_script(script);
    PadScriptEvent ev = {};
    ev.start_ms = ~(u64)0 - 100;
    ev.hold_ms = 200;
    CHECK(pad_script_event_active(ev, ev.start_ms) && pad_script_event_active(ev, ~(u64)0) &&
          !pad_script_event_active(ev, ev.start_ms - 1));
}

static void test_ordering_and_limits() {
    // Simultaneous events keep script order after the parse-time sort (deterministic replay).
    PadScript script;
    CHECK(parse_text("500:B:100,100:A:100,500:X:100,500:Y:100", script).accepted == 4);
    if (script.count == 4) {
        CHECK(strcmp(script.events[0].name, "A") == 0 && script.events[0].seq == 1);
        CHECK(strcmp(script.events[1].name, "B") == 0 && script.events[1].seq == 0);
        CHECK(strcmp(script.events[2].name, "X") == 0 && script.events[2].seq == 2);
        CHECK(strcmp(script.events[3].name, "Y") == 0 && script.events[3].seq == 3);
    }
    free_script(script);

    // The real caps: 4096 events fit (well past the old 64 events / 2048 inline bytes), the 4097th
    // valid event is reported as capped instead of being silently dropped.
    char* text = make_script(PAD_SCRIPT_MAX_EVENTS + 1);
    CHECK(text != nullptr && strlen(text) > 2048);
    PadScriptParseStats stats = parse_text(text, script);
    CHECK(stats.accepted == PAD_SCRIPT_MAX_EVENTS && script.count == PAD_SCRIPT_MAX_EVENTS && stats.capped &&
          !stats.alloc_failed);
    if (script.count == PAD_SCRIPT_MAX_EVENTS) {
        CHECK(script.events[64].start_ms == 640 && script.events[64].seq == 64); // past event 64
        CHECK(script.events[PAD_SCRIPT_MAX_EVENTS - 1].start_ms == (PAD_SCRIPT_MAX_EVENTS - 1) * 10u);
    }
    free_script(script);
    free(text);

    // Exactly at the cap is not a truncation.
    text = make_script(PAD_SCRIPT_MAX_EVENTS);
    stats = parse_text(text, script);
    CHECK(stats.accepted == PAD_SCRIPT_MAX_EVENTS && script.count == PAD_SCRIPT_MAX_EVENTS && !stats.capped);
    free_script(script);
    free(text);
}

static void test_file_source() {
    const char* path = "pad_script_test_tmp.txt";
    remove(path);
    PadScript script;

    // @path through the production source parser (gameinput.cpp hands it the env var verbatim).
    const char* missing_source = "@pad_script_test_tmp.txt";
    PadScriptParseStats stats = parse_pad_script_source(missing_source, strlen(missing_source), &script);
    CHECK(stats.file_status == PAD_SCRIPT_FILE_OPEN_FAILED && script.count == 0);
    free_script(script);

    const char* body = "# recorded\r\n1000:A:200\n2000:LS_UP:250,3000:B:200\n";
    CHECK(write_test_file(path, body, strlen(body)));
    char source[64];
    snprintf(source, sizeof(source), "@%s", path);
    stats = parse_pad_script_source(source, strlen(source), &script);
    CHECK(stats.file_status == PAD_SCRIPT_FILE_OK && stats.accepted == 3 && script.count == 3);
    free_script(script);

    // Empty @file reports empty, with no events.
    CHECK(write_test_file(path, "", 0));
    stats = parse_pad_script_source(source, strlen(source), &script);
    CHECK(stats.file_empty && script.count == 0);
    free_script(script);

    // Reader boundaries at a small limit: exactly max_bytes accepted, one more rejected; empty ok.
    PadScriptFileStatus status = PAD_SCRIPT_FILE_OK;
    usize len = 0;
    CHECK(write_test_file(path, "0123456789ABCDEF", 16));
    char* text = pad_script_read_file(path, 16, &status, &len);
    CHECK(text != nullptr && status == PAD_SCRIPT_FILE_OK && len == 16 &&
          strcmp(text, "0123456789ABCDEF") == 0);
    free(text);
    CHECK(write_test_file(path, "0123456789ABCDEFx", 17));
    CHECK(pad_script_read_file(path, 16, &status, &len) == nullptr && status == PAD_SCRIPT_FILE_TOO_LARGE);
    CHECK(write_test_file(path, "", 0));
    text = pad_script_read_file(path, 16, &status, &len);
    CHECK(text != nullptr && status == PAD_SCRIPT_FILE_OK && len == 0 && text[0] == 0);
    free(text);

    // An embedded NUL is content, not a terminator: its token is malformed, the next token parses.
    const char with_nul[] = "0:A:100\0junk,1000:B:100";
    stats = parse_pad_script_text(with_nul, sizeof(with_nul) - 1, &script);
    CHECK(stats.accepted == 1 && stats.rejected == 1 && script.count == 1 &&
          script.events[0].button_mask == GI_BTN_B);
    free_script(script);

    remove(path);
}

void test_pad_script() {
    test_basic();
    test_malformed();
    test_ordering_and_limits();
    test_file_source();
}
