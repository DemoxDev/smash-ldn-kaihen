#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "thread_bringup.h"

static const uint64_t TEST_SDK = 0x50000000ULL;
static const uint64_t TEST_ALLOC = 0x10000000ULL;
static const uint64_t TEST_THREAD = 0x12345678ULL;
static const uint64_t TEST_MAIN = 0x60000000ULL;

static KhStateNow ready_state(void) {
    KhStateNow state;
    kh_state_init(&state, "test");
    assert(kh_state_mark(&state, KH_STATE_READY, "test") == 0);
    return state;
}

static uint64_t get64(const uint8_t *frame, uint32_t offset) {
    uint64_t value = 0;
    for (int i = 0; i < 8; i++) value |= (uint64_t)frame[offset + i] << (8 * i);
    return value;
}

/* Drive one worker from EVENTS to the next EVENTS/DONE with good values. */
static void run_one(KhTb *tb) {
    assert(kh_tb_events_ready(tb, 1) == 0);
    assert(kh_tb_frame_written(tb, 1) == 0);
    assert(kh_tb_created(tb, 0, TEST_THREAD + tb->current * 8,
                         KH_FRAME_SENTINEL) == 0);
    assert(kh_tb_signaled(tb, 1) == 0);
    assert(kh_tb_polled(tb, 0, 10) == 0);
    assert(kh_tb_polled(tb, 1, 20) == 0);
    uint64_t values[KH_TB_RESULT_COUNT] = {0, 0, 0x99};
    assert(kh_tb_joined(tb, 0, 0x99, values, KH_TB_RESULT_COUNT) == 0);
    assert(kh_tb_verified(tb, 1, 1) == 0);
}

static void test_begin(void) {
    KhTb tb;
    KhStateNow state = ready_state();
    assert(kh_tb_begin(&tb, 1, &state) == 0);
    assert(tb.count == 1 && tb.phase == KH_TB_PHASE_ALLOC && tb.current == 0);
    assert(!kh_tb_done(&tb) && !kh_tb_failed(&tb));

    KhStateNow unknown;
    kh_state_init(&unknown, "test");
    assert(kh_tb_begin(&tb, 1, &unknown) == -1);
    assert(kh_tb_failed(&tb) && tb.failure == KH_TB_FAIL_STATE);
    assert(strcmp(kh_tb_failure_name(tb.failure), "state is not READY") == 0);

    KhStateNow dirty;
    kh_state_init(&dirty, "test");
    assert(kh_state_mark(&dirty, KH_STATE_READY, "t") == 0);
    assert(kh_state_mark(&dirty, KH_STATE_DIRTY, "t") == 0);
    assert(kh_tb_begin(&tb, 1, &dirty) == -1 && tb.failure == KH_TB_FAIL_STATE);

    assert(kh_tb_begin(&tb, 0, &state) == -1 && tb.failure == KH_TB_FAIL_COUNT);
    assert(kh_tb_begin(&tb, KH_TB_MAX + 1, &state) == -1);
    assert(kh_tb_begin(NULL, 1, &state) == -1);
    assert(kh_tb_begin(&tb, 1, NULL) == -1);
}

static void test_layout(void) {
    KhTb tb;
    KhStateNow state = ready_state();
    KhTbWorker worker;
    assert(kh_tb_begin(&tb, 2, &state) == 0);
    assert(kh_tb_layout(&tb, 0, &worker) == -1); /* no allocation yet */
    assert(kh_tb_allocated(&tb, TEST_ALLOC, KH_TB_ALLOCATION_BYTES, 0, 0) == 0);
    assert(kh_tb_code_ready(&tb, 1, 7) == 0);
    assert(tb.allocation_base == TEST_ALLOC);
    assert(kh_tb_layout(&tb, 0, &worker) == 0);
    assert(worker.frame == TEST_ALLOC + KH_TB_LAYOUT_FRAME);
    assert(worker.slot == TEST_ALLOC + KH_TB_LAYOUT_SLOT);
    assert(worker.start_gate == TEST_ALLOC + KH_TB_LAYOUT_GATE);
    assert(worker.done_gate == worker.start_gate + 0x10);
    assert(worker.flag == TEST_ALLOC + KH_TB_LAYOUT_FLAG);
    assert(worker.stack == TEST_ALLOC + KH_TB_LAYOUT_STACK);
    KhTbWorker second;
    assert(kh_tb_layout(&tb, 1, &second) == 0);
    assert(second.slot == worker.slot + KH_TB_LAYOUT_SLOT_STRIDE);
    assert(second.frame == worker.frame + KH_TB_LAYOUT_FRAME_STRIDE);
    assert(second.stack == worker.stack + KH_TB_LAYOUT_STACK_BYTES);
    assert(second.start_gate == worker.start_gate + KH_TB_LAYOUT_GATE_STRIDE);
    assert(second.flag == worker.flag + KH_TB_LAYOUT_FLAG_STRIDE);
    assert(kh_tb_layout(&tb, 2, &worker) == -1);

    /* The canary path buffer must be its own page-aligned page: descriptors
       pointing inside the 4 KiB IPC page are rejected by the kernel
       (0xd401 InvalidMemoryState, observed in m2f.22) before FS dispatch. */
    assert((KH_TB_WAVE_CANARY_PATH & 0xfff) == 0);
    assert(KH_TB_WAVE_CANARY_PATH >= KH_TB_WAVE_TRIGGER_INPUT + 0x1000);
    assert(KH_TB_WAVE_CANARY_PATH + 0x1000 <= KH_TB_WAVE_OUTPUT);
    assert(KH_TB_WAVE_CANARY_PATH < KH_TB_WAVE_REQUESTS ||
           KH_TB_WAVE_CANARY_PATH >= KH_TB_WAVE_REQUESTS + KH_TB_MAX * 0x1000);

    /* Large hole receive buffer lives past the wave layout region. */
    assert((KH_TB_WAVE_HOLE_OUTPUT & 0xfff) == 0);
    assert(KH_TB_WAVE_HOLE_OUTPUT >= KH_TB_WAVE_OUTPUT + 0x1000);

    /* Tail extent pieces: own pages, distinct from canary/filler/guard. */
    const uint32_t tail_pages[] = {KH_TB_WAVE_TAIL_IN0, KH_TB_WAVE_TAIL_IN1,
                                   KH_TB_WAVE_TAIL_IN2, KH_TB_WAVE_TAIL_IN3};
    for (uint32_t i = 0; i < sizeof(tail_pages) / sizeof(tail_pages[0]); i++) {
        assert((tail_pages[i] & 0xfff) == 0);
        assert(tail_pages[i] >= KH_TB_WAVE_TRIGGER_INPUT + 0x1000);
        assert(tail_pages[i] + 0x1000 <= KH_TB_WAVE_OUTPUT);
        assert(tail_pages[i] != KH_TB_WAVE_CANARY_PATH);
        assert(tail_pages[i] < KH_TB_WAVE_REQUESTS ||
               tail_pages[i] >= KH_TB_WAVE_REQUESTS + KH_TB_MAX * 0x1000);
        for (uint32_t j = i + 1; j < sizeof(tail_pages) / sizeof(tail_pages[0]); j++)
            assert(tail_pages[i] != tail_pages[j]);
    }

    /* Filler/guard RenameFile path buffers each need their own page too,
       all distinct and inside the carve. */
    const uint32_t wave_pages[] = {KH_TB_WAVE_FILLER_SRC, KH_TB_WAVE_FILLER_DST,
                                   KH_TB_WAVE_GUARD_A, KH_TB_WAVE_GUARD_B};
    for (uint32_t i = 0; i < sizeof(wave_pages) / sizeof(wave_pages[0]); i++) {
        assert((wave_pages[i] & 0xfff) == 0);
        assert(wave_pages[i] >= KH_TB_WAVE_TRIGGER_INPUT + 0x1000);
        assert(wave_pages[i] + 0x1000 <= KH_TB_WAVE_OUTPUT);
        assert(wave_pages[i] != KH_TB_WAVE_CANARY_PATH);
        assert(wave_pages[i] != KH_TB_WAVE_TAIL_IN0);
        for (uint32_t j = i + 1; j < sizeof(wave_pages) / sizeof(wave_pages[0]); j++)
            assert(wave_pages[i] != wave_pages[j]);
    }

    /* The malloc pointer is aligned up and the usable size shrinks. */
    KhTb aligned;
    assert(kh_tb_begin(&aligned, 1, &state) == 0);
    assert(kh_tb_allocated(&aligned, TEST_ALLOC + 8, KH_TB_ALLOCATION_BYTES, 0, 0) == 0);
    assert(aligned.allocation_base == TEST_ALLOC + 0x1000);
    assert(aligned.allocation_bytes == KH_TB_ALLOCATION_BYTES - 0xff8);

    /* Zero, short and overflowing allocations are refused. */
    KhTb bad;
    assert(kh_tb_begin(&bad, 1, &state) == 0);
    assert(kh_tb_allocated(&bad, 0, KH_TB_ALLOCATION_BYTES, 0, 0) == -1);
    assert(kh_tb_failed(&bad) && bad.failure == KH_TB_FAIL_ALLOC);
    assert(kh_tb_begin(&bad, 1, &state) == 0);
    assert(kh_tb_allocated(&bad, TEST_ALLOC, KH_TB_LAYOUT_BYTES - 1, 0, 0) == -1);
    assert(kh_tb_begin(&bad, 1, &state) == 0);
    assert(kh_tb_allocated(&bad, TEST_ALLOC + 8, KH_TB_LAYOUT_BYTES, 0, 0) == -1);
    /* A second allocation is out of order. */
    assert(kh_tb_begin(&bad, 1, &state) == 0);
    assert(kh_tb_allocated(&bad, TEST_ALLOC, KH_TB_ALLOCATION_BYTES, 0, 0) == 0);
    assert(kh_tb_allocated(&bad, TEST_ALLOC, KH_TB_ALLOCATION_BYTES, 0, 0) == -1);
    assert(bad.failure == KH_TB_FAIL_STEP);

    /* The malloc pointer itself is 8-aligned. */
    assert(kh_tb_begin(&bad, 1, &state) == 0);
    assert(kh_tb_allocated(&bad, TEST_ALLOC + 4, KH_TB_ALLOCATION_BYTES, 0, 0) == -1);
    assert(bad.failure == KH_TB_FAIL_ALLOC);

    /* The allocation must stay clear of a live range (the worker allocation). */
    assert(kh_tb_begin(&bad, 1, &state) == 0);
    assert(kh_tb_allocated(&bad, TEST_ALLOC, KH_TB_ALLOCATION_BYTES,
                          TEST_ALLOC + 0x1000, 0x20000) == -1);
    assert(bad.failure == KH_TB_FAIL_OVERLAP);
    assert(kh_tb_begin(&bad, 1, &state) == 0);
    assert(kh_tb_allocated(&bad, TEST_ALLOC, KH_TB_ALLOCATION_BYTES,
                          TEST_ALLOC + KH_TB_LAYOUT_BYTES, 0x20000) == 0);
    assert(bad.allocation_base == TEST_ALLOC);
    /* An excluded range that wraps is refused, not treated as empty. */
    assert(kh_tb_begin(&bad, 1, &state) == 0);
    assert(kh_tb_allocated(&bad, TEST_ALLOC, KH_TB_ALLOCATION_BYTES,
                          0xfffffffffffff000ULL, 0x2000) == -1);
    assert(bad.failure == KH_TB_FAIL_OVERLAP);
    /* The bridge carves M2d at worker+0x20000 out of the owned 0x80000. */
    assert(kh_tb_begin(&bad, 1, &state) == 0);
    assert(kh_tb_allocated(&bad, TEST_ALLOC + 0x20000, 0x60000,
                          TEST_ALLOC, 0x20000) == 0);
    assert(bad.allocation_base == TEST_ALLOC + 0x20000);
}

static void test_carve(void) {
    KhTb tb;
    KhStateNow state = ready_state();

    /* Aligned malloc: the whole 0x60000 after the worker is available. */
    assert(kh_tb_begin(&tb, 1, &state) == 0);
    assert(kh_tb_carve(&tb, TEST_ALLOC, 0x80000, 0x20000, TEST_ALLOC, 0x20000) == 0);
    assert(tb.allocation_base == TEST_ALLOC + 0x20000);
    assert(tb.allocation_bytes == 0x60000);

    /* A malloc 0xc80 into a page (headroom 0x380, the hardware case): the
       headroom is subtracted from the carve instead of overrunning. */
    assert(kh_tb_begin(&tb, 1, &state) == 0);
    assert(kh_tb_carve(&tb, TEST_ALLOC + 0xc80, 0x80000, 0x20000,
                       TEST_ALLOC + 0x1000, 0x20000) == 0);
    assert(tb.allocation_base == TEST_ALLOC + 0x1000 + 0x20000);
    assert(tb.allocation_bytes == 0x80000 - 0x380 - 0x20000);
    assert(tb.allocation_base + tb.allocation_bytes ==
           TEST_ALLOC + 0xc80 + 0x80000);

    /* The last byte of the raw block is never claimed: exactly enough passes,
       one byte less fails instead of overrunning. */
    assert(kh_tb_begin(&tb, 1, &state) == 0);
    assert(kh_tb_carve(&tb, TEST_ALLOC + 8, 0x20000 + 0xff8 + 0x50000 - 1, 0x20000,
                       0, 0) == -1);
    assert(tb.failure == KH_TB_FAIL_ALLOC);
    assert(kh_tb_begin(&tb, 1, &state) == 0);
    assert(kh_tb_carve(&tb, TEST_ALLOC + 8, 0x20000 + 0xff8 + 0x50000, 0x20000,
                       0, 0) == 0);
    assert(tb.allocation_base == TEST_ALLOC + 0x1000 + 0x20000);
    assert(tb.allocation_bytes == 0x50000);

    /* Offset alignment, raw size, pointer alignment and phase are enforced. */
    assert(kh_tb_begin(&tb, 1, &state) == 0);
    assert(kh_tb_carve(&tb, TEST_ALLOC, 0x80000, 0x20001, 0, 0) == -1);
    assert(kh_tb_begin(&tb, 1, &state) == 0);
    assert(kh_tb_carve(&tb, TEST_ALLOC, 0x10000, 0x20000, 0, 0) == -1);
    assert(kh_tb_begin(&tb, 1, &state) == 0);
    assert(kh_tb_carve(&tb, 0, 0x80000, 0x20000, 0, 0) == -1);
    assert(kh_tb_begin(&tb, 1, &state) == 0);
    assert(kh_tb_carve(&tb, TEST_ALLOC + 4, 0x80000, 0x20000, 0, 0) == -1);
    assert(kh_tb_begin(&tb, 1, &state) == 0);
    assert(kh_tb_carve(&tb, TEST_ALLOC, 0x80000, 0x20000,
                       TEST_ALLOC + 0x1000, 0x20000) == -1);
    assert(tb.failure == KH_TB_FAIL_OVERLAP);
    assert(kh_tb_begin(&tb, 1, &state) == 0);
    assert(kh_tb_carve(&tb, TEST_ALLOC, 0x80000, 0x20000, 0, 0) == 0);
    assert(kh_tb_carve(&tb, TEST_ALLOC, 0x80000, 0x20000, 0, 0) == -1);
    assert(tb.failure == KH_TB_FAIL_STEP);
}

static void test_plan_frame(void) {
    KhTb tb;
    KhStateNow state = ready_state();
    KhTbWorker worker;
    KhPlan plan;
    static uint8_t frame[KH_TB_FRAME_LIMIT];
    KhFrameProof proof;
    assert(kh_tb_begin(&tb, 1, &state) == 0);
    assert(kh_tb_allocated(&tb, TEST_ALLOC, KH_TB_ALLOCATION_BYTES, 0, 0) == 0);
    assert(kh_tb_code_ready(&tb, 1, 7) == 0);
    assert(kh_tb_layout(&tb, 0, &worker) == 0);

    assert(kh_tb_plan(&tb, 0, TEST_SDK, &plan) == 0);
    assert(plan.count == 3);
    assert(plan.steps[0].kind == KH_STEP_WAIT);
    assert(plan.steps[0].args[0] == worker.start_gate);
    assert(plan.steps[0].function == TEST_SDK + KH_CODE_EVENT_WAIT);
    assert(plan.steps[1].kind == KH_STEP_SET_BYTE);
    assert(plan.steps[1].args[0] == worker.flag && plan.steps[1].args[1] == 1);
    assert(plan.steps[2].kind == KH_STEP_SIGNAL);
    assert(plan.steps[2].args[0] == worker.done_gate);
    assert(kh_tb_plan(&tb, 1, TEST_SDK, &plan) == -1);
    assert(kh_tb_plan(&tb, 0, 0, &plan) == -1);

    assert(kh_tb_frame(&tb, 0, TEST_MAIN, TEST_SDK, frame, sizeof(frame), &proof) == 0);
    assert(proof.logical_calls == 3 && proof.native_calls == 3);
    assert(proof.bytes <= KH_TB_FRAME_LIMIT);
    assert(get64(frame, 0x58) == TEST_MAIN + KH_MAIN_G1);
    assert(get64(frame, 0x68) == worker.frame + proof.chain_offset);
    assert(get64(frame, 0x10) == 0);
    assert(get64(frame, 0x30) == worker.start_gate);
    /* The last logical result is the signal; the frame then exits. */
    assert(proof.logical_result_indices[2] == 2);
    assert(proof.result_offset == KH_FRAME_RESULT + 2 * 8);

    /* Frame build refusals: tiny buffer, no allocation, bad SDK alignment. */
    assert(kh_tb_frame(&tb, 0, TEST_MAIN, TEST_SDK, frame, 0x100, &proof) == -1);
    assert(kh_tb_frame(&tb, 0, TEST_MAIN, TEST_SDK + 1, frame, sizeof(frame), &proof) == -1);
    assert(kh_tb_frame(&tb, 0, TEST_MAIN, TEST_SDK, NULL, sizeof(frame), &proof) == -1);
    KhTb fresh;
    assert(kh_tb_begin(&fresh, 1, &state) == 0);
    assert(kh_tb_frame(&fresh, 0, TEST_MAIN, TEST_SDK, frame, sizeof(frame), &proof) == -1);

    /* Code-pattern comparison: exact length and bytes only. */
    const uint8_t code_a[] = {1, 2, 3, 4}, code_b[] = {1, 2, 3, 4}, code_c[] = {1, 2, 9, 4};
    assert(kh_tb_code_matches(code_a, 4, code_b, 4));
    assert(!kh_tb_code_matches(code_a, 4, code_c, 4));
    assert(!kh_tb_code_matches(code_a, 4, code_b, 3));
    assert(!kh_tb_code_matches(code_a, 0, code_b, 0));
    assert(!kh_tb_code_matches(NULL, 4, code_b, 4));
    assert(!kh_tb_code_matches(code_a, 4, NULL, 4));
}

static void test_sequence(void) {
    KhTb tb;
    KhStateNow state = ready_state();
    KhTbStep step;
    assert(kh_tb_begin(&tb, 1, &state) == 0);
    assert(kh_tb_step(&tb, &step) == 0 && step.phase == KH_TB_PHASE_ALLOC && step.index == 0);
    /* Events before the allocation are out of order. */
    assert(kh_tb_events_ready(&tb, 1) == -1 && tb.failure == KH_TB_FAIL_STEP);

    assert(kh_tb_begin(&tb, 1, &state) == 0);
    assert(kh_tb_allocated(&tb, TEST_ALLOC, KH_TB_ALLOCATION_BYTES, 0, 0) == 0);
    assert(kh_tb_code_ready(&tb, 1, 7) == 0);
    assert(kh_tb_step(&tb, &step) == 0 && step.phase == KH_TB_PHASE_EVENTS);
    run_one(&tb);
    assert(kh_tb_done(&tb));
    assert(tb.joined == 1 && tb.retval[0] == 0x99);
    assert(tb.thread[0] == TEST_THREAD);
    assert(kh_tb_step(&tb, &step) == 0 && step.phase == KH_TB_PHASE_DONE);
}

static void test_thirteen(void) {
    KhTb tb;
    KhStateNow state = ready_state();
    assert(kh_tb_begin(&tb, KH_TB_MAX, &state) == 0);
    assert(kh_tb_allocated(&tb, TEST_ALLOC, KH_TB_ALLOCATION_BYTES, 0, 0) == 0);
    assert(kh_tb_code_ready(&tb, 1, 7) == 0);
    /* Phase-outer: complete each phase for all thirteen workers. */
    for (uint32_t i = 0; i < KH_TB_MAX; i++) {
        assert(tb.current == i && tb.phase == KH_TB_PHASE_EVENTS);
        assert(kh_tb_events_ready(&tb, 1) == 0);
    }
    assert(tb.phase == KH_TB_PHASE_FRAME && tb.current == 0);
    for (uint32_t i = 0; i < KH_TB_MAX; i++) {
        assert(tb.current == i && tb.phase == KH_TB_PHASE_FRAME);
        assert(kh_tb_frame_written(&tb, 1) == 0);
    }
    assert(tb.phase == KH_TB_PHASE_CREATE && tb.current == 0);
    for (uint32_t i = 0; i < KH_TB_MAX; i++) {
        assert(tb.current == i && tb.phase == KH_TB_PHASE_CREATE);
        assert(kh_tb_created(&tb, 0, TEST_THREAD + i * 8, KH_FRAME_SENTINEL) == 0);
    }
    assert(tb.phase == KH_TB_PHASE_SIGNAL && tb.current == 0);
    for (uint32_t i = 0; i < KH_TB_MAX; i++) {
        assert(tb.current == i && tb.phase == KH_TB_PHASE_SIGNAL);
        assert(kh_tb_signaled(&tb, 1) == 0);
    }
    assert(tb.phase == KH_TB_PHASE_TRYWAIT && tb.current == 0);
    for (uint32_t i = 0; i < KH_TB_MAX; i++) {
        assert(tb.current == i && tb.phase == KH_TB_PHASE_TRYWAIT);
        assert(kh_tb_polled(&tb, 1, 1) == 0);
        assert(tb.polls == 0); /* reset per worker */
    }
    assert(tb.phase == KH_TB_PHASE_JOIN && tb.current == 0);
    uint64_t values[KH_TB_RESULT_COUNT] = {0, 0, 0x99};
    for (uint32_t i = 0; i < KH_TB_MAX; i++) {
        assert(tb.current == i && tb.phase == KH_TB_PHASE_JOIN);
        assert(kh_tb_joined(&tb, 0, 0x99, values, KH_TB_RESULT_COUNT) == 0);
        assert(tb.joined == i + 1);
        assert(tb.thread[i] == TEST_THREAD + i * 8);
    }
    assert(tb.phase == KH_TB_PHASE_VERIFY && tb.current == 0);
    for (uint32_t i = 0; i < KH_TB_MAX; i++) {
        assert(tb.current == i && tb.phase == KH_TB_PHASE_VERIFY);
        assert(kh_tb_verified(&tb, 1, 1) == 0);
    }
    assert(kh_tb_done(&tb));
}

static void test_failures(void) {
    KhTb tb;
    KhStateNow state = ready_state();
    KhStateNow dirty = state;
    assert(kh_state_mark(&dirty, KH_STATE_DIRTY, "t") == 0);

    /* Event/frame chain failures. */
    assert(kh_tb_begin(&tb, 1, &state) == 0);
    assert(kh_tb_allocated(&tb, TEST_ALLOC, KH_TB_ALLOCATION_BYTES, 0, 0) == 0);
    assert(kh_tb_code_ready(&tb, 0, 7) == 0);
    assert(tb.phase == KH_TB_PHASE_SEARCH && tb.search == 0);
    /* No window resolves: the shift decision fails closed after the last one. */
    for (int i = 0; i < 6; i++) assert(kh_tb_search_found(&tb, INT64_MIN) == 0);
    assert(kh_tb_search_found(&tb, INT64_MIN) == -1);
    assert(tb.failure == KH_TB_FAIL_SHIFT);
    assert(kh_tb_begin(&tb, 1, &state) == 0);
    assert(kh_tb_allocated(&tb, TEST_ALLOC, KH_TB_ALLOCATION_BYTES, 0, 0) == 0);
    assert(kh_tb_code_ready(&tb, 1, 7) == 0);
    assert(kh_tb_events_ready(&tb, 0) == -1 && tb.failure == KH_TB_FAIL_EVENTS);
    assert(kh_tb_begin(&tb, 1, &state) == 0);
    assert(kh_tb_allocated(&tb, TEST_ALLOC, KH_TB_ALLOCATION_BYTES, 0, 0) == 0);
    assert(kh_tb_code_ready(&tb, 1, 7) == 0);
    assert(kh_tb_events_ready(&tb, 1) == 0);
    assert(kh_tb_frame_written(&tb, 0) == -1 && tb.failure == KH_TB_FAIL_FRAME);

    /* Thread creation checks: error code, pointer range/alignment, early gate. */
    assert(kh_tb_begin(&tb, 1, &state) == 0);
    assert(kh_tb_allocated(&tb, TEST_ALLOC, KH_TB_ALLOCATION_BYTES, 0, 0) == 0);
    assert(kh_tb_code_ready(&tb, 1, 7) == 0);
    assert(kh_tb_events_ready(&tb, 1) == 0);
    assert(kh_tb_frame_written(&tb, 1) == 0);
    assert(kh_tb_created(&tb, 1, TEST_THREAD, KH_FRAME_SENTINEL) == -1);
    assert(tb.failure == KH_TB_FAIL_CREATE);
    assert(kh_tb_begin(&tb, 1, &state) == 0);
    assert(kh_tb_allocated(&tb, TEST_ALLOC, KH_TB_ALLOCATION_BYTES, 0, 0) == 0);
    assert(kh_tb_code_ready(&tb, 1, 7) == 0);
    assert(kh_tb_events_ready(&tb, 1) == 0);
    assert(kh_tb_frame_written(&tb, 1) == 0);
    assert(kh_tb_created(&tb, 0, 9, KH_FRAME_SENTINEL) == -1);
    assert(tb.failure == KH_TB_FAIL_THREAD);
    assert(kh_tb_begin(&tb, 1, &state) == 0);
    assert(kh_tb_allocated(&tb, TEST_ALLOC, KH_TB_ALLOCATION_BYTES, 0, 0) == 0);
    assert(kh_tb_code_ready(&tb, 1, 7) == 0);
    assert(kh_tb_events_ready(&tb, 1) == 0);
    assert(kh_tb_frame_written(&tb, 1) == 0);
    assert(kh_tb_created(&tb, 0, TEST_THREAD, 0) == -1);
    assert(tb.failure == KH_TB_FAIL_EARLY);

    /* Signal, poll, join, flag and gate failures. */
    assert(kh_tb_begin(&tb, 1, &state) == 0);
    assert(kh_tb_allocated(&tb, TEST_ALLOC, KH_TB_ALLOCATION_BYTES, 0, 0) == 0);
    assert(kh_tb_code_ready(&tb, 1, 7) == 0);
    assert(kh_tb_events_ready(&tb, 1) == 0);
    assert(kh_tb_frame_written(&tb, 1) == 0);
    assert(kh_tb_created(&tb, 0, TEST_THREAD, KH_FRAME_SENTINEL) == 0);
    assert(kh_tb_signaled(&tb, 0) == -1 && tb.failure == KH_TB_FAIL_SIGNAL);

    assert(kh_tb_begin(&tb, 1, &state) == 0);
    assert(kh_tb_allocated(&tb, TEST_ALLOC, KH_TB_ALLOCATION_BYTES, 0, 0) == 0);
    assert(kh_tb_code_ready(&tb, 1, 7) == 0);
    assert(kh_tb_events_ready(&tb, 1) == 0);
    assert(kh_tb_frame_written(&tb, 1) == 0);
    assert(kh_tb_created(&tb, 0, TEST_THREAD, KH_FRAME_SENTINEL) == 0);
    assert(kh_tb_signaled(&tb, 1) == 0);
    assert(kh_tb_polled(&tb, 2, 0) == -1 && tb.failure == KH_TB_FAIL_POLL);

    assert(kh_tb_begin(&tb, 1, &state) == 0);
    assert(kh_tb_allocated(&tb, TEST_ALLOC, KH_TB_ALLOCATION_BYTES, 0, 0) == 0);
    assert(kh_tb_code_ready(&tb, 1, 7) == 0);
    assert(kh_tb_events_ready(&tb, 1) == 0);
    assert(kh_tb_frame_written(&tb, 1) == 0);
    assert(kh_tb_created(&tb, 0, TEST_THREAD, KH_FRAME_SENTINEL) == 0);
    assert(kh_tb_signaled(&tb, 1) == 0);
    assert(kh_tb_polled(&tb, 1, 1) == 0);
    uint64_t values[KH_TB_RESULT_COUNT] = {0, 0, 0x55};
    assert(kh_tb_joined(&tb, 1, 0, values, KH_TB_RESULT_COUNT) == -1 &&
           tb.failure == KH_TB_FAIL_JOIN);

    assert(kh_tb_begin(&tb, 1, &state) == 0);
    assert(kh_tb_allocated(&tb, TEST_ALLOC, KH_TB_ALLOCATION_BYTES, 0, 0) == 0);
    assert(kh_tb_code_ready(&tb, 1, 7) == 0);
    assert(kh_tb_events_ready(&tb, 1) == 0);
    assert(kh_tb_frame_written(&tb, 1) == 0);
    assert(kh_tb_created(&tb, 0, TEST_THREAD, KH_FRAME_SENTINEL) == 0);
    assert(kh_tb_signaled(&tb, 1) == 0);
    assert(kh_tb_polled(&tb, 1, 1) == 0);
    assert(kh_tb_joined(&tb, 0, 0x55, values, KH_TB_RESULT_COUNT) == 0);
    assert(kh_tb_verified(&tb, 0, 1) == -1 && tb.failure == KH_TB_FAIL_FLAG);

    assert(kh_tb_begin(&tb, 1, &state) == 0);
    assert(kh_tb_allocated(&tb, TEST_ALLOC, KH_TB_ALLOCATION_BYTES, 0, 0) == 0);
    assert(kh_tb_code_ready(&tb, 1, 7) == 0);
    assert(kh_tb_events_ready(&tb, 1) == 0);
    assert(kh_tb_frame_written(&tb, 1) == 0);
    assert(kh_tb_created(&tb, 0, TEST_THREAD, KH_FRAME_SENTINEL) == 0);
    assert(kh_tb_signaled(&tb, 1) == 0);
    assert(kh_tb_polled(&tb, 1, 1) == 0);
    assert(kh_tb_joined(&tb, 0, 0x55, values, KH_TB_RESULT_COUNT) == 0);
    assert(kh_tb_verified(&tb, 1, 0) == -1 && tb.failure == KH_TB_FAIL_GATE);

    /* A missing result and a short result block fail; a differing
       `retval` does not (nn::os threads carry no exit value). */
    uint64_t stale[KH_TB_RESULT_COUNT] = {0, KH_FRAME_SENTINEL, 0x55};
    for (int variant = 0; variant < 3; variant++) {
        assert(kh_tb_begin(&tb, 1, &state) == 0);
        assert(kh_tb_allocated(&tb, TEST_ALLOC, KH_TB_ALLOCATION_BYTES, 0, 0) == 0);
        assert(kh_tb_code_ready(&tb, 1, 7) == 0);
        assert(kh_tb_events_ready(&tb, 1) == 0);
        assert(kh_tb_frame_written(&tb, 1) == 0);
        assert(kh_tb_created(&tb, 0, TEST_THREAD, KH_FRAME_SENTINEL) == 0);
        assert(kh_tb_signaled(&tb, 1) == 0);
        assert(kh_tb_polled(&tb, 1, 1) == 0);
        if (variant == 0)
            assert(kh_tb_joined(&tb, 0, 0x55, stale, KH_TB_RESULT_COUNT) == -1 &&
                   tb.failure == KH_TB_FAIL_RESULT);
        else if (variant == 1)
            assert(kh_tb_joined(&tb, 0, 0x55, values, KH_TB_RESULT_COUNT - 1) == -1 &&
                   tb.failure == KH_TB_FAIL_RESULT);
        else
            assert(kh_tb_joined(&tb, 0, 0x54, values, KH_TB_RESULT_COUNT) == 0);
    }

    /* Bounded timeout by elapsed time and by poll count. */
    assert(kh_tb_begin(&tb, 1, &state) == 0);
    assert(kh_tb_allocated(&tb, TEST_ALLOC, KH_TB_ALLOCATION_BYTES, 0, 0) == 0);
    assert(kh_tb_code_ready(&tb, 1, 7) == 0);
    assert(kh_tb_events_ready(&tb, 1) == 0);
    assert(kh_tb_frame_written(&tb, 1) == 0);
    assert(kh_tb_created(&tb, 0, TEST_THREAD, KH_FRAME_SENTINEL) == 0);
    assert(kh_tb_signaled(&tb, 1) == 0);
    assert(kh_tb_polled(&tb, 0, KH_TB_JOIN_TIMEOUT_MS - 1) == 0);
    assert(kh_tb_polled(&tb, 0, KH_TB_JOIN_TIMEOUT_MS) == -1);
    assert(tb.failure == KH_TB_FAIL_TIMEOUT);
    assert(kh_tb_begin(&tb, 1, &state) == 0);
    assert(kh_tb_allocated(&tb, TEST_ALLOC, KH_TB_ALLOCATION_BYTES, 0, 0) == 0);
    assert(kh_tb_code_ready(&tb, 1, 7) == 0);
    assert(kh_tb_events_ready(&tb, 1) == 0);
    assert(kh_tb_frame_written(&tb, 1) == 0);
    assert(kh_tb_created(&tb, 0, TEST_THREAD, KH_FRAME_SENTINEL) == 0);
    assert(kh_tb_signaled(&tb, 1) == 0);
    for (uint32_t i = 0; i + 1 < KH_TB_POLL_LIMIT; i++)
        assert(kh_tb_polled(&tb, 0, 1) == 0);
    assert(kh_tb_polled(&tb, 0, 1) == -1 && tb.failure == KH_TB_FAIL_TIMEOUT);

    /* A failed sequence never accepts more work. */
    assert(kh_tb_events_ready(&tb, 1) == -1);
}

static void test_names(void) {
    assert(strcmp(kh_tb_phase_name(KH_TB_PHASE_CODE), "code") == 0);
    assert(strcmp(kh_tb_phase_name(KH_TB_PHASE_SEARCH), "search") == 0);
    assert(strcmp(kh_tb_phase_name(KH_TB_PHASE_RECHECK), "recheck") == 0);
    assert(strcmp(kh_tb_phase_name(KH_TB_PHASE_TRYWAIT), "trywait") == 0);
    assert(strcmp(kh_tb_phase_name(KH_TB_PHASE_DONE), "done") == 0);
    assert(strcmp(kh_tb_failure_name(KH_TB_FAIL_NONE), "none") == 0);
    assert(strcmp(kh_tb_failure_name(KH_TB_FAIL_CODE), "SDK code pattern differs") == 0);
    assert(strcmp(kh_tb_failure_name(KH_TB_FAIL_SHIFT), "no unique SDK table shift") == 0);
    assert(strcmp(kh_tb_failure_name(KH_TB_FAIL_TIMEOUT), "join timeout") == 0);
    assert(strcmp(kh_tb_phase_name((KhTbPhase)99), "?") == 0);
    assert(strcmp(kh_tb_failure_name((KhTbFailure)99), "?") == 0);
}

static void test_code_resolution(void) {
    KhTb tb;
    KhStateNow state = ready_state();

    /* Pattern search: exact bytes in a bounded window, ambiguity capped at 2. */
    const uint8_t pattern[4] = {0xaa, 0xbb, 0xcc, 0xdd};
    uint8_t window[16] = {0};
    uint64_t first = 0;
    assert(kh_tb_pattern_matches(window, sizeof(window), pattern, 4, 0x1000, &first) == 0);
    memcpy(window + 8, pattern, 4);
    assert(kh_tb_pattern_matches(window, sizeof(window), pattern, 4, 0x1000, &first) == 1);
    assert(first == 0x1008);
    memcpy(window + 2, pattern, 4);
    assert(kh_tb_pattern_matches(window, sizeof(window), pattern, 4, 0x1000, &first) == 2);
    assert(first == 0x1002);
    assert(kh_tb_pattern_matches(window, 10, pattern, 4, 0x1000, &first) == 1);
    assert(first == 0x1002);
    assert(kh_tb_pattern_matches(window, 3, pattern, 4, 0x1000, &first) == 0);
    assert(kh_tb_pattern_matches(NULL, 16, pattern, 4, 0x1000, &first) == 0);
    assert(kh_tb_pattern_matches(window, 16, NULL, 4, 0x1000, &first) == 0);
    assert(kh_tb_pattern_matches(window, 16, pattern, 0, 0x1000, &first) == 0);
    assert(kh_tb_pattern_matches(window, 16, pattern, 4, UINT64_MAX - 4, &first) == 0);

    /* Delta agreement: every found entry must match and at least two must exist. */
    int64_t deltas[KH_TB_CODE_MAX];
    for (uint32_t i = 0; i < KH_TB_CODE_MAX; i++) deltas[i] = INT64_MIN;
    int64_t delta = 0x777;
    uint32_t agreed = 9, found = 9;
    assert(kh_tb_shift_agree(deltas, 7, &delta, &agreed, &found) == KH_TB_SHIFT_NONE);
    assert(found == 0 && agreed == 0);
    deltas[0] = 0x80;
    assert(kh_tb_shift_agree(deltas, 7, &delta, &agreed, &found) == KH_TB_SHIFT_NONE);
    assert(found == 1);
    deltas[1] = 0x80;
    deltas[2] = 0x80;
    assert(kh_tb_shift_agree(deltas, 7, &delta, &agreed, &found) == KH_TB_SHIFT_AGREED);
    assert(delta == 0x80 && agreed == 3 && found == 3);
    deltas[3] = -0x40;
    assert(kh_tb_shift_agree(deltas, 7, &delta, &agreed, &found) == KH_TB_SHIFT_AMBIGUOUS);
    deltas[3] = 0x82; /* not 4-aligned */
    assert(kh_tb_shift_agree(deltas, 7, &delta, &agreed, &found) == KH_TB_SHIFT_AMBIGUOUS);
    deltas[3] = INT64_MIN;
    assert(kh_tb_shift_agree(deltas, 0, &delta, &agreed, &found) == KH_TB_SHIFT_NONE);
    assert(kh_tb_shift_agree(NULL, 7, &delta, &agreed, &found) == KH_TB_SHIFT_NONE);
    assert(kh_tb_shift_agree(deltas, 7, NULL, &agreed, &found) == KH_TB_SHIFT_NONE);

    /* One agreed nonzero shift, rechecked exactly, reaches EVENTS. */
    assert(kh_tb_begin(&tb, 1, &state) == 0);
    assert(kh_tb_allocated(&tb, TEST_ALLOC, KH_TB_ALLOCATION_BYTES, 0, 0) == 0);
    assert(kh_tb_code_ready(&tb, 0, 3) == 0);
    assert(tb.phase == KH_TB_PHASE_SEARCH);
    KhTbStep step;
    assert(kh_tb_step(&tb, &step) == 0 && step.phase == KH_TB_PHASE_SEARCH && step.index == 0);
    assert(kh_tb_search_found(&tb, 0x1000) == 0);
    assert(kh_tb_step(&tb, &step) == 0 && step.index == 1);
    assert(kh_tb_search_found(&tb, 0x1000) == 0);
    assert(tb.phase == KH_TB_PHASE_SEARCH && tb.search == 2);
    assert(kh_tb_search_found(&tb, 0x1000) == 0);
    assert(tb.phase == KH_TB_PHASE_RECHECK);
    assert(tb.delta == 0x1000 && tb.agreed == 3);
    assert(kh_tb_recheck_done(&tb, 0) == -1 && tb.failure == KH_TB_FAIL_CODE);

    assert(kh_tb_begin(&tb, 1, &state) == 0);
    assert(kh_tb_allocated(&tb, TEST_ALLOC, KH_TB_ALLOCATION_BYTES, 0, 0) == 0);
    assert(kh_tb_code_ready(&tb, 0, 2) == 0);
    assert(kh_tb_search_found(&tb, 0x1000) == 0);
    assert(kh_tb_search_found(&tb, 0x1000) == 0);
    assert(tb.phase == KH_TB_PHASE_RECHECK && tb.delta == 0x1000);
    assert(kh_tb_recheck_done(&tb, 1) == 0);
    assert(tb.phase == KH_TB_PHASE_EVENTS);
    /* The agreed shift moves the SDK plan entries, not the shared memset
       and not the main-module chain gadgets. */
    KhPlan plan;
    assert(kh_tb_plan(&tb, 0, TEST_SDK, &plan) == 0);
    assert(plan.steps[0].function == TEST_SDK + 0x1000 + KH_CODE_EVENT_WAIT);
    assert(plan.steps[1].function == TEST_SDK + KH_SDK_MEMSET_OFF);
    assert(plan.steps[2].function == TEST_SDK + 0x1000 + KH_CODE_EVENT_SIGNAL);
    /* The chain gadgets live in main: the SDK shift does not move them. */
    static uint8_t frame[KH_TB_FRAME_LIMIT];
    KhFrameProof proof;
    assert(kh_tb_frame(&tb, 0, TEST_MAIN, TEST_SDK, frame, sizeof(frame), &proof) == 0);
    assert(get64(frame, 0x58) == TEST_MAIN + KH_MAIN_G1);

    /* A 4-aligned but page-unaligned shift is refused, never rounded. */
    KhTb odd;
    assert(kh_tb_begin(&odd, 1, &state) == 0);
    assert(kh_tb_allocated(&odd, TEST_ALLOC, KH_TB_ALLOCATION_BYTES, 0, 0) == 0);
    assert(kh_tb_code_ready(&odd, 0, 2) == 0);
    assert(kh_tb_search_found(&odd, 0x100) == 0);
    assert(kh_tb_search_found(&odd, 0x100) == 0);
    assert(odd.phase == KH_TB_PHASE_RECHECK && odd.delta == 0x100);
    assert(kh_tb_frame(&odd, 0, TEST_MAIN, TEST_SDK, frame, sizeof(frame), &proof) == -1);

    /* A misaligned candidate or a zero shift never resolves. */
    KhTb zero;
    assert(kh_tb_begin(&zero, 1, &state) == 0);
    assert(kh_tb_allocated(&zero, TEST_ALLOC, KH_TB_ALLOCATION_BYTES, 0, 0) == 0);
    assert(kh_tb_code_ready(&zero, 0, 2) == 0);
    assert(kh_tb_search_found(&zero, 0x101) == -1 && zero.failure == KH_TB_FAIL_SHIFT);
    assert(kh_tb_begin(&zero, 1, &state) == 0);
    assert(kh_tb_allocated(&zero, TEST_ALLOC, KH_TB_ALLOCATION_BYTES, 0, 0) == 0);
    assert(kh_tb_code_ready(&zero, 0, 2) == 0);
    assert(kh_tb_search_found(&zero, 0) == 0);
    assert(kh_tb_search_found(&zero, 0) == -1 && zero.failure == KH_TB_FAIL_SHIFT);

    /* Entry counts are bounded and phases are enforced. */
    assert(kh_tb_begin(&tb, 1, &state) == 0);
    assert(kh_tb_allocated(&tb, TEST_ALLOC, KH_TB_ALLOCATION_BYTES, 0, 0) == 0);
    assert(kh_tb_code_ready(&tb, 1, 0) == -1);
    assert(kh_tb_begin(&tb, 1, &state) == 0);
    assert(kh_tb_allocated(&tb, TEST_ALLOC, KH_TB_ALLOCATION_BYTES, 0, 0) == 0);
    assert(kh_tb_code_ready(&tb, 1, KH_TB_CODE_MAX + 1) == -1);
    assert(kh_tb_begin(&tb, 1, &state) == 0);
    assert(kh_tb_allocated(&tb, TEST_ALLOC, KH_TB_ALLOCATION_BYTES, 0, 0) == 0);
    assert(kh_tb_code_ready(&tb, 0, 2) == 0);
    assert(kh_tb_recheck_done(&tb, 1) == -1 && tb.failure == KH_TB_FAIL_STEP);
    assert(kh_tb_search_found(&tb, 0x1000) == -1); /* failed sequence is closed */
}


static void test_wave(void) {
    KhTb tb;
    KhStateNow state = ready_state();
    uint32_t clients[KH_TB_MAX];
    for (uint32_t i = 0; i < KH_TB_MAX; i++) clients[i] = 0x100 + i;
    assert(kh_tb_begin_wave(&tb, &state, 0x40, clients) == 0);
    assert(tb.wave && tb.count == KH_TB_MAX && tb.wave_root == 0x40);
    assert(kh_tb_allocated(&tb, TEST_ALLOC, KH_TB_ALLOCATION_BYTES, 0, 0) == 0);
    assert(kh_tb_code_ready(&tb, 1, 7) == 0);
    /* Wave events: one delivery for all five shared gates. */
    assert(tb.phase == KH_TB_PHASE_EVENTS);
    assert(kh_tb_events_ready(&tb, 1) == 0);
    assert(tb.phase == KH_TB_PHASE_FRAME && tb.current == 0);

    /* Real role plans: commit waits on master, trigger waits on arm. */
    KhPlan plan;
    assert(kh_tb_plan(&tb, 0, TEST_SDK, &plan) == 0);
    assert(plan.steps[0].kind == KH_STEP_WAIT);
    assert(plan.steps[0].args[0] == TEST_ALLOC + KH_TB_WAVE_GATE + KH_GATE_MASTER * KH_TB_WAVE_GATE_STRIDE);
    assert(plan.steps[0].function == TEST_SDK + KH_CODE_EVENT_WAIT);
    assert(kh_tb_plan(&tb, KH_ROLE_TRIGGER, TEST_SDK, &plan) == 0);
    assert(plan.steps[0].args[0] == TEST_ALLOC + KH_TB_WAVE_GATE + KH_GATE_ARM * KH_TB_WAVE_GATE_STRIDE);

    static uint8_t frame[KH_TB_FRAME_BYTES];
    KhFrameProof proof;
    for (uint32_t i = 0; i < KH_TB_MAX; i++) {
        assert(kh_tb_frame(&tb, i, TEST_MAIN, TEST_SDK, frame, sizeof(frame), &proof) == 0);
        assert(tb.expected[i] == proof.native_calls && proof.native_calls >= 3);
        assert(kh_tb_frame_written(&tb, 1) == 0);
    }
    assert(tb.phase == KH_TB_PHASE_CREATE);
    for (uint32_t i = 0; i < KH_TB_MAX; i++) {
        assert(kh_tb_created(&tb, 0, TEST_THREAD + i * 8, KH_FRAME_SENTINEL) == 0);
        assert(tb.phase == KH_TB_PHASE_CREATE && tb.create_stage == 1 && tb.current == i);
        assert(kh_tb_pincore_handle(&tb, 0x9000 + i) == 0);
        assert(tb.create_stage == 2 && tb.kernel_handle[i] == 0x9000 + i);
        assert(kh_tb_pincore_done(&tb) == 0);
    }
    assert(tb.phase == KH_TB_PHASE_SIGNAL);
    /* One ARM signal releases the trigger, which signals master itself. */
    assert(kh_tb_signaled(&tb, 1) == 0);
    assert(tb.phase == KH_TB_PHASE_TRYWAIT && tb.current == 0);
    for (uint32_t i = 0; i < KH_TB_MAX; i++)
        assert(kh_tb_polled(&tb, 1, 1) == 0);
    assert(tb.phase == KH_TB_PHASE_JOIN);
    uint64_t values[32] = {0};
    /* A short result block fails the join; the exact count passes. */
    assert(kh_tb_joined(&tb, 0, 0, values, 3) == -1 && tb.failure == KH_TB_FAIL_RESULT);
    assert(kh_tb_begin_wave(&tb, &state, 0x40, clients) == 0);
    assert(kh_tb_allocated(&tb, TEST_ALLOC, KH_TB_ALLOCATION_BYTES, 0, 0) == 0);
    assert(kh_tb_code_ready(&tb, 1, 7) == 0);
    assert(kh_tb_events_ready(&tb, 1) == 0);
    for (uint32_t i = 0; i < KH_TB_MAX; i++) {
        assert(kh_tb_frame(&tb, i, TEST_MAIN, TEST_SDK, frame, sizeof(frame), &proof) == 0);
        assert(kh_tb_frame_written(&tb, 1) == 0);
    }
    for (uint32_t i = 0; i < KH_TB_MAX; i++) {
        assert(kh_tb_created(&tb, 0, TEST_THREAD + i * 8, KH_FRAME_SENTINEL) == 0);
        assert(tb.phase == KH_TB_PHASE_CREATE && tb.create_stage == 1 && tb.current == i);
        assert(kh_tb_pincore_handle(&tb, 0x9000 + i) == 0);
        assert(tb.create_stage == 2 && tb.kernel_handle[i] == 0x9000 + i);
        assert(kh_tb_pincore_done(&tb) == 0);
    }
    assert(kh_tb_signaled(&tb, 1) == 0);
    for (uint32_t i = 0; i < KH_TB_MAX; i++) assert(kh_tb_polled(&tb, 1, 1) == 0);
    for (uint32_t i = 0; i < KH_TB_MAX; i++)
        assert(kh_tb_joined(&tb, 0, 0, values, tb.expected[i]) == 0);
    assert(tb.phase == KH_TB_PHASE_VERIFY && tb.joined == KH_TB_MAX);
    assert(kh_tb_verified(&tb, 1, 1) == 0);
    assert(tb.phase == KH_TB_PHASE_READBACK && tb.current == 0);
    for (uint32_t s = 0; s < 3; s++) {
        assert(tb.current == s);
        assert(kh_tb_readback_done(&tb, 1) == 0);
    }
    assert(kh_tb_done(&tb));

    /* Multi-wave restart reuses the carve and verified code shift, resets
       join/event progress and takes fresh role handles, without re-running
       ALLOC/CODE. */
    uint64_t alloc_base = tb.allocation_base, alloc_bytes = tb.allocation_bytes;
    int64_t delta = tb.delta;
    uint32_t clients2[KH_TB_MAX];
    for (uint32_t i = 0; i < KH_TB_MAX; i++) clients2[i] = 0x900 + i;
    assert(kh_tb_restart_wave(&tb, 0x41, clients2) == 0);
    assert(tb.phase == KH_TB_PHASE_EVENTS && tb.current == 0 && tb.joined == 0 &&
           tb.polls == 0 && tb.elapsed_ms == 0 && tb.failure == KH_TB_FAIL_NONE);
    assert(tb.wave == 1 && tb.count == KH_TB_MAX && tb.wave_root == 0x41);
    assert(tb.allocation_base == alloc_base && tb.allocation_bytes == alloc_bytes &&
           tb.delta == delta);
    assert(memcmp(tb.wave_clients, clients2, sizeof(clients2)) == 0);
    assert(kh_tb_events_ready(&tb, 1) == 0);
    for (uint32_t i = 0; i < KH_TB_MAX; i++) {
        assert(kh_tb_frame(&tb, i, TEST_MAIN, TEST_SDK, frame, sizeof(frame), &proof) == 0);
        assert(kh_tb_frame_written(&tb, 1) == 0);
    }
    /* Restart is refused mid-wave without corrupting phase. */
    assert(kh_tb_restart_wave(&tb, 0x41, clients2) == -1);
    assert(tb.phase == KH_TB_PHASE_CREATE);
    /* Non-wave sessions cannot restart as waves. */
    assert(kh_tb_begin(&tb, 1, &state) == 0);
    assert(kh_tb_restart_wave(&tb, 0x41, clients2) == -1);

    /* Mini pin wave: hole does not run, so hole_finished=0 is accepted while
       completed_flag must still be 1, and plans come from mini pin plan. */
    assert(kh_tb_begin_wave(&tb, &state, 0x40, clients) == 0);
    assert(kh_tb_allocated(&tb, TEST_ALLOC, KH_TB_ALLOCATION_BYTES, 0, 0) == 0);
    assert(kh_tb_code_ready(&tb, 1, 7) == 0);
    assert(kh_tb_events_ready(&tb, 1) == 0);
    tb.wave_mini_pin = 1;
    KhPlan mp;
    assert(kh_tb_plan(&tb, 1, TEST_SDK, &mp) == 0 && mp.count == 2);
    assert(kh_tb_plan(&tb, 6, TEST_SDK, &mp) == 0 && mp.count > 4);
    for (uint32_t i = 0; i < KH_TB_MAX; i++) {
        assert(kh_tb_frame(&tb, i, TEST_MAIN, TEST_SDK, frame, sizeof(frame), &proof) == 0);
        assert(kh_tb_frame_written(&tb, 1) == 0);
    }
    for (uint32_t i = 0; i < KH_TB_MAX; i++) {
        assert(kh_tb_created(&tb, 0, TEST_THREAD + i * 8, KH_FRAME_SENTINEL) == 0);
        assert(tb.phase == KH_TB_PHASE_CREATE && tb.create_stage == 1 && tb.current == i);
        assert(kh_tb_pincore_handle(&tb, 0x9000 + i) == 0);
        assert(tb.create_stage == 2 && tb.kernel_handle[i] == 0x9000 + i);
        assert(kh_tb_pincore_done(&tb) == 0);
    }
    assert(kh_tb_signaled(&tb, 1) == 0);
    for (uint32_t i = 0; i < KH_TB_MAX; i++) assert(kh_tb_polled(&tb, 1, 1) == 0);
    for (uint32_t i = 0; i < KH_TB_MAX; i++)
        assert(kh_tb_joined(&tb, 0, 0, values, tb.expected[i]) == 0);
    assert(kh_tb_verified(&tb, 1, 0) == 0);
    assert(tb.phase == KH_TB_PHASE_READBACK);
}

int main(void) {
    test_begin();
    test_layout();
    test_carve();
    test_plan_frame();
    test_sequence();
    test_thirteen();
    test_failures();
    test_code_resolution();
    test_wave();
    test_names();
    puts("test_thread_bringup: ok");
    return 0;
}
