#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "worker.h"
#include "local_release.h"

static const uint64_t TEST_BASE = 0x10000000ULL;
static const uint64_t TEST_SDK = 0x50000000ULL;
static const uint64_t TEST_MAIN = 0x60000000ULL;

static KhWorkerContext context(void) {
    KhWorkerContext ctx;
    kh_worker_context(&ctx, TEST_BASE, TEST_SDK);
    for (uint32_t i = 0; i < KH_WORKER_COUNT; i++) ctx.clients[i] = 0x100 + i;
    ctx.root = 0x40;
    return ctx;
}

static int step_index(const KhPlan *plan, const char *name) {
    for (uint32_t i = 0; i < plan->count; i++)
        if (plan->steps[i].name && strcmp(plan->steps[i].name, name) == 0) return (int)i;
    return -1;
}

static uint64_t get64(const uint8_t *frame, uint32_t offset) {
    uint64_t value = 0;
    for (int i = 0; i < 8; i++) value |= (uint64_t)frame[offset + i] << (8 * i);
    return value;
}

static void test_context(void) {
    KhWorkerContext ctx = context();
    assert(ctx.sdk == TEST_SDK);
    assert(ctx.gates[KH_GATE_MASTER] == TEST_BASE + 0x3000);
    assert(ctx.gates[KH_GATE_HOLE_DONE] == TEST_BASE + 0x3010);
    assert(ctx.gates[KH_GATE_GROUP_RELEASED] == TEST_BASE + 0x3020);
    assert(ctx.gates[KH_GATE_GUARD_LAUNCHED] == TEST_BASE + 0x3030);
    assert(ctx.gates[KH_GATE_ARM] == TEST_BASE + 0x3040);
    assert(ctx.completed_flag == TEST_BASE + 0x2a08);
    assert(ctx.completed_decision == TEST_BASE + 0x2a0c);
    assert(ctx.hole_finished == TEST_BASE + 0x2a10);
    assert(ctx.early_hole == TEST_BASE + 0x2a14);
    assert(ctx.hole_decision == TEST_BASE + 0x2a18);
    assert(ctx.zero_byte == TEST_BASE + 0x2a1c);
    assert(ctx.spacing_decision == TEST_BASE + 0x2a20);
    assert(ctx.requests[12] == TEST_BASE + 0x10000 + 12 * 0x1000);
    assert(ctx.wait_fn == TEST_SDK + KH_CODE_EVENT_WAIT);
    assert(ctx.signal_fn == TEST_SDK + KH_CODE_EVENT_SIGNAL);
    assert(ctx.sleep_fn == TEST_SDK + KH_CODE_SLEEP);
    assert(ctx.tick_fn == TEST_SDK + KH_CODE_TIMING_TICK);
    assert(ctx.send_fn == TEST_SDK + KH_SDK_SEND_OFF);
    assert(ctx.memcpy_fn == TEST_SDK + KH_CODE_MEMCPY);
    assert(ctx.memset_fn == TEST_SDK + KH_SDK_MEMSET_OFF);
    assert(ctx.local_delay_ms == KH_LOCAL_DELAY_MS);
}

static void test_plans(void) {
    KhWorkerContext ctx = context();
    KhPlan plans[KH_WORKER_COUNT];
    assert(kh_worker_plans(&ctx, plans) == 0);
    assert(kh_worker_total_steps(plans) == 104);

    /* commit: master wait, zero delay, tick/send/tick, completed flag. */
    const KhPlan *commit = &plans[KH_ROLE_COMMIT];
    assert(commit->count == 6);
    assert(commit->steps[0].kind == KH_STEP_WAIT);
    assert(commit->steps[0].args[0] == ctx.gates[KH_GATE_MASTER]);
    assert(commit->steps[1].kind == KH_STEP_SLEEP);
    assert(commit->steps[1].args[0] == 0);
    assert(commit->steps[2].kind == KH_STEP_TICK);
    assert(strcmp(commit->steps[2].name, "start") == 0);
    assert(commit->steps[3].kind == KH_STEP_SEND);
    assert(commit->steps[3].args[0] == ctx.clients[KH_ROLE_COMMIT]);
    assert(commit->steps[3].args[1] == ctx.requests[KH_ROLE_COMMIT]);
    assert(commit->steps[3].args[2] == 4096);
    assert(commit->steps[5].kind == KH_STEP_SET_BYTE);
    assert(commit->steps[5].args[0] == ctx.completed_flag);

    /* hole: 300 us delay (ns2jb probe-reserved-gap.cjs), then holeDone. */
    const KhPlan *hole = &plans[KH_ROLE_HOLE];
    assert(hole->count == 7);
    assert(hole->steps[1].args[0] == 3200000);
    assert(hole->steps[5].kind == KH_STEP_SET_BYTE);
    assert(hole->steps[5].args[0] == ctx.hole_finished && hole->steps[5].args[1] == 1);
    assert(hole->steps[6].kind == KH_STEP_SIGNAL);
    assert(hole->steps[6].args[0] == ctx.gates[KH_GATE_HOLE_DONE]);

    /* The ten main requests keep upstream's delay table. */
    static const uint64_t delays[10] = {0, 3200000, 2600000, 2700000, 2800000,
                                       2900000, 1000000, 1200000, 1300000, 1700000};
    for (uint32_t role = 0; role < 10; role++)
        assert(plans[role].steps[1].args[0] == delays[role]);

    /* release: pin, clearReport and preRelease sends, then groupReleased. */
    const KhPlan *release = &plans[KH_ROLE_RELEASE];
    assert(release->count == 15);
    int pin = step_index(release, "pin");
    int clear = step_index(release, "clearReport");
    int memory = step_index(release, "preRelease");
    assert(pin > 0 && clear > pin && memory > clear);
    assert(release->steps[pin].args[1] == ctx.pin_buffer);
    assert(release->steps[clear].args[1] == ctx.clear_report_buffer);
    assert(release->steps[memory].args[1] == ctx.pre_release_buffer);
    assert(release->steps[pin].args[0] == ctx.root);
    assert(release->steps[release->count - 1].kind == KH_STEP_SIGNAL);
    assert(release->steps[release->count - 1].args[0] ==
           ctx.gates[KH_GATE_GROUP_RELEASED]);

    /* guard0 waits the group and sleeps 100 us; guard1 sleeps 200 us and launches. */
    const KhPlan *guard0 = &plans[KH_ROLE_GUARD0];
    assert(guard0->count == 7);
    assert(guard0->steps[1].kind == KH_STEP_WAIT);
    assert(guard0->steps[1].args[0] == ctx.gates[KH_GATE_GROUP_RELEASED]);
    assert(guard0->steps[2].args[0] == 100000);
    const KhPlan *guard1 = &plans[KH_ROLE_GUARD1];
    assert(guard1->count == 9);
    assert(guard1->steps[2].args[0] == 200000);
    int copy = step_index(guard1, "sampleReceiveOrder");
    int launch = step_index(guard1, "signal");
    assert(copy > 0 && launch > copy);
    assert(guard1->steps[copy].args[0] == ctx.early_hole);
    assert(guard1->steps[copy].args[1] == ctx.hole_finished);
    assert(guard1->steps[launch].args[0] == ctx.gates[KH_GATE_GUARD_LAUNCHED]);

    /* trigger: arm prefix, then master release, group/guard/hole ordering. */
    const KhPlan *trigger = &plans[KH_ROLE_TRIGGER];
    assert(trigger->count == 18);
    assert(trigger->steps[0].kind == KH_STEP_WAIT);
    assert(trigger->steps[0].args[0] == ctx.gates[KH_GATE_ARM]);
    int arm = 0;
    int master = step_index(trigger, "signal");
    int group = -1, guard = -1, hole_done = -1;
    for (uint32_t i = 0; i < trigger->count; i++) {
        if (trigger->steps[i].kind != KH_STEP_WAIT) continue;
        if (trigger->steps[i].args[0] == ctx.gates[KH_GATE_GROUP_RELEASED]) group = (int)i;
        if (trigger->steps[i].args[0] == ctx.gates[KH_GATE_GUARD_LAUNCHED]) guard = (int)i;
        if (trigger->steps[i].args[0] == ctx.gates[KH_GATE_HOLE_DONE]) hole_done = (int)i;
    }
    assert(arm < master && master < group && group < guard && guard < hole_done);
    assert(trigger->steps[master].args[0] == ctx.gates[KH_GATE_MASTER]);
    assert(trigger->steps[1].kind == KH_STEP_TICK);
    assert(strcmp(trigger->steps[1].name, "localArmWake") == 0);
    assert(trigger->steps[2].args[0] == (uint64_t)KH_LOCAL_DELAY_MS * 1000000ULL);

    /* The three native aborts are memcpy calls with a dynamic third argument. */
    uint32_t aborts = 0;
    for (uint32_t i = 0; i < trigger->count; i++) {
        const KhStep *s = &trigger->steps[i];
        if (s->kind != KH_STEP_CALL) continue;
        aborts++;
        assert(s->dynamic == (1u << 2));
        assert(s->args[0] == ctx.trigger_input);
        assert(s->args[1] == ctx.zero_byte);
    }
    assert(aborts == 3);

    /* Invalid roles fail closed; a full plan refuses another step. */
    KhPlan small;
    assert(kh_worker_plan(&ctx, KH_WORKER_COUNT, &small) == -1);
    assert(kh_worker_plan(NULL, 0, &small) == -1);
    assert(kh_worker_plan(&ctx, 0, NULL) == -1);
    small.count = KH_WORKER_MAX_STEPS;
    assert(kh_plan_push(&small, kh_step_tick(ctx.tick_fn, "x")) == -1);
    small.count = KH_WORKER_MAX_STEPS - 1;
    assert(kh_plan_push(&small, kh_step_tick(ctx.tick_fn, "x")) == 0);

    /* A bad local delay refuses the trigger plan but not the others. */
    KhWorkerContext bad = ctx;
    bad.local_delay_ms = 41;
    KhPlan plan;
    assert(kh_worker_plan(&bad, KH_ROLE_TRIGGER, &plan) == -1);
    assert(kh_worker_plan(&bad, KH_ROLE_COMMIT, &plan) == 0);
}

static void test_frame(void) {
    uint32_t capacity = 0;
    assert(kh_worker_capacity(1, 0, &capacity) == 0);
    assert(capacity == 0x21000);
    assert(kh_worker_capacity(1, 1, &capacity) == 0);
    assert(capacity == 0x21000); /* 0x20300 rounds to 0x21000 */
    assert(kh_worker_capacity(2, 0, &capacity) == 0);
    assert(capacity == 0x21000); /* 0x20600 rounds to 0x21000 */
    assert(kh_worker_capacity(0, 0, &capacity) == -1);

    KhFrameLayout layout;
    assert(kh_frame_layout(1, 0, &layout) == 0);
    assert(layout.slots_offset == 0x808);
    assert(layout.chain_offset == 0x1400);
    assert(layout.size == 0x2000);
    assert(kh_frame_layout(1, 1, &layout) == 0);
    assert(layout.chain_offset == KH_FRAME_FIXED_CHAIN && layout.size == 0x30000);
    assert(kh_frame_layout(0, 0, &layout) == -1);
    assert(kh_frame_layout(KH_FRAME_MAX_CALLS + 1, 0, &layout) == -1);
    assert(kh_frame_layout(KH_FRAME_FIXED_MAX_CALLS + 1, 1, &layout) == -1);
    assert(kh_frame_layout(32768, 0, &layout) == 0);
    assert(layout.size <= KH_FRAME_MAX_SIZE);

    /* The frame lives in the allocation and the slot stays before it. */
    assert(kh_frame_check(0x100000, 0x40000, 0x2000, 0, 0x2400000) == 0);
    assert(kh_frame_check(0x100000, 0x40000, 0x100000, 0, 0x2400000) == -1);
    assert(kh_frame_check(0x100001, 0x40000, 0x2000, 0, 0x2400000) == -1);
    assert(kh_frame_check(0x100000, 0x40000, 0x2001, 0, 0x2400000) == -1);
    assert(kh_frame_check(0x100000, 0x40000, 0x2000, 0, 0x140000) == 0);
    assert(kh_frame_check(0x100000, 0x40000, 0x2000, 0, 0x13f000) == -1);
    assert(kh_frame_check(0x140000, 0x40000, 0x2000, 0x100000, 0x40000) == -1);

    uint8_t frame[0x5000];
    KhFrameRange ranges[4];
    uint32_t count = 0;
    memset(frame, 0, sizeof(frame));
    assert(kh_frame_sparse(frame, sizeof(frame), ranges, 4, &count) == 0 && count == 0);
    frame[0x2000] = 1;
    frame[0x4000] = 3;
    assert(kh_frame_sparse(frame, sizeof(frame), ranges, 4, &count) == 0);
    assert(count == 2);
    assert(ranges[0].offset == 0x2000 && ranges[0].length == 0x1000);
    assert(ranges[1].offset == 0x4000 && ranges[1].length == 0x1000);
    assert(kh_frame_sparse(frame, sizeof(frame), ranges, 1, &count) == -1);
    frame[0x3000 + 7] = 2; /* adjacent pages merge */
    assert(kh_frame_sparse(frame, sizeof(frame), ranges, 4, &count) == 0);
    assert(count == 1);
    assert(ranges[0].offset == 0x2000 && ranges[0].length == 0x3000);
    assert(kh_frame_sparse(frame, 0x5001, ranges, 4, &count) == -1);
}

static void test_frame_build(void) {
    KhWorkerContext ctx = context();
    static uint8_t frame[0x40000];
    KhFrameCall calls[KH_FRAME_LOGICAL_MAX];
    KhFrameProof proof;
    uint32_t count = 0;

    /* commit: six plain calls, no dynamic arguments. */
    KhPlan plan;
    assert(kh_worker_plan(&ctx, KH_ROLE_COMMIT, &plan) == 0);
    assert(kh_plan_calls(&plan, calls, KH_FRAME_LOGICAL_MAX, &count) == 0);
    assert(count == 6);
    assert(kh_frame_build(TEST_BASE, TEST_MAIN, TEST_SDK, calls, count, 0, frame,
                          sizeof(frame), &proof) == 0);
    assert(proof.bytes == 0x3000);
    assert(proof.logical_calls == 6 && proof.native_calls == 6);
    assert(proof.chain_offset == 0x1400 && proof.slots_offset == 0x830);
    assert(proof.result_offset == 0x800 + 5 * 8);
    assert(get64(frame, 0x10) == 0);
    assert(get64(frame, 0x30) == ctx.gates[KH_GATE_MASTER]);
    assert(get64(frame, 0x58) == TEST_MAIN + KH_MAIN_G1);
    assert(get64(frame, 0x68) == TEST_BASE + 0x1400);
    for (uint32_t i = 0; i < 6; i++) {
        uint32_t blk = proof.chain_offset + i * KH_FRAME_CALL_BYTES;
        assert(proof.logical_result_indices[i] == i);
        assert(get64(frame, proof.slots_offset + i * 8) == plan.steps[i].function);
        assert(get64(frame, 0x800 + i * 8) == KH_FRAME_SENTINEL);
        assert(get64(frame, blk + 0x00) == plan.steps[i].args[0]);
        assert(get64(frame, blk + 0x10) == plan.steps[i].args[1]);
        assert(get64(frame, blk + 0x18) == plan.steps[i].args[2]);
        assert(get64(frame, blk + 0x20) == plan.steps[i].args[3]);
        assert(get64(frame, blk + 0x38) == TEST_BASE + 0x100); /* G2 store scratch */
        assert(get64(frame, blk + 0x48) == TEST_MAIN + KH_MAIN_G2);
        assert(get64(frame, blk + 0x60) ==
               TEST_BASE + proof.slots_offset + i * 8 - 0x428);
        assert(get64(frame, blk + 0x88) == TEST_MAIN + KH_MAIN_G3);
        assert(get64(frame, blk + 0xd8) == TEST_BASE + 0x800 + i * 8);
        assert(get64(frame, blk + 0xe8) == TEST_MAIN + KH_MAIN_STORE);
        assert(get64(frame, blk + 0x128) == TEST_MAIN + KH_MAIN_G1);
    }
    /* The exit block tail-calls svcExitThread and never returns. */
    {
        uint32_t eblk = proof.chain_offset + 6 * KH_FRAME_CALL_BYTES;
        assert(get64(frame, proof.slots_offset + 6 * 8) == TEST_SDK + KH_CODE_EXIT);
        assert(get64(frame, eblk + 0x88) == TEST_MAIN + KH_MAIN_G3);
        assert(get64(frame, eblk + 0x60) ==
               TEST_BASE + proof.slots_offset + 6 * 8 - 0x428);
    }

    /* trigger: three dynamic aborts each expand into a memcpy load first. */
    assert(kh_worker_plan(&ctx, KH_ROLE_TRIGGER, &plan) == 0);
    assert(kh_plan_calls(&plan, calls, KH_FRAME_LOGICAL_MAX, &count) == 0);
    assert(count == 18);
    assert(kh_frame_build(TEST_BASE, TEST_MAIN, TEST_SDK, calls, count, 0, frame,
                          sizeof(frame), &proof) == 0);
    assert(proof.logical_calls == 18 && proof.native_calls == 21);
    assert(proof.logical_result_indices[12] == 13);
    assert(proof.logical_result_indices[13] == 15);
    assert(proof.logical_result_indices[14] == 17);
    assert(proof.logical_result_indices[15] == 18);
    for (uint32_t abort = 0; abort < 3; abort++) {
        uint64_t decisions[3] = {ctx.completed_decision, ctx.hole_decision,
                                 ctx.spacing_decision};
        uint32_t load = 12 + abort * 2, target = load + 1;
        uint32_t loadblk = proof.chain_offset + load * KH_FRAME_CALL_BYTES;
        uint32_t targetblk = proof.chain_offset + target * KH_FRAME_CALL_BYTES;
        assert(get64(frame, proof.slots_offset + load * 8) == TEST_SDK + KH_CODE_MEMCPY);
        /* The load writes the decision u32 into the target's arg2 slot. */
        assert(get64(frame, loadblk + 0x00) == TEST_BASE + targetblk + 0x18);
        assert(get64(frame, loadblk + 0x10) == decisions[abort]);
        assert(get64(frame, loadblk + 0x18) == 4);
        assert(get64(frame, targetblk + 0x18) == 0);
    }

    /* Fixed frames use the reserved layout. */
    assert(kh_worker_plan(&ctx, KH_ROLE_COMMIT, &plan) == 0);
    assert(kh_plan_calls(&plan, calls, KH_FRAME_LOGICAL_MAX, &count) == 0);
    assert(kh_frame_build(TEST_BASE, TEST_MAIN, TEST_SDK, calls, count, 1, frame, 0x30000,
                          &proof) == 0);
    assert(proof.bytes == 0x30000 && proof.chain_offset == KH_FRAME_FIXED_CHAIN);

    /* A dynamic first argument patches the target block's arg0 slot, and
       the jmpbuf x25 mirror points at that slot. */
    KhFrameCall dyn0 = {ctx.memcpy_fn,
                        {ctx.trigger_input, ctx.zero_byte, ctx.hole_decision, 0},
                        1u << 0};
    assert(kh_frame_build(TEST_BASE, TEST_MAIN, TEST_SDK, &dyn0, 1, 0, frame,
                          sizeof(frame), &proof) == 0);
    assert(proof.native_calls == 2);
    assert(get64(frame, 0x30) ==
           TEST_BASE + proof.chain_offset + KH_FRAME_CALL_BYTES + 0x00);

    /* Every malformed frame is refused. */
    assert(kh_frame_build(TEST_BASE + 1, TEST_MAIN, TEST_SDK, calls, count, 0, frame,
                          sizeof(frame), &proof) == -1);
    assert(kh_frame_build(TEST_BASE, TEST_MAIN + 1, TEST_SDK, calls, count, 0, frame,
                          sizeof(frame), &proof) == -1);
    assert(kh_frame_build(TEST_BASE, TEST_MAIN, TEST_SDK + 1, calls, count, 0, frame,
                          sizeof(frame), &proof) == -1);
    assert(kh_frame_build(TEST_BASE, TEST_MAIN, TEST_SDK, calls, 0, 0, frame,
                          sizeof(frame), &proof) == -1);
    assert(kh_frame_build(TEST_BASE, TEST_MAIN, TEST_SDK, calls, count, 0, frame, 0x100,
                          &proof) == -1);
    assert(kh_frame_build(TEST_BASE, TEST_MAIN, TEST_SDK, calls, count, 0, NULL,
                          sizeof(frame), &proof) == -1);
    KhFrameCall bad = calls[0];
    bad.function = TEST_SDK - 4;
    assert(kh_frame_build(TEST_BASE, TEST_MAIN, TEST_SDK, &bad, 1, 0, frame, sizeof(frame),
                          &proof) == -1);
    bad = calls[0];
    bad.dynamic = 1u << 0;
    assert(kh_frame_build(TEST_BASE, TEST_MAIN, TEST_SDK, &bad, 1, 1, frame, sizeof(frame),
                          &proof) == -1);
    bad.args[0] = 0;
    assert(kh_frame_build(TEST_BASE, TEST_MAIN, TEST_SDK, &bad, 1, 0, frame, sizeof(frame),
                          &proof) == -1);
    bad.args[0] = 0x1002;
    assert(kh_frame_build(TEST_BASE, TEST_MAIN, TEST_SDK, &bad, 1, 0, frame, sizeof(frame),
                          &proof) == -1);
    /* A dynamic source above 4 GiB is fine: the load is a full-width memcpy. */
    bad.args[0] = 0x100000000ULL;
    assert(kh_frame_build(TEST_BASE, TEST_MAIN, TEST_SDK, &bad, 1, 0, frame, sizeof(frame),
                          &proof) == 0);
    bad.args[0] = 0x1000;
    bad.dynamic = 1u << 4;
    assert(kh_frame_build(TEST_BASE, TEST_MAIN, TEST_SDK, &bad, 1, 0, frame, sizeof(frame),
                          &proof) == -1);
    assert(kh_plan_calls(&plan, calls, count - 1, &count) == -1);
}

static void test_results(void) {
    assert(kh_worker_thread_valid(8));
    assert(kh_worker_thread_valid((1ULL << 39) - 8));
    assert(!kh_worker_thread_valid(0));
    assert(!kh_worker_thread_valid(9));
    assert(!kh_worker_thread_valid(1ULL << 39));

    uint64_t values[3] = {1, 2, 3};
    assert(kh_worker_results_complete(values, 3));
    values[1] = KH_FRAME_SENTINEL;
    assert(!kh_worker_results_complete(values, 3));
    assert(!kh_worker_results_complete(values, 0));
    values[1] = 2;
    assert(kh_worker_exit_match(values, 3, 3));
    assert(!kh_worker_exit_match(values, 3, 2));
}

static void test_commit_delay_override(void) {
    KhWorkerContext c2;
    kh_worker_context(&c2, 0x1000000ULL, 0x2000000ULL);
    assert(c2.commit_delay_ns == 0);
    c2.commit_delay_ns = 4000000ULL;
    KhPlan cp0, cp1;
    assert(kh_worker_plan(&c2, KH_ROLE_COMMIT, &cp0) == 0);
    assert(kh_worker_plan(&c2, KH_ROLE_CANARY, &cp1) == 0);
    assert(cp0.steps[1].kind == KH_STEP_SLEEP && cp0.steps[1].args[0] == 4000000ULL);
    assert(cp1.steps[1].kind == KH_STEP_SLEEP && cp1.steps[1].args[0] == 1000000ULL);
}

static void test_mini_pin_plans(void) {
    KhWorkerContext ctx;
    kh_worker_context(&ctx, 0x1000000ULL, 0x2000000ULL);
    for (uint32_t i = 0; i < KH_WORKER_COUNT; i++) {
        ctx.clients[i] = 0x800 + i;
    }
    ctx.clients[KH_ROLE_RELEASE] = 0x5555;
    for (uint32_t role = 0; role < KH_WORKER_COUNT; role++) {
        KhPlan p;
        assert(kh_worker_mini_pin_plan(&ctx, role, &p) == 0);
        assert(p.count > 0 && p.count <= KH_WORKER_MAX_STEPS);
        assert(p.steps[0].kind == KH_STEP_WAIT &&
               p.steps[0].args[0] == ctx.gates[KH_GATE_MASTER]);
        int has_send = 0, sets_completed = 0, sets_hole_finished = 0;
        for (uint32_t s = 0; s < p.count; s++) {
            const KhStep *st = &p.steps[s];
            if (st->kind == KH_STEP_SEND) has_send++;
            if (st->kind == KH_STEP_SET_BYTE && st->args[0] == ctx.completed_flag)
                sets_completed++;
            if (st->kind == KH_STEP_SET_BYTE && st->args[0] == ctx.hole_finished)
                sets_hole_finished++;
        }
        assert(!sets_hole_finished);
        if (role == KH_ROLE_COMMIT) {
            assert(p.steps[1].kind == KH_STEP_SLEEP && p.steps[1].args[0] == 0);
            assert(has_send == 1 && sets_completed == 1);
            for (uint32_t s = 0; s < p.count; s++)
                if (p.steps[s].kind == KH_STEP_SEND) {
                    assert(p.steps[s].args[0] == ctx.clients[KH_ROLE_COMMIT]);
                    assert(p.steps[s].args[1] == ctx.requests[KH_ROLE_COMMIT]);
                }
        } else if (role == KH_ROLE_CANARY) {
            assert(p.steps[1].kind == KH_STEP_SLEEP && p.steps[1].args[0] == 1000000);
            assert(has_send == 1 && sets_completed == 0);
        } else if (role == KH_ROLE_RELEASE) {
            assert(p.steps[1].kind == KH_STEP_SLEEP && p.steps[1].args[0] == 1700000);
            /* pin, clearReport, preRelease on ctx->root, then main release send */
            assert(has_send == 4 && sets_completed == 0);
            for (uint32_t s = 0; s < p.count; s++)
                if (p.steps[s].kind == KH_STEP_SEND && p.steps[s].args[1] == ctx.requests[role])
                    assert(p.steps[s].args[0] == 0x5555);
        } else {
            /* Inactive roles park on master and only write their own scratch byte. */
            assert(has_send == 0 && sets_completed == 0 && p.count == 2);
            assert(p.steps[1].kind == KH_STEP_SET_BYTE &&
                   p.steps[1].args[0] > ctx.completed_flag + 0x20);
        }
    }
}

int main(void) {
    test_context();
    test_plans();
    test_frame();
    test_frame_build();
    test_results();
    test_mini_pin_plans();
    test_commit_delay_override();
    {
        KhWorkerContext c5;
        kh_worker_context(&c5, 0x1000000ULL, 0x2000000ULL);
        c5.park_fillers = 1;
        KhPlan fp;
        assert(kh_worker_plan(&c5, KH_ROLE_FILLER0, &fp) == 0 && fp.count == 2);
        int sends = 0;
        for (uint32_t si = 0; si < fp.count; si++)
            if (fp.steps[si].kind == KH_STEP_SEND) sends++;
        assert(sends == 0);
        assert(kh_worker_plan(&c5, KH_ROLE_GUARD0, &fp) == 0);
        sends = 0;
        for (uint32_t si = 0; si < fp.count; si++)
            if (fp.steps[si].kind == KH_STEP_SEND) sends++;
        assert(sends == 1);
    }
    {
        KhWorkerContext c3;
        kh_worker_context(&c3, 0x1000000ULL, 0x2000000ULL);
        c3.skip_hole_done_wait = 1;
        c3.trigger_extra_delay_ns = 250000ULL;
        KhPlan tp;
        assert(kh_worker_plan(&c3, KH_ROLE_TRIGGER, &tp) == 0);
        int has_hole_wait = 0;
        for (uint32_t s = 0; s < tp.count; s++)
            if (tp.steps[s].kind == KH_STEP_WAIT && tp.steps[s].args[0] == c3.gates[KH_GATE_HOLE_DONE])
                has_hole_wait++;
        assert(has_hole_wait == 0);
        /* Default (skip=0) still includes holeDone wait. */
        KhWorkerContext c4;
        kh_worker_context(&c4, 0x1000000ULL, 0x2000000ULL);
        assert(kh_worker_plan(&c4, KH_ROLE_TRIGGER, &tp) == 0);
        has_hole_wait = 0;
        for (uint32_t s = 0; s < tp.count; s++)
            if (tp.steps[s].kind == KH_STEP_WAIT && tp.steps[s].args[0] == c4.gates[KH_GATE_HOLE_DONE])
                has_hole_wait++;
        assert(has_hole_wait == 1);
    }
    puts("test_worker: ok");
    return 0;
}
