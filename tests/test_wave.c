#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "wave.h"

static void add(KhWaveRow *rows, uint32_t *count, const char *role, uint64_t start, uint64_t end) {
    rows[(*count)++] = (KhWaveRow){role, start, end};
}

/* Mirrors upstream wave-overlap.test.cjs's wave() helper. */
static uint32_t wave(KhWaveRow *rows, uint64_t held_end, uint64_t through_end, uint64_t held_start) {
    static const char *held[] = {"canary", "filler0", "filler1", "guard0", "guard1"};
    static const char *through[] = {"commit", "tail0", "tail1", "tail2", "tail3"};
    uint32_t count = 0;
    add(rows, &count, "trigger", 10, 20);
    for (int i = 0; i < 5; i++) add(rows, &count, held[i], held_start, held_end);
    for (int i = 0; i < 5; i++) add(rows, &count, through[i], 5, through_end);
    return count;
}

int main(void) {
    KhWaveRow rows[16];

    /* Held paths at trigger entry, tails through completion. */
    uint32_t n = wave(rows, 25, 25, 5);
    KhWaveResult r = kh_qualify_overlap(rows, n);
    assert(r.qualified && strcmp(r.mode, "trigger-entry") == 0);

    n = wave(rows, 15, 25, 5);
    assert(kh_qualify_overlap(rows, n).qualified);

    n = wave(rows, 9, 25, 5);
    assert(!kh_qualify_overlap(rows, n).qualified);

    n = wave(rows, 25, 25, 11);
    assert(!kh_qualify_overlap(rows, n).qualified);

    n = wave(rows, 25, 19, 5);
    assert(!kh_qualify_overlap(rows, n).qualified);

    /* A missing role never qualifies. */
    n = wave(rows, 25, 25, 5);
    for (uint32_t i = 0; i < n; i++) if (strcmp(rows[i].role, "canary") == 0) {
        rows[i] = rows[--n];
        break;
    }
    assert(!kh_qualify_overlap(rows, n).qualified);

    n = wave(rows, 25, 25, 5);
    for (uint32_t i = 0; i < n; i++) if (strcmp(rows[i].role, "trigger") == 0) {
        rows[i] = rows[--n];
        break;
    }
    assert(!kh_qualify_overlap(rows, n).qualified);

    /* Duplicate roles: the last row wins, like upstream's Map. */
    n = wave(rows, 25, 25, 5);
    add(rows, &n, "canary", 11, 25); /* too late */
    assert(!kh_qualify_overlap(rows, n).qualified);

    /* Session cleanup keeps the original dedicated clones even when the
       commit/canary roles use copied mounted-filesystem sessions instead. */
    uint32_t dedicated[13] = {
        0x101, 0x102, 0x103, 0x104, 0x105, 0x106, 0x107,
        0x108, 0x109, 0x10a, 0x10b, 0x10c, 0x10d
    };
    uint32_t copied[2] = {0x201, 0x202};
    uint32_t expected[16] = {
        0x101, 0x102, 0x103, 0x104, 0x105, 0x106, 0x107,
        0x108, 0x109, 0x10a, 0x10b, 0x10c, 0x10d, 0x201, 0x202, 0x301
    };
    uint32_t closes[16], close_count = 0;
    assert(kh_wave_session_closes(dedicated, 13, copied, 2, 0x301,
                                  closes, 16, &close_count) == 0);
    assert(close_count == 16 && memcmp(closes, expected, sizeof(expected)) == 0);
    for (uint32_t i = 0; i < close_count; i++) assert(closes[i] != 0x777);

    /* Accidental aliases close once, while zero handles and insufficient
       output capacity fail instead of producing a partial cleanup plan. */
    uint32_t aliased[3] = {1, 2, 3};
    copied[0] = 3; copied[1] = 4;
    assert(kh_wave_session_closes(aliased, 3, copied, 2, 4,
                                  closes, 16, &close_count) == 0);
    assert(close_count == 4 && closes[0] == 1 && closes[1] == 2 &&
           closes[2] == 3 && closes[3] == 4);
    copied[0] = 0;
    assert(kh_wave_session_closes(aliased, 3, copied, 2, 4,
                                  closes, 16, &close_count) == -1);
    copied[0] = 3;
    assert(kh_wave_session_closes(aliased, 3, copied, 2, 4,
                                  closes, 3, &close_count) == -1);
    /* Seven copied sessions (commit/canary/filler/guard/trigger roles). */
    uint32_t seven[7] = {0x201, 0x202, 0x203, 0x204, 0x205, 0x206, 0x207};
    uint32_t closes7[21];
    assert(kh_wave_session_closes(dedicated, 13, seven, 7, 0x301,
                                  closes7, 21, &close_count) == 0);
    assert(close_count == 21 && closes7[13] == 0x201 && closes7[19] == 0x207 &&
           closes7[20] == 0x301);

    /* Campaign planner: production profile 2 goes from the pin straight to
       the positive copy phase (no pre-candidate extent/guard waves), dose 4,
       aim 0x670, burst ladder rung B=5. Seven nul-write steps; alias hit
       stops retained. Profile 1 keeps the extent qualification phase. */
    KhWavePlan plan;
    kh_wave_plan_init(&plan, 2, 3, 12);
    assert(plan.extent_phase == 0 && plan.guard_dose == 4 && plan.burst_pages == 0 &&
           plan.marker_offset == 0x670 && plan.header_step == 0 && plan.aim_rung == 0 &&
           plan.positive_warmup_pending == 0);
    KhWaveObs obs;
    memset(&obs, 0, sizeof(obs));
    obs.pin_result = 0; obs.pin_moves = 1; obs.pin_handle = 0x777;
    obs.canary_result = 0; obs.canary_type = 1;
    obs.trigger_result = 0x2eea02; obs.native_completed = 0;
    obs.commit_result = 0; obs.hole_result = 0; obs.clear_result = 0; obs.pre_result = 0;
    obs.pin_overlapped = 1;
    int close_pin = -1;
    assert(kh_wave_plan_next(&plan, &obs, &close_pin) == KH_WAVE_NEXT_PROFILE_WAVE);
    assert(plan.pin_cached == 1 && plan.copy_attempt == 1 && close_pin == 0);
    obs.post_health_ok = 1; obs.pre_release_used = 0x600;
    assert(plan.extent_phase == 0 && plan.guard_dose == 4 && plan.marker_offset == 0x670 && plan.burst_pages == 0);

    /* Aborted positive wave retries same step. */
    obs.trigger_result = 0x2eea02; obs.trigger_type = 0; obs.native_completed = 1;
    assert(kh_wave_plan_next(&plan, &obs, &close_pin) == KH_WAVE_NEXT_PROFILE_WAVE);
    assert(plan.copy_attempt == 2 && plan.header_step == 0 && plan.marker_offset == 0x670 && plan.guard_dose == 4);

    /* Dead-guard window retries the same step without advancing. */
    obs.native_completed = 0; obs.trigger_result = 0x2eec02; obs.trigger_window_ok = 0;
    assert(kh_wave_plan_next(&plan, &obs, &close_pin) == KH_WAVE_NEXT_PROFILE_WAVE);
    assert(plan.header_step == 0 && plan.window_retries == 1 && plan.placement_uncertain == 0);

    /* Accepted copy waves advance the seven nul-write steps directly. */
    obs.trigger_window_ok = 1;
    assert(kh_wave_plan_next(&plan, &obs, &close_pin) == KH_WAVE_NEXT_PROFILE_WAVE);
    assert(plan.header_step == 1 && plan.copy_attempt == 1 && plan.placement_uncertain == 0);
    assert(kh_wave_plan_next(&plan, &obs, &close_pin) == KH_WAVE_NEXT_PROFILE_WAVE);
    assert(plan.header_step == 2 && plan.copy_attempt == 1 && plan.placement_uncertain == 0);

    /* Finish rung0 (steps 3..6), then wrap stops (single rung). */
    for (int expect_step = 3; expect_step <= 6; expect_step++) {
        assert(kh_wave_plan_next(&plan, &obs, &close_pin) == KH_WAVE_NEXT_PROFILE_WAVE);
        assert(plan.header_step == (uint32_t)expect_step && plan.marker_offset == 0x670 && plan.guard_dose == 4 &&
               plan.burst_pages == 0);
    }
    /* Only one rung (fresh candidate): wrap stops the campaign. */
    assert(kh_wave_plan_next(&plan, &obs, &close_pin) == KH_WAVE_STOP);
    assert(plan.header_step == 0 && plan.aim_rung == 1);

    /* Alias hit stops with found+uncertain (retain handles). */
    obs.alias_hit = 1;
    assert(kh_wave_plan_next(&plan, &obs, &close_pin) == KH_WAVE_STOP);
    assert(plan.alias_found == 1 && plan.placement_uncertain == 1);
    obs.alias_hit = 0;

    /* Profile 2 full positive sweep ends cleanly. */
    kh_wave_plan_init(&plan, 2, 3, 12);
    memset(&obs, 0, sizeof(obs));
    obs.pin_result = 0; obs.pin_moves = 1; obs.pin_handle = 0x778; obs.pin_overlapped = 1;
    obs.canary_result = 0; obs.canary_type = 1; obs.post_health_ok = 1; obs.pre_release_used = 0x600;
    obs.trigger_result = 0x2eea02; obs.native_completed = 1;
    assert(kh_wave_plan_next(&plan, &obs, &close_pin) == KH_WAVE_NEXT_PROFILE_WAVE);
    obs.native_completed = 0; obs.trigger_result = 0x2eec02; obs.trigger_type = 0; obs.trigger_window_ok = 1;
    KhWaveNext nx = KH_WAVE_NEXT_PROFILE_WAVE;
    for (int step = 0; step < 7; step++) {
        nx = kh_wave_plan_next(&plan, &obs, &close_pin);
        if (step == 6) assert(nx == KH_WAVE_STOP);
        else assert(nx == KH_WAVE_NEXT_PROFILE_WAVE);
    }
    assert(plan.placement_uncertain == 0 && plan.alias_found == 0);

    /* A low pre-release cache value retries the same step instead of
       accepting a possibly malformed NUL step. */
    kh_wave_plan_init(&plan, 2, 3, 12);
    memset(&obs, 0, sizeof(obs));
    obs.pin_result = 0; obs.pin_moves = 1; obs.pin_handle = 0x77d; obs.pin_overlapped = 1;
    obs.canary_result = 0; obs.canary_type = 1; obs.post_health_ok = 1;
    obs.pre_release_used = 0x600;
    obs.trigger_result = 0x2eea02; obs.native_completed = 1;
    assert(kh_wave_plan_next(&plan, &obs, &close_pin) == KH_WAVE_NEXT_PROFILE_WAVE);
    obs.native_completed = 0; obs.trigger_result = 0x2eec02; obs.trigger_window_ok = 1;
    obs.pre_release_used = 0x100;
    assert(kh_wave_plan_next(&plan, &obs, &close_pin) == KH_WAVE_NEXT_PROFILE_WAVE);
    assert(plan.header_step == 0 && plan.window_retries == 1);
    obs.pre_release_used = 0x600;
    assert(kh_wave_plan_next(&plan, &obs, &close_pin) == KH_WAVE_NEXT_PROFILE_WAVE);
    assert(plan.header_step == 1);

    /* Positive header waves accept a canary flip as diagnostic when the
       post-wave health is good and no collateral path changed; a failed
       post-health check or collateral change rejects the wave. */
    kh_wave_plan_init(&plan, 2, 3, 12);
    memset(&obs, 0, sizeof(obs));
    obs.pin_result = 0; obs.pin_moves = 1; obs.pin_handle = 0x77b; obs.pin_overlapped = 1;
    obs.canary_result = 0; obs.canary_type = 1; obs.post_health_ok = 1; obs.pre_release_used = 0x600;
    obs.trigger_result = 0x2eea02; obs.native_completed = 1;
    assert(kh_wave_plan_next(&plan, &obs, &close_pin) == KH_WAVE_NEXT_PROFILE_WAVE);
    obs.native_completed = 0; obs.trigger_result = 0x2eec02; obs.trigger_window_ok = 1;
    obs.canary_type = 0; /* canary flip is diagnostic, not blocking */
    assert(kh_wave_plan_next(&plan, &obs, &close_pin) == KH_WAVE_NEXT_PROFILE_WAVE);
    obs.post_health_ok = 0;
    assert(kh_wave_plan_next(&plan, &obs, &close_pin) == KH_WAVE_STOP);
    assert(plan.placement_uncertain == 1);
    kh_wave_plan_init(&plan, 2, 3, 12);
    memset(&obs, 0, sizeof(obs));
    obs.pin_result = 0; obs.pin_moves = 1; obs.pin_handle = 0x77c; obs.pin_overlapped = 1;
    obs.canary_result = 0; obs.canary_type = 1; obs.post_health_ok = 1; obs.pre_release_used = 0x600;
    obs.trigger_result = 0x2eea02; obs.native_completed = 1;
    assert(kh_wave_plan_next(&plan, &obs, &close_pin) == KH_WAVE_NEXT_PROFILE_WAVE);
    obs.native_completed = 0; obs.trigger_result = 0x2eec02; obs.trigger_window_ok = 1;
    obs.collateral_paths = 1;
    assert(kh_wave_plan_next(&plan, &obs, &close_pin) == KH_WAVE_STOP);
    assert(plan.placement_uncertain == 1);

    /* Profile 1 keeps the extent qualification phase and transitions to the
       same dose2/aim0x670/burst0 positive phase after selection. */
    kh_wave_plan_init(&plan, 1, 3, 12);
    assert(plan.extent_phase == 1 && plan.extent_attempt == 1 && plan.guard_dose == 3 && plan.burst_pages == 0 &&
           plan.marker_offset == 0x19a0 && plan.header_step == 0 && plan.aim_rung == 0);
    memset(&obs, 0, sizeof(obs));
    obs.pin_result = 0; obs.pin_moves = 1; obs.pin_handle = 0x779; obs.pin_overlapped = 1;
    obs.canary_result = 0; obs.canary_type = 1;
    obs.trigger_result = 0x2eea02; obs.native_completed = 1;
    assert(kh_wave_plan_next(&plan, &obs, &close_pin) == KH_WAVE_NEXT_PROFILE_WAVE);
    assert(plan.pin_cached == 1 && plan.extent_attempt == 1 && plan.copy_attempt == 0 && close_pin == 0);
    obs.native_completed = 0; obs.trigger_result = 0x202; obs.trigger_type = 0;
    assert(kh_wave_plan_next(&plan, &obs, &close_pin) == KH_WAVE_NEXT_PROFILE_WAVE);
    assert(plan.extent_attempt == 2 && plan.placement_uncertain == 0);
    obs.trigger_result = 0; obs.trigger_type = 1;
    assert(kh_wave_plan_next(&plan, &obs, &close_pin) == KH_WAVE_NEXT_PROFILE_WAVE);
    assert(plan.extent_phase == 0 && plan.copy_attempt == 1 && plan.header_step == 0);
    assert(plan.guard_dose == 2 && plan.marker_offset == 0x670 && plan.burst_pages == 0);

    /* Canary change or ordinary failure stops uncertain. */
    kh_wave_plan_init(&plan, 2, 3, 12);
    memset(&obs, 0, sizeof(obs));
    obs.pin_result = 0; obs.pin_moves = 1; obs.pin_handle = 0x779; obs.pin_overlapped = 1;
    obs.canary_result = 0; obs.canary_type = 1;
    obs.trigger_result = 0x2eea02; obs.native_completed = 1;
    assert(kh_wave_plan_next(&plan, &obs, &close_pin) == KH_WAVE_NEXT_PROFILE_WAVE);
    obs.native_completed = 0; obs.canary_result = 0x2eea02; obs.canary_type = 0;
    assert(kh_wave_plan_next(&plan, &obs, &close_pin) == KH_WAVE_STOP);
    assert(plan.placement_uncertain == 1);

    /* Pin window miss with clean control releases pin and retries up to max. */
    kh_wave_plan_init(&plan, 2, 2, 3);
    memset(&obs, 0, sizeof(obs));
    obs.pin_result = 0; obs.pin_moves = 1; obs.pin_handle = 0x779;
    obs.canary_result = 0; obs.canary_type = 1;
    obs.trigger_result = 0; obs.native_completed = 0;
    obs.commit_result = 0; obs.hole_result = 0; obs.clear_result = 0; obs.pre_result = 0;
    obs.pin_overlapped = 0;
    close_pin = -1;
    assert(kh_wave_plan_next(&plan, &obs, &close_pin) == KH_WAVE_NEXT_PIN_RETRY);
    assert(close_pin == 1 && plan.pin_attempt == 2 && plan.pin_cached == 0);
    assert(kh_wave_plan_next(&plan, &obs, &close_pin) == KH_WAVE_NEXT_PIN_RETRY);
    assert(close_pin == 1 && plan.pin_attempt == 3 && plan.pin_cached == 0);
    close_pin = -1;
    assert(kh_wave_plan_next(&plan, &obs, &close_pin) == KH_WAVE_STOP);
    assert(close_pin == 0 && plan.placement_uncertain == 0);

    /* Profile 0: one abort-control wave after pin then stop. */
    kh_wave_plan_init(&plan, 0, 3, 3);
    memset(&obs, 0, sizeof(obs));
    obs.pin_result = 0; obs.pin_moves = 1; obs.pin_handle = 0x77a; obs.pin_overlapped = 1;
    obs.canary_result = 0; obs.canary_type = 1;
    obs.trigger_result = 0x2eea02; obs.native_completed = 1;
    assert(kh_wave_plan_next(&plan, &obs, &close_pin) == KH_WAVE_NEXT_ABORT_CONTROL);
    assert(plan.pin_cached == 1 && close_pin == 0);
    assert(kh_wave_plan_next(&plan, &obs, &close_pin) == KH_WAVE_STOP);

    /* Bottleneck hole-size closed-loop controller. */
    assert(kh_wave_adjust_hole_size(0x10000, 0, 1, 0) == 0x14000); /* too early: +25% */
    assert(kh_wave_adjust_hole_size(0x10000, 0, 0, 1) == 0x14000); /* spacing too: +25% */
    assert(kh_wave_adjust_hole_size(0x10000, 1, 0, 0) == 0xC000);  /* commit beat hole: -25% */
    assert(kh_wave_adjust_hole_size(0x10000, 1, 1, 0) == 0x14000); /* early flag priority */
    assert(kh_wave_adjust_hole_size(0x10000, 0, 0, 0) == 0x10000); /* non-abort: unchanged */
    assert(kh_wave_adjust_hole_size(0x10000, 1, 0, 0) >= KH_WAVE_HOLE_MIN);
    assert(kh_wave_adjust_hole_size(KH_WAVE_HOLE_MIN, 1, 0, 0) == KH_WAVE_HOLE_MIN);
    assert(kh_wave_adjust_hole_size(KH_WAVE_HOLE_MAX, 0, 1, 0) == KH_WAVE_HOLE_MAX);

    puts("test_wave: ok");
    return 0;
}
