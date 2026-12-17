/**
 * @file
 *
 * The debug model: attaching, breakpoints, stops, the snapshot of a stop and
 * what is refused when.
 *
 * Copyright 2026 by Corey Pennycuff
 */

#include "test_helpers.h"

#include "../../src/model/model_internal.h"

#include <cstring>
#include <thread>
#include <array>
#include <cstdio>

#include <ghoti.io/runtime-core/a/activation.h>
#include <ghoti.io/runtime-core/a/compiled.h>
#include <ghoti.io/runtime-core/a/codemeta.h>
#include <ghoti.io/runtime-core/a/registry.h>

namespace {

GRCORE_Location wide_location(const GRCORE_Context *, uint64_t, uint64_t) {
  /* Instruction identity is independent of optional source metadata. */
  return {nullptr, 0};
}

const GRCORE_EngineDescriptor wide_engine = GRCORE_ENGINE_DESCRIPTOR_INIT(
    "wide-offset-test", nullptr, wide_location, nullptr,
    {nullptr, nullptr, nullptr}, {0, 0, 0}, nullptr, nullptr, nullptr, nullptr);

struct CompiledSnapshotState {
  GRCORE_EngineId engine = 0;
  std::array<uint8_t, 4> memory{{'W', 'A', 'S', 'M'}};
};

const GRCORE_Key compiled_snapshot_key = GRCORE_KEY_INIT(
    "compiled snapshot state", GRCORE_CARDINALITY_ONE, GRCORE_PHASE_NONE,
    nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);

GRCORE_SlotKind compiled_snapshot_slot_kind(const GRCORE_AbstractFrame *,
    size_t index) {
  return index == 3 ? GRCORE_SLOT_VALUE : GRCORE_SLOT_RAW;
}

GRCORE_Location compiled_snapshot_locate(const GRCORE_Context *, uint64_t,
    uint64_t offset) {
  return {"compiled.toy", static_cast<int>(40 + offset)};
}

size_t compiled_snapshot_inspect(const GRCORE_Context *, GRCORE_SlotKind,
    uint64_t value, char * buffer, size_t size) {
  return static_cast<size_t>(std::snprintf(buffer, size, "%llu",
      static_cast<unsigned long long>(value)));
}

size_t compiled_snapshot_scope_count(const GRCORE_AbstractFrame *) {
  return 1;
}

GRCORE_Result compiled_snapshot_scope(const GRCORE_AbstractFrame *, size_t i,
    GRCORE_ScopeInfo * out) {
  if (i != 0 || out == nullptr) return GRCORE_ERR_INVALID;
  *out = {GRCORE_SCOPE_LOCAL, "Locals", 1};
  return GRCORE_OK;
}

GRCORE_Result compiled_snapshot_variable(const GRCORE_AbstractFrame * frame,
    size_t scope, size_t index, GRCORE_Variable * out) {
  uint64_t value = 0;
  if (scope != 0 || index != 0 || out == nullptr ||
      grcore_frame_slot(frame, 3, nullptr, &value) != GRCORE_OK)
    return GRCORE_ERR_INVALID;
  *out = {"x", GRCORE_SLOT_VALUE, value};
  return GRCORE_OK;
}

size_t compiled_snapshot_memory_count(const GRCORE_AbstractFrame * frame) {
  return frame != nullptr && grcore_context_slot(frame->context,
      &compiled_snapshot_key) != nullptr ? 1u : 0u;
}

GRCORE_Result compiled_snapshot_memory_info(const GRCORE_AbstractFrame * frame,
    size_t index, GRCORE_MemoryInfo * out) {
  if (index != 0 || out == nullptr || compiled_snapshot_memory_count(frame) == 0)
    return GRCORE_ERR_INVALID;
  const auto * state = static_cast<const CompiledSnapshotState *>(
      grcore_context_slot(frame->context, &compiled_snapshot_key));
  *out = {"memory", state->memory.size()};
  return GRCORE_OK;
}

GRCORE_Result compiled_snapshot_memory_read(const GRCORE_AbstractFrame * frame,
    size_t index, uint64_t offset, void * buffer, size_t size) {
  if (index != 0 || (size != 0 && buffer == nullptr) ||
      compiled_snapshot_memory_count(frame) == 0) return GRCORE_ERR_INVALID;
  const auto * state = static_cast<const CompiledSnapshotState *>(
      grcore_context_slot(frame->context, &compiled_snapshot_key));
  if (offset > state->memory.size() || size > state->memory.size() - offset)
    return GRCORE_ERR_INVALID;
  if (size != 0) std::memcpy(buffer, state->memory.data() + offset, size);
  return GRCORE_OK;
}

const GRCORE_EngineDescriptor compiled_snapshot_engine = {
  sizeof(GRCORE_EngineDescriptor), "compiled-snapshot-test",
  compiled_snapshot_slot_kind, compiled_snapshot_locate,
  compiled_snapshot_inspect,
  {compiled_snapshot_scope_count, compiled_snapshot_scope,
      compiled_snapshot_variable},
  {0, 0, 0}, nullptr, nullptr, nullptr, nullptr, nullptr,
  {compiled_snapshot_memory_count, compiled_snapshot_memory_info,
      compiled_snapshot_memory_read},
  nullptr, nullptr, nullptr, nullptr, nullptr
};

struct CompiledSnapshotCode {
  std::array<uint8_t, 64> bytes{};
  GRCORE_CodeLocation live{};
  std::array<GRCORE_CodeLocation, 4> state{};
  GRCORE_CodeSite site{};
  GRCORE_CodeMeta meta{};
  GRCORE_Code * handle = nullptr;

  CompiledSnapshotCode() {
    live = {GRCORE_LOC_FRAME_SLOT, GRCORE_SLOT_VALUE, -32,
        GRCORE_REPR_BITS};
    state[0] = {GRCORE_LOC_FRAME_SLOT, GRCORE_SLOT_RAW, -8,
        GRCORE_REPR_BITS};
    state[1] = {GRCORE_LOC_FRAME_SLOT, GRCORE_SLOT_RAW, -16,
        GRCORE_REPR_BITS};
    state[2] = {GRCORE_LOC_FRAME_SLOT, GRCORE_SLOT_RAW, -24,
        GRCORE_REPR_BITS};
    state[3] = {GRCORE_LOC_FRAME_SLOT, GRCORE_SLOT_VALUE, -32,
        GRCORE_REPR_BITS};
    site.code_offset = 16;
    site.kind = GRCORE_SITE_GC_POINT_CALL;
    site.identity = {10, 0, 0};
    site.guest_function = 10;
    site.live = &live;
    site.live_count = 1;
    site.frame_state = state.data();
    site.frame_state_count = state.size();
    meta.version = GRCORE_CODEMETA_FORMAT_VERSION;
    meta.frame_bytes = 48;
    meta.code_bytes = static_cast<uint32_t>(bytes.size());
    meta.site_count = 1;
    meta.sites = &site;
    EXPECT_EQ(grcore_code_create(nullptr, nullptr,
        [](void *) {}, &handle), GRCORE_OK);
  }
  ~CompiledSnapshotCode() { grcore_code_release(handle); }
  uintptr_t start() const { return reinterpret_cast<uintptr_t>(bytes.data()); }
  GRCORE_Result register_with(GRCORE_Context * context,
      GRCORE_EngineId engine) {
    return grcore_code_register(context, engine, handle, start(), bytes.size(),
        &meta);
  }
};

struct CompiledSnapshotRun {
  CompiledSnapshotState * state;
  CompiledSnapshotCode * code;
  std::array<uint64_t, 8> native_words{};
  GRCORE_ActivationRef activation{};
  bool initialized = false;
};

GRCORE_Step run_compiled_snapshot_frame(GRCORE_Context * context,
    void * opaque) {
  auto * run = static_cast<CompiledSnapshotRun *>(opaque);
  GRCORE_Stack * stack = grcore_context_stack(context);
  if (!run->initialized) {
    GRCORE_FrameRef guest;
    if (grcore_stack_push(stack, run->state->engine, 4, &guest) != GRCORE_OK)
      return GRCORE_STEP_FINISHED;
    uint64_t * guest_slots = grcore_stack_slots(stack, guest);
    guest_slots[0] = 10;
    guest_slots[1] = 0;
    guest_slots[2] = 0;
    guest_slots[3] = 999; // stale guest slots must not shadow the compiled map
    if (grcore_stack_set_identity(stack, guest,
        {10, 0, run->state->engine}) != GRCORE_OK) return GRCORE_STEP_FINISHED;
    GRCORE_CSegment segment = {
      reinterpret_cast<uintptr_t>(run->native_words.data()),
      reinterpret_cast<uintptr_t>(run->native_words.data() +
          run->native_words.size())};
    if (grcore_activation_enter(stack, GRCORE_ACTIVATION_JIT,
        run->state->engine, false, &segment, &run->activation) != GRCORE_OK)
      return GRCORE_STEP_FINISHED;
    run->native_words[5] = 10;
    run->native_words[4] = 0;
    run->native_words[3] = 0;
    run->native_words[2] = 1234;
    run->native_words[6] = GRCORE_COMPILED_CHAIN_END;
    run->native_words[7] = run->code->start() + 16;
    uintptr_t frame_base = reinterpret_cast<uintptr_t>(
        &run->native_words[6]);
    if (grcore_activation_set_compiled(stack, run->activation, frame_base,
        run->code->start() + 16) != GRCORE_OK) return GRCORE_STEP_FINISHED;
    run->initialized = true;
  }
  (void)grcore_context_charge_fuel(context, 1);
  GRCORE_Verdict verdict = grcore_stack_poll(context, 10, 0);
  if (verdict == GRCORE_VERDICT_PAUSE) return GRCORE_STEP_PAUSED;
  (void)grcore_activation_leave(stack, run->activation);
  (void)grcore_stack_pop(stack);
  return verdict == GRCORE_VERDICT_UNWIND ? GRCORE_STEP_UNWOUND :
      GRCORE_STEP_FINISHED;
}

struct WidePoll {
  GRCORE_EngineId engine;
  uint64_t function;
  uint64_t offset;
};

GRCORE_Step poll_wide_identity(GRCORE_Context *context, void *opaque) {
  auto *poll = static_cast<WidePoll *>(opaque);
  GRCORE_Stack *stack = grcore_context_stack(context);
  GRCORE_FrameRef frame;
  if (grcore_stack_push(stack, poll->engine, 1, &frame) != GRCORE_OK)
    return GRCORE_STEP_FINISHED;
  GRCORE_Verdict verdict = grcore_stack_poll(context, poll->function,
      poll->offset);
  if (verdict == GRCORE_VERDICT_PAUSE) return GRCORE_STEP_PAUSED;
  grcore_stack_pop(stack);
  return verdict == GRCORE_VERDICT_UNWIND ? GRCORE_STEP_UNWOUND :
      GRCORE_STEP_FINISHED;
}

GRCORE_Step poll_without_frame_at_zero(GRCORE_Context *context, void *) {
  GRCORE_Verdict verdict = grcore_stack_poll(context, 0, 0);
  if (verdict == GRCORE_VERDICT_PAUSE) return GRCORE_STEP_PAUSED;
  return verdict == GRCORE_VERDICT_UNWIND ? GRCORE_STEP_UNWOUND :
      GRCORE_STEP_FINISHED;
}

struct FunctionStepSequence {
  GRCORE_EngineId engine;
  unsigned phase = 0;
};

GRCORE_Verdict sequence_poll(GRCORE_Context *context,uint64_t function,
    uint64_t offset) {
  return grcore_stack_poll(context,function,offset);
}

GRCORE_Location shared_source_location(const GRCORE_Context *,uint64_t,
    uint64_t offset) {
  return {"shared.toy",offset==1?5:6};
}

const GRCORE_EngineDescriptor shared_source_engine_a=
    GRCORE_ENGINE_DESCRIPTOR_INIT("shared-source-step-a",nullptr,
        shared_source_location,nullptr,{nullptr,nullptr,nullptr},{0,0,0},
        nullptr,nullptr,nullptr,nullptr);
const GRCORE_EngineDescriptor shared_source_engine_b=
    GRCORE_ENGINE_DESCRIPTOR_INIT("shared-source-step-b",nullptr,
        shared_source_location,nullptr,{nullptr,nullptr,nullptr},{0,0,0},
        nullptr,nullptr,nullptr,nullptr);

struct LineEngineTransitionSequence {
  GRCORE_EngineId first_engine;
  GRCORE_EngineId second_engine;
  unsigned phase=0;
};

GRCORE_Step run_line_engine_transition_sequence(GRCORE_Context *context,
    void *opaque) {
  auto *state=static_cast<LineEngineTransitionSequence *>(opaque);
  GRCORE_Stack *stack=grcore_context_stack(context);
  GRCORE_FrameRef frame;
  if(state->phase==0){
    if(grcore_stack_push(stack,state->first_engine,1,&frame)!=GRCORE_OK)
      return GRCORE_STEP_FINISHED;
    state->phase=1;
    GRCORE_Verdict verdict=sequence_poll(context,10,1);
    if(verdict==GRCORE_VERDICT_UNWIND)return GRCORE_STEP_UNWOUND;
    if(verdict==GRCORE_VERDICT_PAUSE)return GRCORE_STEP_PAUSED;
  }
  if(state->phase==1){
    if(grcore_stack_pop(stack)!=GRCORE_OK||
        grcore_stack_push(stack,state->second_engine,1,&frame)!=GRCORE_OK)
      return GRCORE_STEP_FINISHED;
    state->phase=2;
    GRCORE_Verdict verdict=sequence_poll(context,20,1);
    if(verdict==GRCORE_VERDICT_UNWIND)return GRCORE_STEP_UNWOUND;
    if(verdict==GRCORE_VERDICT_PAUSE)return GRCORE_STEP_PAUSED;
  }
  if(state->phase==2){
    state->phase=3;
    GRCORE_Verdict verdict=sequence_poll(context,20,2);
    if(verdict==GRCORE_VERDICT_UNWIND)return GRCORE_STEP_UNWOUND;
    if(verdict==GRCORE_VERDICT_PAUSE)return GRCORE_STEP_PAUSED;
  }
  if(state->phase==3){
    (void)grcore_stack_pop(stack);
    state->phase=4;
  }
  return GRCORE_STEP_FINISHED;
}

GRCORE_Step run_function_step_sequence(GRCORE_Context *context,void *opaque) {
  auto *state=static_cast<FunctionStepSequence *>(opaque);
  GRCORE_Stack *stack=grcore_context_stack(context);
  GRCORE_FrameRef frame;
  if(state->phase==0){
    if(grcore_stack_push(stack,state->engine,1,&frame)!=GRCORE_OK)
      return GRCORE_STEP_FINISHED;
    state->phase=1;
    GRCORE_Verdict verdict=sequence_poll(context,10,1);
    if(verdict==GRCORE_VERDICT_UNWIND)return GRCORE_STEP_UNWOUND;
    if(verdict==GRCORE_VERDICT_PAUSE)return GRCORE_STEP_PAUSED;
  }
  if(state->phase==1){
    state->phase=2;
    GRCORE_Verdict verdict=sequence_poll(context,10,2);
    if(verdict==GRCORE_VERDICT_UNWIND)return GRCORE_STEP_UNWOUND;
    if(verdict==GRCORE_VERDICT_PAUSE)return GRCORE_STEP_PAUSED;
  }
  if(state->phase==2){
    state->phase=3;
    GRCORE_Verdict verdict=sequence_poll(context,10,3);
    if(verdict==GRCORE_VERDICT_UNWIND)return GRCORE_STEP_UNWOUND;
    if(verdict==GRCORE_VERDICT_PAUSE)return GRCORE_STEP_PAUSED;
  }
  if(state->phase==3){
    if(grcore_stack_push(stack,state->engine,1,&frame)!=GRCORE_OK)
      return GRCORE_STEP_FINISHED;
    state->phase=4;
    GRCORE_Verdict verdict=sequence_poll(context,20,1);
    if(verdict==GRCORE_VERDICT_UNWIND)return GRCORE_STEP_UNWOUND;
    if(verdict==GRCORE_VERDICT_PAUSE)return GRCORE_STEP_PAUSED;
  }
  if(state->phase==4){
    state->phase=5;
    GRCORE_Verdict verdict=sequence_poll(context,20,2);
    if(verdict==GRCORE_VERDICT_UNWIND)return GRCORE_STEP_UNWOUND;
    if(verdict==GRCORE_VERDICT_PAUSE)return GRCORE_STEP_PAUSED;
    grcore_stack_pop(stack);
  }
  if(state->phase==5){
    state->phase=6;
    GRCORE_Verdict verdict=sequence_poll(context,10,4);
    if(verdict==GRCORE_VERDICT_UNWIND)return GRCORE_STEP_UNWOUND;
    if(verdict==GRCORE_VERDICT_PAUSE)return GRCORE_STEP_PAUSED;
    grcore_stack_pop(stack);
    state->phase=7;
  }
  if(state->phase==6){grcore_stack_pop(stack);state->phase=7;}
  return GRCORE_STEP_FINISHED;
}

struct RecursiveStepSequence {
  GRCORE_EngineId engine;
  unsigned phase = 0;
};

GRCORE_Step run_recursive_step_sequence(GRCORE_Context *context,void *opaque) {
  auto *state=static_cast<RecursiveStepSequence *>(opaque);
  GRCORE_Stack *stack=grcore_context_stack(context);
  GRCORE_FrameRef frame;
  if(state->phase==0){
    if(grcore_stack_push(stack,state->engine,1,&frame)!=GRCORE_OK)
      return GRCORE_STEP_FINISHED;
    state->phase=1;
    if(sequence_poll(context,10,1)==GRCORE_VERDICT_PAUSE)
      return GRCORE_STEP_PAUSED;
  }
  if(state->phase==1){
    if(grcore_stack_push(stack,state->engine,1,&frame)!=GRCORE_OK)
      return GRCORE_STEP_FINISHED;
    if(sequence_poll(context,10,1)==GRCORE_VERDICT_PAUSE){
      state->phase=2;
      return GRCORE_STEP_PAUSED;
    }
    grcore_stack_pop(stack);
    if(sequence_poll(context,10,2)==GRCORE_VERDICT_PAUSE){
      state->phase=3;
      return GRCORE_STEP_PAUSED;
    }
    grcore_stack_pop(stack);
    state->phase=4;
    return GRCORE_STEP_FINISHED;
  }
  if(state->phase==3){
    grcore_stack_pop(stack);
    grcore_stack_pop(stack);
  }
  return GRCORE_STEP_FINISHED;
}

std::vector<std::string> scope_names(GRDBG_Debugger * d, size_t frame) {
  std::vector<std::string> names;
  size_t count = 0;
  EXPECT_EQ(grdbg_debugger_scope_count(d, frame, &count), GRDBG_OK);
  for (size_t i = 0; i < count; ++i) {
    GRDBG_Scope scope;
    EXPECT_EQ(grdbg_debugger_scope(d, frame, i, &scope), GRDBG_OK);
    names.push_back(scope.name);
  }
  return names;
}

}  // namespace

// ---------------------------------------------------------------------------
// Attaching
// ---------------------------------------------------------------------------

TEST(Attach, ADebuggerIsFoundByItsContextAndKnowsIt) {
  ToyWorld w(basic_program());
  EXPECT_EQ(grdbg_debugger_get(w.ctx), nullptr);
  ASSERT_EQ(w.attach(), GRDBG_OK);
  EXPECT_EQ(grdbg_debugger_get(w.ctx), w.dbg);
  EXPECT_EQ(grdbg_debugger_context(w.dbg), w.ctx);
  EXPECT_EQ(grdbg_debugger_context(nullptr), nullptr);
  EXPECT_EQ(grdbg_debugger_get(nullptr), nullptr);
}

TEST(Attach, TheKeyIsCardinalityOneInTheYieldPhase) {
  const GRCORE_Key * key = grdbg_debugger_key();
  ASSERT_NE(key, nullptr);
  EXPECT_EQ(key->cardinality, GRCORE_CARDINALITY_ONE);
  EXPECT_EQ(key->phase, GRCORE_PHASE_YIELD);
  EXPECT_NE(key->destroy, nullptr);
  EXPECT_NE(key->poll, nullptr);
}

TEST(Attach, ASecondDebuggerIsRefusedAndTheFirstStillWorks) {
  ToyWorld w(basic_program());
  ASSERT_EQ(w.attach(), GRDBG_OK);
  GRDBG_Debugger * first = w.dbg;
  GRDBG_Debugger * second = nullptr;
  EXPECT_EQ(grdbg_debugger_attach(w.ctx, nullptr, &second), GRDBG_ERR_INVALID);
  EXPECT_EQ(second, nullptr);
  EXPECT_EQ(grdbg_debugger_get(w.ctx), first);
  uint64_t id;
  int line = 2;
  EXPECT_EQ(grdbg_debugger_set_breakpoints(first, "a.toy", &line, 1, &id), GRDBG_OK);
  w.run_to_pause();
  EXPECT_EQ(stop_reason(first), GRDBG_STOP_BREAKPOINT);
}

TEST(Breakpoints, InstructionBreakpointsMatchBothIdentityWordsExactly) {
  ToyWorld unmatched(basic_program());
  ASSERT_EQ(unmatched.attach(), GRDBG_OK);
  const GRCORE_PollIdentity other_function[] = {{77, 2, unmatched.toy.engine}};
  uint64_t id = 0;
  ASSERT_EQ(grdbg_debugger_set_instruction_breakpoints(unmatched.dbg, "a.toy",
      other_function, 1, &id), GRDBG_OK);
  GRCORE_Outcome outcome;
  ASSERT_EQ(unmatched.run(&outcome), GRCORE_OK);
  EXPECT_EQ(outcome, GRCORE_OUTCOME_FINISHED);

  ToyWorld matched(basic_program());
  ASSERT_EQ(matched.attach(), GRDBG_OK);
  const GRCORE_PollIdentity target[] = {{1, 2, matched.toy.engine}};
  ASSERT_EQ(grdbg_debugger_set_instruction_breakpoints(matched.dbg, "a.toy",
      target, 1, &id), GRDBG_OK);
  matched.run_to_pause();
  GRDBG_Frame frame;
  ASSERT_EQ(grdbg_debugger_frame(matched.dbg, 0, &frame), GRDBG_OK);
  GRDBG_FrameIdentity identity=GRDBG_FRAME_IDENTITY_INIT;
  ASSERT_EQ(grdbg_debugger_frame_identity(matched.dbg,0,&identity),GRDBG_OK);
  EXPECT_EQ(identity.function, 1u);
  EXPECT_EQ(identity.offset, 2u);
  EXPECT_EQ(stop_reason(matched.dbg), GRDBG_STOP_BREAKPOINT);
  int line=2;
  uint64_t line_id=0;
  ASSERT_EQ(grdbg_debugger_set_breakpoints(matched.dbg,"a.toy",&line,1,
      &line_id),GRDBG_OK);
  EXPECT_EQ(grdbg_debugger_breakpoint_count(matched.dbg),2u);
  ASSERT_EQ(grdbg_debugger_set_breakpoints(matched.dbg,"a.toy",nullptr,0,
      nullptr),GRDBG_OK);
  EXPECT_EQ(grdbg_debugger_breakpoint_count(matched.dbg),1u);
}

TEST(Breakpoints, SameFunctionAndOffsetDoNotMatchAcrossEngines) {
  ToyWorld world(basic_program());
  ASSERT_EQ(world.attach(),GRDBG_OK);
  GRCORE_EngineId other_engine=0;
  ASSERT_EQ(grcore_engine_register(world.ctx,&wide_engine,&other_engine),
      GRCORE_OK);
  const GRCORE_PollIdentity target[]={{77,2,world.toy.engine}};
  uint64_t id=0;
  ASSERT_EQ(grdbg_debugger_set_instruction_breakpoints(world.dbg,"a.toy",
      target,1,&id),GRDBG_OK);
  WidePoll poll{other_engine,77,2};
  GRCORE_Outcome outcome=GRCORE_OUTCOME_PAUSED;
  ASSERT_EQ(grcore_run(world.ctx,poll_wide_identity,&poll,&outcome),GRCORE_OK);
  EXPECT_EQ(outcome,GRCORE_OUTCOME_FINISHED);
}

TEST(Breakpoints, InstructionZeroDoesNotMatchPollWithoutAFrame) {
  ToyWorld w(basic_program());
  ASSERT_EQ(w.attach(), GRDBG_OK);
  const GRCORE_PollIdentity zero[] = {{0, 0, w.toy.engine}};
  uint64_t id = 0;
  ASSERT_EQ(grdbg_debugger_set_instruction_breakpoints(w.dbg, "a.toy",
      zero, 1, &id), GRDBG_OK);
  GRCORE_Outcome outcome = GRCORE_OUTCOME_PAUSED;
  ASSERT_EQ(grcore_run(w.ctx, poll_without_frame_at_zero, nullptr, &outcome),
      GRCORE_OK);
  EXPECT_EQ(outcome, GRCORE_OUTCOME_FINISHED);
  GRDBG_Stop stop{};
  EXPECT_EQ(grdbg_debugger_stopped(w.dbg, &stop), GRDBG_ERR_INVALID);
}

TEST(Breakpoints, OversizedAllocationRequestsFailBeforeReadingCallerArrays) {
  ToyWorld w(basic_program());
  GRDBG_Limits limits;
  grdbg_limits_default(&limits);
  limits.max_breakpoints=SIZE_MAX;
  ASSERT_EQ(w.attach(&limits),GRDBG_OK);
  const size_t count=SIZE_MAX/sizeof(GRDBG_Breakpoint)+1u;
  const auto *identities=reinterpret_cast<const GRCORE_PollIdentity *>(1);
  auto *ids=reinterpret_cast<uint64_t *>(1);
  EXPECT_EQ(grdbg_debugger_set_instruction_breakpoints(w.dbg,"wide.toy",
      identities,count,ids),GRDBG_ERR_LIMIT);
  EXPECT_EQ(grdbg_debugger_breakpoint_count(w.dbg),0u);
  auto *lines=reinterpret_cast<const int *>(1);
  EXPECT_EQ(grdbg_debugger_set_breakpoints(w.dbg,"wide.toy",lines,count,ids),
      GRDBG_ERR_LIMIT);
  EXPECT_EQ(grdbg_debugger_breakpoint_count(w.dbg),0u);
}

TEST(Breakpoints, FullWidthOffsetAndFunctionIdentitySurviveTheFrameWalk) {
  constexpr uint64_t offset = UINT64_C(0x100000123);
  {
    ToyWorld w(basic_program());
    GRCORE_EngineId engine = 0;
    ASSERT_EQ(grcore_engine_register(w.ctx, &wide_engine, &engine), GRCORE_OK);
    ASSERT_EQ(w.attach(), GRDBG_OK);
    const GRCORE_PollIdentity target[] = {{42, offset, engine}};
    uint64_t id = 0;
    ASSERT_EQ(grdbg_debugger_set_instruction_breakpoints(w.dbg, "wide.toy",
        target, 1, &id), GRDBG_OK);
    WidePoll state{engine, 41, offset};
    GRCORE_Outcome outcome;
    ASSERT_EQ(grcore_run(w.ctx, poll_wide_identity, &state, &outcome), GRCORE_OK);
    EXPECT_EQ(outcome, GRCORE_OUTCOME_FINISHED);
  }
  {
    ToyWorld w(basic_program());
    GRCORE_EngineId engine = 0;
    ASSERT_EQ(grcore_engine_register(w.ctx, &wide_engine, &engine), GRCORE_OK);
    ASSERT_EQ(w.attach(), GRDBG_OK);
    const GRCORE_PollIdentity target[] = {{42, offset, engine}};
    uint64_t id = 0;
    ASSERT_EQ(grdbg_debugger_set_instruction_breakpoints(w.dbg, "wide.toy",
        target, 1, &id), GRDBG_OK);
    WidePoll state{engine, 42, offset};
    GRCORE_Outcome outcome;
    ASSERT_EQ(grcore_run(w.ctx, poll_wide_identity, &state, &outcome), GRCORE_OK);
    ASSERT_EQ(outcome, GRCORE_OUTCOME_PAUSED);
    GRDBG_Frame frame{};
    ASSERT_EQ(grdbg_debugger_frame(w.dbg, 0, &frame), GRDBG_OK);
    EXPECT_EQ(frame.line, 0);
    GRDBG_FrameIdentity identity=GRDBG_FRAME_IDENTITY_INIT;
    ASSERT_EQ(grdbg_debugger_frame_identity(w.dbg,0,&identity),GRDBG_OK);
    EXPECT_EQ(identity.function,42u);
    EXPECT_EQ(identity.offset,offset);
  }
}

TEST(Frames, InstructionIdentityUsesAForwardCompatibleOutputSize) {
  ToyWorld w(basic_program());
  GRCORE_EngineId engine=0;
  ASSERT_EQ(grcore_engine_register(w.ctx,&wide_engine,&engine),GRCORE_OK);
  ASSERT_EQ(w.attach(),GRDBG_OK);
  const GRCORE_PollIdentity target[]={{42,UINT64_C(0x100000123),engine}};
  uint64_t id=0;
  ASSERT_EQ(grdbg_debugger_set_instruction_breakpoints(w.dbg,"unused",target,
      1,&id),GRDBG_OK);
  WidePoll state{engine,42,UINT64_C(0x100000123)};
  GRCORE_Outcome outcome;
  ASSERT_EQ(grcore_run(w.ctx,poll_wide_identity,&state,&outcome),GRCORE_OK);
  ASSERT_EQ(outcome,GRCORE_OUTCOME_PAUSED);
  GRDBG_FrameIdentity invalid{};
  invalid.function=77;
  EXPECT_EQ(grdbg_debugger_frame_identity(w.dbg,0,&invalid),GRDBG_ERR_INVALID);
  EXPECT_EQ(invalid.function,77u);
  struct ExtendedIdentity {
    GRDBG_FrameIdentity identity;
    uint64_t tail;
  } extended{GRDBG_FRAME_IDENTITY_INIT,UINT64_C(0xfeedface)};
  extended.identity.size=sizeof(extended);
  ASSERT_EQ(grdbg_debugger_frame_identity(w.dbg,0,&extended.identity),GRDBG_OK);
  EXPECT_EQ(extended.identity.size,sizeof(extended));
  EXPECT_EQ(extended.identity.function,42u);
  EXPECT_EQ(extended.identity.offset,UINT64_C(0x100000123));
  EXPECT_EQ(extended.tail,UINT64_C(0xfeedface));
}

TEST(Stepping, LineZeroEnginesStepAtTheNextIdentity) {
  auto make_world=[](ToyWorld &w,GRCORE_EngineId *engine,
      FunctionStepSequence *state) {
    EXPECT_EQ(grcore_engine_register(w.ctx,&wide_engine,engine),GRCORE_OK);
    state->engine=*engine;
    EXPECT_EQ(w.attach(),GRDBG_OK);
    const GRCORE_PollIdentity bp[]={{10,1,*engine}};
    uint64_t id=0;
    EXPECT_EQ(grdbg_debugger_set_instruction_breakpoints(w.dbg,"wide.toy",
        bp,1,&id),GRDBG_OK);
  };
  {
    ToyWorld w(basic_program());
    GRCORE_EngineId engine=0;FunctionStepSequence state{};
    make_world(w,&engine,&state);
    GRCORE_Outcome outcome;
    ASSERT_EQ(grcore_run(w.ctx,run_function_step_sequence,&state,&outcome),GRCORE_OK);
    ASSERT_EQ(outcome,GRCORE_OUTCOME_PAUSED);
    ASSERT_EQ(grdbg_debugger_step(w.dbg,GRDBG_STEP_IN),GRDBG_OK);
    ASSERT_EQ(grcore_resume(w.ctx,&outcome),GRCORE_OK);
    ASSERT_EQ(outcome,GRCORE_OUTCOME_PAUSED);
    GRDBG_Frame frame{};
    ASSERT_EQ(grdbg_debugger_frame(w.dbg,0,&frame),GRDBG_OK);
    GRDBG_FrameIdentity identity=GRDBG_FRAME_IDENTITY_INIT;
    ASSERT_EQ(grdbg_debugger_frame_identity(w.dbg,0,&identity),GRDBG_OK);
    EXPECT_EQ(identity.function,10u);
    EXPECT_EQ(identity.offset,2u);
  }
  {
    ToyWorld w(basic_program());
    GRCORE_EngineId engine=0;FunctionStepSequence state{};
    make_world(w,&engine,&state);
    GRCORE_Outcome outcome;
    ASSERT_EQ(grcore_run(w.ctx,run_function_step_sequence,&state,&outcome),GRCORE_OK);
    ASSERT_EQ(outcome,GRCORE_OUTCOME_PAUSED);
    ASSERT_EQ(grdbg_debugger_step(w.dbg,GRDBG_STEP_OVER),GRDBG_OK);
    ASSERT_EQ(grcore_resume(w.ctx,&outcome),GRCORE_OK);
    ASSERT_EQ(outcome,GRCORE_OUTCOME_PAUSED);
    GRDBG_Frame frame{};
    ASSERT_EQ(grdbg_debugger_frame(w.dbg,0,&frame),GRDBG_OK);
    GRDBG_FrameIdentity identity=GRDBG_FRAME_IDENTITY_INIT;
    ASSERT_EQ(grdbg_debugger_frame_identity(w.dbg,0,&identity),GRDBG_OK);
    EXPECT_EQ(identity.function,10u);
    EXPECT_EQ(identity.offset,2u);
  }
  {
    ToyWorld w(basic_program());
    GRCORE_EngineId engine=0;FunctionStepSequence state{};
    make_world(w,&engine,&state);
    GRCORE_Outcome outcome;
    ASSERT_EQ(grcore_run(w.ctx,run_function_step_sequence,&state,&outcome),GRCORE_OK);
    ASSERT_EQ(outcome,GRCORE_OUTCOME_PAUSED);
    ASSERT_EQ(grdbg_debugger_set_instruction_breakpoints(w.dbg,"wide.toy",
        nullptr,0,nullptr),GRDBG_OK);
    const GRCORE_PollIdentity callee[]={{20,1,engine}};
    uint64_t callee_id=0;
    ASSERT_EQ(grdbg_debugger_set_instruction_breakpoints(w.dbg,"wide.toy",
        callee,1,&callee_id),GRDBG_OK);
    ASSERT_EQ(grcore_resume(w.ctx,&outcome),GRCORE_OK);
    ASSERT_EQ(outcome,GRCORE_OUTCOME_PAUSED);
    GRDBG_FrameIdentity before_out=GRDBG_FRAME_IDENTITY_INIT;
    ASSERT_EQ(grdbg_debugger_frame_identity(w.dbg,0,&before_out),GRDBG_OK);
    EXPECT_EQ(before_out.function,20u);
    ASSERT_EQ(grdbg_debugger_step(w.dbg,GRDBG_STEP_OUT),GRDBG_OK);
    ASSERT_EQ(grcore_resume(w.ctx,&outcome),GRCORE_OK);
    ASSERT_EQ(outcome,GRCORE_OUTCOME_PAUSED);
    GRDBG_Frame frame{};
    ASSERT_EQ(grdbg_debugger_frame(w.dbg,0,&frame),GRDBG_OK);
    GRDBG_FrameIdentity identity=GRDBG_FRAME_IDENTITY_INIT;
    ASSERT_EQ(grdbg_debugger_frame_identity(w.dbg,0,&identity),GRDBG_OK);
    EXPECT_EQ(identity.function,10u);
  }
}

/* A caller that polls, calls a callee that polls once and returns, then polls
 * again. Resuming from the callee's poll pops its frame before the caller's. */
GRCORE_Step run_return_step_sequence(GRCORE_Context *context,void *opaque) {
  auto *state=static_cast<FunctionStepSequence *>(opaque);
  GRCORE_Stack *stack=grcore_context_stack(context);
  GRCORE_FrameRef frame;
  if(state->phase==0){
    if(grcore_stack_push(stack,state->engine,1,&frame)!=GRCORE_OK)
      return GRCORE_STEP_FINISHED;
    state->phase=1;
    GRCORE_Verdict verdict=sequence_poll(context,10,1);
    if(verdict==GRCORE_VERDICT_UNWIND)return GRCORE_STEP_UNWOUND;
    if(verdict==GRCORE_VERDICT_PAUSE)return GRCORE_STEP_PAUSED;
  }
  if(state->phase==1){
    if(grcore_stack_push(stack,state->engine,1,&frame)!=GRCORE_OK)
      return GRCORE_STEP_FINISHED;
    state->phase=2;
    GRCORE_Verdict verdict=sequence_poll(context,20,2);
    if(verdict==GRCORE_VERDICT_UNWIND)return GRCORE_STEP_UNWOUND;
    if(verdict==GRCORE_VERDICT_PAUSE)return GRCORE_STEP_PAUSED;
  }
  if(state->phase==2){
    grcore_stack_pop(stack); // the callee returns
    state->phase=3;
    GRCORE_Verdict verdict=sequence_poll(context,10,4);
    if(verdict==GRCORE_VERDICT_UNWIND)return GRCORE_STEP_UNWOUND;
    if(verdict==GRCORE_VERDICT_PAUSE)return GRCORE_STEP_PAUSED;
  }
  if(state->phase==3){grcore_stack_pop(stack);state->phase=4;}
  return GRCORE_STEP_FINISHED;
}

/* A step in from a callee's last poll: the next poll is in the caller, one
 * level out. design.md: In stops when (location, depth) differs. A line-zero
 * engine used to let the program run on to the next breakpoint or the end. */
TEST(Stepping, LineZeroStepInFromACalleesLastPollStopsInTheCaller) {
  ToyWorld w(basic_program());
  GRCORE_EngineId engine=0;FunctionStepSequence state{};
  ASSERT_EQ(grcore_engine_register(w.ctx,&wide_engine,&engine),GRCORE_OK);
  state.engine=engine;
  ASSERT_EQ(w.attach(),GRDBG_OK);
  const GRCORE_PollIdentity last_of_callee[]={{20,2,engine}};
  uint64_t id=0;
  ASSERT_EQ(grdbg_debugger_set_instruction_breakpoints(w.dbg,"wide.toy",
      last_of_callee,1,&id),GRDBG_OK);
  GRCORE_Outcome outcome;
  ASSERT_EQ(grcore_run(w.ctx,run_return_step_sequence,&state,&outcome),GRCORE_OK);
  ASSERT_EQ(outcome,GRCORE_OUTCOME_PAUSED);
  GRDBG_FrameIdentity here=GRDBG_FRAME_IDENTITY_INIT;
  ASSERT_EQ(grdbg_debugger_frame_identity(w.dbg,0,&here),GRDBG_OK);
  ASSERT_EQ(here.function,20u) << "the control: stopped in the callee's last poll";
  ASSERT_EQ(here.offset,2u);
  ASSERT_EQ(grdbg_debugger_step(w.dbg,GRDBG_STEP_IN),GRDBG_OK);
  ASSERT_EQ(grcore_resume(w.ctx,&outcome),GRCORE_OK);
  ASSERT_EQ(outcome,GRCORE_OUTCOME_PAUSED) << "it ran on to the end";
  GRDBG_FrameIdentity there=GRDBG_FRAME_IDENTITY_INIT;
  ASSERT_EQ(grdbg_debugger_frame_identity(w.dbg,0,&there),GRDBG_OK);
  EXPECT_EQ(there.function,10u);
  EXPECT_EQ(there.offset,4u);
}

TEST(Stepping, LineMappedStepOverIgnoresEngineAtSameSourceLocation) {
  ToyWorld w(basic_program());
  GRCORE_EngineId first_engine=0,second_engine=0;
  ASSERT_EQ(grcore_engine_register(w.ctx,&shared_source_engine_a,&first_engine),
      GRCORE_OK);
  ASSERT_EQ(grcore_engine_register(w.ctx,&shared_source_engine_b,&second_engine),
      GRCORE_OK);
  ASSERT_NE(first_engine,second_engine);
  ASSERT_EQ(w.attach(),GRDBG_OK);
  const int line=5;
  uint64_t breakpoint=0;
  ASSERT_EQ(grdbg_debugger_set_breakpoints(w.dbg,"shared.toy",&line,1,
      &breakpoint),GRDBG_OK);
  LineEngineTransitionSequence state{first_engine,second_engine};
  GRCORE_Outcome outcome;
  ASSERT_EQ(grcore_run(w.ctx,run_line_engine_transition_sequence,&state,
      &outcome),GRCORE_OK);
  ASSERT_EQ(outcome,GRCORE_OUTCOME_PAUSED);

  ASSERT_EQ(grdbg_debugger_set_breakpoints(w.dbg,"shared.toy",nullptr,0,
      nullptr),GRDBG_OK);
  ASSERT_EQ(grdbg_debugger_step(w.dbg,GRDBG_STEP_OVER),GRDBG_OK);
  ASSERT_EQ(grcore_resume(w.ctx,&outcome),GRCORE_OK);
  ASSERT_EQ(outcome,GRCORE_OUTCOME_PAUSED);
  GRDBG_Frame frame{};
  ASSERT_EQ(grdbg_debugger_frame(w.dbg,0,&frame),GRDBG_OK);
  EXPECT_STREQ(frame.file,"shared.toy");
  EXPECT_EQ(frame.line,6);
  GRDBG_FrameIdentity identity=GRDBG_FRAME_IDENTITY_INIT;
  ASSERT_EQ(grdbg_debugger_frame_identity(w.dbg,0,&identity),GRDBG_OK);
  EXPECT_EQ(identity.engine,second_engine);
  EXPECT_EQ(identity.function,20u);
  EXPECT_EQ(identity.offset,2u);
}

TEST(Stepping, StepOverRecursiveCallStopsAtTheCallersNextInstruction) {
  ToyWorld w(basic_program());
  GRCORE_EngineId engine=0;
  ASSERT_EQ(grcore_engine_register(w.ctx,&wide_engine,&engine),GRCORE_OK);
  ASSERT_EQ(w.attach(),GRDBG_OK);
  const GRCORE_PollIdentity bp[]={{10,1,engine}};
  uint64_t id=0;
  ASSERT_EQ(grdbg_debugger_set_instruction_breakpoints(w.dbg,"wide.toy",
      bp,1,&id),GRDBG_OK);
  RecursiveStepSequence state{engine};
  GRCORE_Outcome outcome;
  ASSERT_EQ(grcore_run(w.ctx,run_recursive_step_sequence,&state,&outcome),
      GRCORE_OK);
  ASSERT_EQ(outcome,GRCORE_OUTCOME_PAUSED);
  ASSERT_EQ(grdbg_debugger_set_instruction_breakpoints(w.dbg,"wide.toy",
      nullptr,0,nullptr),GRDBG_OK);
  ASSERT_EQ(grdbg_debugger_step(w.dbg,GRDBG_STEP_OVER),GRDBG_OK);
  ASSERT_EQ(grcore_resume(w.ctx,&outcome),GRCORE_OK);
  ASSERT_EQ(outcome,GRCORE_OUTCOME_PAUSED);
  GRDBG_Frame frame{};
  ASSERT_EQ(grdbg_debugger_frame(w.dbg,0,&frame),GRDBG_OK);
  GRDBG_FrameIdentity identity=GRDBG_FRAME_IDENTITY_INIT;
  ASSERT_EQ(grdbg_debugger_frame_identity(w.dbg,0,&identity),GRDBG_OK);
  EXPECT_EQ(identity.function,10u);
  EXPECT_EQ(identity.offset,2u);
}

TEST(Stepping, InstructionGranularityNextStepsOverRecursiveCalls) {
  ToyWorld w(basic_program());
  GRCORE_EngineId engine=0;
  ASSERT_EQ(grcore_engine_register(w.ctx,&wide_engine,&engine),GRCORE_OK);
  ASSERT_EQ(w.attach(),GRDBG_OK);
  const GRCORE_PollIdentity bp[]={{10,1,engine}};
  uint64_t id=0;
  ASSERT_EQ(grdbg_debugger_set_instruction_breakpoints(w.dbg,"wide.toy",
      bp,1,&id),GRDBG_OK);
  RecursiveStepSequence state{engine};
  GRCORE_Outcome outcome;
  ASSERT_EQ(grcore_run(w.ctx,run_recursive_step_sequence,&state,&outcome),
      GRCORE_OK);
  ASSERT_EQ(outcome,GRCORE_OUTCOME_PAUSED);
  ASSERT_EQ(grdbg_debugger_set_instruction_breakpoints(w.dbg,"wide.toy",
      nullptr,0,nullptr),GRDBG_OK);
  ASSERT_EQ(grdbg_debugger_step(w.dbg,GRDBG_STEP_OVER_INSTRUCTION),GRDBG_OK);
  ASSERT_EQ(grcore_resume(w.ctx,&outcome),GRCORE_OK);
  ASSERT_EQ(outcome,GRCORE_OUTCOME_PAUSED);
  GRDBG_FrameIdentity identity=GRDBG_FRAME_IDENTITY_INIT;
  ASSERT_EQ(grdbg_debugger_frame_identity(w.dbg,0,&identity),GRDBG_OK);
  EXPECT_EQ(identity.function,10u);
  EXPECT_EQ(identity.offset,2u);
}

TEST(Attach, TheQueriesOfANonOwnerAnswerNullFalseOrZero) {
  ToyWorld w(basic_program());
  ASSERT_EQ(w.attach(), GRDBG_OK);
  int line = 2;
  uint64_t id;
  ASSERT_EQ(grdbg_debugger_set_breakpoints(w.dbg, "a.toy", &line, 1, &id), GRDBG_OK);
  GRDBG_Debugger * found = reinterpret_cast<GRDBG_Debugger *>(0x1);
  bool armed = true;
  size_t count = 9;
  uint64_t generation = 9;
  std::thread([&] {
    found = grdbg_debugger_get(w.ctx);
    armed = grdbg_debugger_armed(w.dbg);
    count = grdbg_debugger_breakpoint_count(w.dbg);
    generation = grdbg_debugger_generation(w.dbg);
  }).join();
  EXPECT_EQ(found, nullptr);
  EXPECT_FALSE(armed);
  EXPECT_EQ(count, 0u);
  EXPECT_EQ(generation, 0u);
  // And the owner still sees it all.
  EXPECT_EQ(grdbg_debugger_get(w.ctx), w.dbg);
  EXPECT_TRUE(grdbg_debugger_armed(w.dbg));
}

TEST(Attach, ArgumentsAreCheckedAndNothingIsWrittenOnFailure) {
  ToyWorld w(basic_program());
  GRDBG_Debugger * d = reinterpret_cast<GRDBG_Debugger *>(0x1);
  EXPECT_EQ(grdbg_debugger_attach(nullptr, nullptr, &d), GRDBG_ERR_INVALID);
  EXPECT_EQ(d, reinterpret_cast<GRDBG_Debugger *>(0x1));
  EXPECT_EQ(grdbg_debugger_attach(w.ctx, nullptr, nullptr), GRDBG_ERR_INVALID);
}

TEST(Attach, ANonOwnerCannotAttach) {
  ToyWorld w(basic_program());
  GRDBG_Result r = GRDBG_OK;
  std::thread([&] {
    GRDBG_Debugger * d = nullptr;
    r = grdbg_debugger_attach(w.ctx, nullptr, &d);
  }).join();
  EXPECT_EQ(r, GRDBG_ERR_INVALID);
  EXPECT_EQ(grdbg_debugger_get(w.ctx), nullptr);
}

TEST(Attach, ARunningContextCannotBeAttached) {
  ToyWorld w(basic_program());
  toy::Program p;
  p.fn("main", "a.toy").nop(1);
  GRDBG_Result r = GRDBG_OK;
  GRDBG_Debugger * d = nullptr;
  struct State { GRDBG_Result * r; GRDBG_Debugger ** d; } state{&r, &d};
  GRCORE_Outcome outcome;
  auto fn = [](GRCORE_Context * c, void * s) {
    auto * st = static_cast<State *>(s);
    *st->r = grdbg_debugger_attach(c, nullptr, st->d);
    return GRCORE_STEP_FINISHED;
  };
  ASSERT_EQ(grcore_run(w.ctx, fn, &state, &outcome), GRCORE_OK);
  EXPECT_EQ(r, GRDBG_ERR_INVALID);
}

TEST(Attach, TheDebuggerDiesWithItsContextAndFreesEverythingItAllocated) {
  ToyWorld w(basic_program());
  ASSERT_EQ(w.attach(), GRDBG_OK);
  int lines[] = {2, 3, 4};
  uint64_t ids[3];
  ASSERT_EQ(grdbg_debugger_set_breakpoints(w.dbg, "a.toy", lines, 3, ids), GRDBG_OK);
  w.run_to_pause();
  size_t total, available;
  ASSERT_EQ(grdbg_debugger_frames(w.dbg, &total, &available), GRDBG_OK);
  EXPECT_GT(w.debug_allocator.live, 0);
  // The world's destructor requires zero live blocks once the context is gone.
}

// ---------------------------------------------------------------------------
// Breakpoints
// ---------------------------------------------------------------------------

TEST(Breakpoints, SettingReturnsIdsFromOneThatAreNeverReused) {
  ToyWorld w(basic_program());
  ASSERT_EQ(w.attach(), GRDBG_OK);
  int first[] = {2, 3};
  uint64_t ids[2];
  ASSERT_EQ(grdbg_debugger_set_breakpoints(w.dbg, "a.toy", first, 2, ids), GRDBG_OK);
  EXPECT_EQ(ids[0], 1u);
  EXPECT_EQ(ids[1], 2u);
  // A replacement assigns fresh ids; the old ones are gone for good.
  int second[] = {4};
  uint64_t again[1];
  ASSERT_EQ(grdbg_debugger_set_breakpoints(w.dbg, "a.toy", second, 1, again), GRDBG_OK);
  EXPECT_EQ(again[0], 3u);
  EXPECT_EQ(grdbg_debugger_breakpoint_count(w.dbg), 1u);
  // Clearing and setting again keeps counting.
  ASSERT_EQ(grdbg_debugger_set_breakpoints(w.dbg, "a.toy", nullptr, 0, nullptr), GRDBG_OK);
  EXPECT_EQ(grdbg_debugger_breakpoint_count(w.dbg), 0u);
  ASSERT_EQ(grdbg_debugger_set_breakpoints(w.dbg, "a.toy", second, 1, again), GRDBG_OK);
  EXPECT_EQ(again[0], 4u);
}

TEST(Breakpoints, ASetReplacesOnlyItsOwnSource) {
  ToyWorld w(basic_program());
  ASSERT_EQ(w.attach(), GRDBG_OK);
  int a[] = {1, 2}, b[] = {5};
  uint64_t ids[2];
  ASSERT_EQ(grdbg_debugger_set_breakpoints(w.dbg, "a.toy", a, 2, ids), GRDBG_OK);
  ASSERT_EQ(grdbg_debugger_set_breakpoints(w.dbg, "b.toy", b, 1, ids), GRDBG_OK);
  EXPECT_EQ(grdbg_debugger_breakpoint_count(w.dbg), 3u);
  ASSERT_EQ(grdbg_debugger_set_breakpoints(w.dbg, "a.toy", nullptr, 0, nullptr), GRDBG_OK);
  EXPECT_EQ(grdbg_debugger_breakpoint_count(w.dbg), 1u);
}

TEST(Breakpoints, DuplicateLinesInOneCallEachGetAnIdAndAreAllReportedWhenHit) {
  ToyWorld w(basic_program());
  ASSERT_EQ(w.attach(), GRDBG_OK);
  int lines[] = {2, 2};
  uint64_t ids[2];
  ASSERT_EQ(grdbg_debugger_set_breakpoints(w.dbg, "a.toy", lines, 2, ids), GRDBG_OK);
  EXPECT_NE(ids[0], ids[1]);
  w.run_to_pause();
  GRDBG_Stop stop;
  ASSERT_EQ(grdbg_debugger_stopped(w.dbg, &stop), GRDBG_OK);
  EXPECT_EQ(stop.reason, GRDBG_STOP_BREAKPOINT);
  ASSERT_EQ(stop.hit_count, 2u);
  EXPECT_EQ(stop.hit_ids[0], ids[0]);
  EXPECT_EQ(stop.hit_ids[1], ids[1]);
}

TEST(Breakpoints, MoreThanTheLimitIsRefusedAndNothingChanges) {
  ToyWorld w(basic_program());
  GRDBG_Limits limits;
  grdbg_limits_default(&limits);
  limits.max_breakpoints = 3;
  ASSERT_EQ(w.attach(&limits), GRDBG_OK);
  int two[] = {1, 2}, four[] = {1, 2, 3, 4}, one[] = {7};
  uint64_t ids[4];
  ASSERT_EQ(grdbg_debugger_set_breakpoints(w.dbg, "a.toy", two, 2, ids), GRDBG_OK);
  uint64_t untouched[4] = {99, 99, 99, 99};
  EXPECT_EQ(grdbg_debugger_set_breakpoints(w.dbg, "a.toy", four, 4, untouched), GRDBG_ERR_LIMIT);
  EXPECT_EQ(untouched[0], 99u);  // out parameters are written only on success
  EXPECT_EQ(grdbg_debugger_breakpoint_count(w.dbg), 2u);
  // Together with another source's, the sum is what is capped.
  ASSERT_EQ(grdbg_debugger_set_breakpoints(w.dbg, "b.toy", one, 1, ids), GRDBG_OK);
  EXPECT_EQ(grdbg_debugger_set_breakpoints(w.dbg, "b.toy", two, 2, ids), GRDBG_ERR_LIMIT);
  EXPECT_EQ(grdbg_debugger_breakpoint_count(w.dbg), 3u);
  // The id counter did not move for the refused calls.
  ASSERT_EQ(grdbg_debugger_set_breakpoints(w.dbg, "b.toy", one, 1, ids), GRDBG_OK);
  EXPECT_EQ(ids[0], 4u);
}

TEST(Breakpoints, ArgumentsAreChecked) {
  ToyWorld w(basic_program());
  ASSERT_EQ(w.attach(), GRDBG_OK);
  int good[] = {1}, zero[] = {0}, negative[] = {-4};
  uint64_t id;
  EXPECT_EQ(grdbg_debugger_set_breakpoints(nullptr, "a.toy", good, 1, &id), GRDBG_ERR_INVALID);
  EXPECT_EQ(grdbg_debugger_set_breakpoints(w.dbg, nullptr, good, 1, &id), GRDBG_ERR_INVALID);
  EXPECT_EQ(grdbg_debugger_set_breakpoints(w.dbg, "a.toy", nullptr, 1, &id), GRDBG_ERR_INVALID);
  EXPECT_EQ(grdbg_debugger_set_breakpoints(w.dbg, "a.toy", good, 1, nullptr), GRDBG_ERR_INVALID);
  EXPECT_EQ(grdbg_debugger_set_breakpoints(w.dbg, "a.toy", zero, 1, &id), GRDBG_ERR_INVALID);
  EXPECT_EQ(grdbg_debugger_set_breakpoints(w.dbg, "a.toy", negative, 1, &id), GRDBG_ERR_INVALID);
  EXPECT_EQ(grdbg_debugger_breakpoint_count(w.dbg), 0u);
  EXPECT_EQ(grdbg_debugger_breakpoint_count(nullptr), 0u);
}

TEST(Breakpoints, ANonOwnerIsRefusedAndNothingChanges) {
  ToyWorld w(basic_program());
  ASSERT_EQ(w.attach(), GRDBG_OK);
  int line = 2;
  GRDBG_Result r = GRDBG_OK;
  uint64_t id = 0;
  std::thread([&] {
    r = grdbg_debugger_set_breakpoints(w.dbg, "a.toy", &line, 1, &id);
  }).join();
  EXPECT_EQ(r, GRDBG_ERR_INVALID);
  EXPECT_EQ(grdbg_debugger_breakpoint_count(w.dbg), 0u);
  EXPECT_FALSE(grdbg_debugger_armed(w.dbg));
}

TEST(Breakpoints, TheIdsAStopMatchedSurviveBreakpointsSetAfterItThatGrowTheTable) {
  ToyWorld w(basic_program());
  ASSERT_EQ(w.attach(), GRDBG_OK);
  int line = 3;
  uint64_t id;
  ASSERT_EQ(grdbg_debugger_set_breakpoints(w.dbg, "a.toy", &line, 1, &id), GRDBG_OK);
  w.run_to_pause();
  // More breakpoints than the table was sized for, in another source, so that
  // the first one stays set and the table it matched into is replaced.
  std::vector<int> lines(64);
  for (size_t i = 0; i < lines.size(); ++i) {
    lines[i] = static_cast<int>(i) + 1;
  }
  std::vector<uint64_t> ids(lines.size());
  ASSERT_EQ(grdbg_debugger_set_breakpoints(w.dbg, "b.toy", lines.data(), lines.size(), ids.data()), GRDBG_OK);
  GRDBG_Stop stop;
  ASSERT_EQ(grdbg_debugger_stopped(w.dbg, &stop), GRDBG_OK);
  ASSERT_EQ(stop.hit_count, 1u);
  EXPECT_EQ(stop.hit_ids[0], id);
}

TEST(Breakpoints, ABreakpointStopsBeforeItsLineRunsAndTheStackShowsIt) {
  ToyWorld w(basic_program());
  ASSERT_EQ(w.attach(), GRDBG_OK);
  int line = 3;
  uint64_t id;
  ASSERT_EQ(grdbg_debugger_set_breakpoints(w.dbg, "a.toy", &line, 1, &id), GRDBG_OK);
  w.run_to_pause();
  Here h = here(w.dbg);
  EXPECT_EQ(h.file, "a.toy");
  EXPECT_EQ(h.line, 3);
  EXPECT_EQ(h.total, 1u);
  EXPECT_EQ(w.toy.output, "r=2\n");  // the call has run; PRINT x has not
  GRDBG_Stop stop;
  ASSERT_EQ(grdbg_debugger_stopped(w.dbg, &stop), GRDBG_OK);
  EXPECT_EQ(stop.reason, GRDBG_STOP_BREAKPOINT);
  ASSERT_EQ(stop.hit_count, 1u);
  EXPECT_EQ(stop.hit_ids[0], id);
  EXPECT_EQ(stop.other_key, nullptr);
  // The pause names the debugger's key.
  ASSERT_EQ(grcore_context_pause_key_count(w.ctx), 1u);
  EXPECT_EQ(grcore_context_pause_key(w.ctx, 0), grdbg_debugger_key());
}

// A callback that waits for a guest call it asked for leaves a continuation record on the guest stack
// (runtime-core, a/continuation.h): no call of the program, so no line of the stack trace.
TEST(Frames, AContinuationRecordIsNoFrameOfTheTrace) {
  ToyWorld w(basic_program());
  ASSERT_EQ(w.attach(), GRDBG_OK);
  int line = 3;
  uint64_t id;
  ASSERT_EQ(grdbg_debugger_set_breakpoints(w.dbg, "a.toy", &line, 1, &id), GRDBG_OK);
  w.run_to_pause();
  GRCORE_Stack * stack = grcore_context_stack(w.ctx);
  GRCORE_FrameRef record;
  ASSERT_EQ(grcore_continuation_push(stack, w.toy.engine, 1, 0, 0, nullptr, 0, &record), GRCORE_OK);
  size_t total = 0;
  size_t available = 0;
  ASSERT_EQ(grdbg_debugger_frames(w.dbg, &total, &available), GRDBG_OK);
  EXPECT_EQ(total, 1u);
  EXPECT_EQ(available, 1u);
  GRDBG_Frame frame{};
  ASSERT_EQ(grdbg_debugger_frame(w.dbg, 0, &frame), GRDBG_OK);
  EXPECT_EQ(frame.line, 3);
  EXPECT_EQ(frame.depth, 0u);
  ASSERT_EQ(grcore_stack_pop(stack), GRCORE_OK);
}

TEST(Breakpoints, ASourceIsComparedByteForByte) {
  ToyWorld w(basic_program());
  ASSERT_EQ(w.attach(), GRDBG_OK);
  int line = 2;
  uint64_t id;
  for (const char * source : {"A.toy", "a.toy ", "./a.toy", "a.to", "a.toyy"}) {
    ASSERT_EQ(grdbg_debugger_set_breakpoints(w.dbg, source, &line, 1, &id), GRDBG_OK);
  }
  GRCORE_Outcome outcome;
  ASSERT_EQ(w.run(&outcome), GRCORE_OK);
  EXPECT_EQ(outcome, GRCORE_OUTCOME_FINISHED);  // none matched
}

TEST(Breakpoints, ALineThatIsNeverReachedNeverStops) {
  ToyWorld w(basic_program());
  ASSERT_EQ(w.attach(), GRDBG_OK);
  int line = 99;
  uint64_t id;
  ASSERT_EQ(grdbg_debugger_set_breakpoints(w.dbg, "a.toy", &line, 1, &id), GRDBG_OK);
  GRCORE_Outcome outcome;
  ASSERT_EQ(w.run(&outcome), GRCORE_OK);
  EXPECT_EQ(outcome, GRCORE_OUTCOME_FINISHED);
  EXPECT_EQ(w.toy.output, "r=2\nx=3\ny=7\n");
}

// ---------------------------------------------------------------------------
// Arming
// ---------------------------------------------------------------------------

TEST(Arming, AnAttachedDebuggerWithNothingToDoLeavesTheFastPathAlone) {
  ToyWorld w(basic_program());
  ASSERT_EQ(w.attach(), GRDBG_OK);
  EXPECT_FALSE(grdbg_debugger_armed(w.dbg));
  EXPECT_FALSE(grcore_context_request_pending(w.ctx, w.dbg->kind));
  // The kind exists, and belongs to the debugger's key.
  EXPECT_EQ(grcore_context_request_kind_key(w.ctx, w.dbg->kind), grdbg_debugger_key());
  // A handler of another service never runs: no poll left the fast path.
  int slow_polls = 0;
  static const GRCORE_Key probe_key = GRCORE_KEY_INIT("probe", GRCORE_CARDINALITY_ONE, GRCORE_PHASE_OBSERVE, nullptr,
      [](GRCORE_Context *, void * v, GRCORE_PollCall *) { ++*static_cast<int *>(v); }, nullptr, nullptr, nullptr, nullptr);
  ASSERT_EQ(grcore_context_register(w.ctx, &probe_key, &slow_polls), GRCORE_OK);
  GRCORE_Outcome outcome;
  ASSERT_EQ(w.run(&outcome), GRCORE_OK);
  EXPECT_EQ(outcome, GRCORE_OUTCOME_FINISHED);
  EXPECT_GT(w.toy.polls, 5u);
  EXPECT_EQ(slow_polls, 0);
}

TEST(Arming, ItArmsForABreakpointAndDisarmsWhenTheLastIsCleared) {
  ToyWorld w(basic_program());
  ASSERT_EQ(w.attach(), GRDBG_OK);
  int line = 2;
  uint64_t id;
  ASSERT_EQ(grdbg_debugger_set_breakpoints(w.dbg, "a.toy", &line, 1, &id), GRDBG_OK);
  EXPECT_TRUE(grdbg_debugger_armed(w.dbg));
  EXPECT_TRUE(grcore_context_request_pending(w.ctx, w.dbg->kind));
  ASSERT_EQ(grdbg_debugger_set_breakpoints(w.dbg, "a.toy", nullptr, 0, nullptr), GRDBG_OK);
  EXPECT_FALSE(grdbg_debugger_armed(w.dbg));
  EXPECT_FALSE(grcore_context_request_pending(w.ctx, w.dbg->kind));
}

TEST(Arming, DisarmClearsBreakpointsAndStepsAndTheProgramThenRunsFree) {
  ToyWorld w(basic_program());
  ASSERT_EQ(w.attach(), GRDBG_OK);
  int lines[] = {2, 4};
  uint64_t ids[2];
  ASSERT_EQ(grdbg_debugger_set_breakpoints(w.dbg, "a.toy", lines, 2, ids), GRDBG_OK);
  w.run_to_pause();
  ASSERT_EQ(grdbg_debugger_step(w.dbg, GRDBG_STEP_IN), GRDBG_OK);
  ASSERT_EQ(grdbg_debugger_disarm(w.dbg), GRDBG_OK);
  EXPECT_EQ(grdbg_debugger_breakpoint_count(w.dbg), 0u);
  EXPECT_FALSE(grdbg_debugger_armed(w.dbg));
  w.resume_to_end();
  EXPECT_EQ(w.toy.output, "r=2\nx=3\ny=7\n");
  // Still attached; a breakpoint set again arms it again.
  EXPECT_EQ(grdbg_debugger_get(w.ctx), w.dbg);
  ASSERT_EQ(grdbg_debugger_set_breakpoints(w.dbg, "a.toy", lines, 1, ids), GRDBG_OK);
  EXPECT_TRUE(grdbg_debugger_armed(w.dbg));
}

TEST(Arming, ARequestedPauseStopsAtTheNextPollThatMayPauseAndIsSpent) {
  ToyWorld w(basic_program());
  ASSERT_EQ(w.attach(), GRDBG_OK);
  ASSERT_EQ(grdbg_debugger_request_pause(w.dbg), GRDBG_OK);
  EXPECT_TRUE(grdbg_debugger_armed(w.dbg));
  w.run_to_pause();
  EXPECT_EQ(here(w.dbg).line, 1);
  EXPECT_EQ(stop_reason(w.dbg), GRDBG_STOP_PAUSE);
  ASSERT_EQ(grdbg_debugger_continue(w.dbg), GRDBG_OK);
  EXPECT_FALSE(grdbg_debugger_armed(w.dbg));  // it was a one-shot
  w.resume_to_end();
}

// ---------------------------------------------------------------------------
// What may be read, and when
// ---------------------------------------------------------------------------

TEST(Reads, AreRefusedUnlessTheContextIsPausedOrAtPollAndHeldByTheCaller) {
  ToyWorld w(basic_program());
  ASSERT_EQ(w.attach(), GRDBG_OK);
  size_t total = 77, available = 77, n = 77;
  GRDBG_Frame frame;
  GRDBG_Scope scope;
  GRDBG_Variable variable;
  GRDBG_Stop stop;
  bool found;
  // Before the first run the context is parked.
  EXPECT_EQ(grdbg_debugger_frames(w.dbg, &total, &available), GRDBG_ERR_INVALID);
  EXPECT_EQ(total, 77u);  // untouched
  EXPECT_EQ(grdbg_debugger_frame(w.dbg, 0, &frame), GRDBG_ERR_INVALID);
  EXPECT_EQ(grdbg_debugger_scope_count(w.dbg, 0, &n), GRDBG_ERR_INVALID);
  EXPECT_EQ(grdbg_debugger_scope(w.dbg, 0, 0, &scope), GRDBG_ERR_INVALID);
  EXPECT_EQ(grdbg_debugger_variable(w.dbg, 0, 0, 0, &variable), GRDBG_ERR_INVALID);
  EXPECT_EQ(grdbg_debugger_find_variable(w.dbg, 0, "x", &found, &variable), GRDBG_ERR_INVALID);
  EXPECT_EQ(grdbg_debugger_stopped(w.dbg, &stop), GRDBG_ERR_INVALID);
  EXPECT_EQ(grdbg_debugger_step(w.dbg, GRDBG_STEP_IN), GRDBG_ERR_INVALID);
  EXPECT_EQ(n, 77u);

  int line = 2;
  uint64_t id;
  ASSERT_EQ(grdbg_debugger_set_breakpoints(w.dbg, "a.toy", &line, 1, &id), GRDBG_OK);
  w.run_to_pause();
  EXPECT_EQ(grdbg_debugger_frames(w.dbg, &total, &available), GRDBG_OK);

  // Another thread holds nothing, so it reads nothing.
  GRDBG_Result r = GRDBG_OK;
  std::thread([&] { r = grdbg_debugger_frames(w.dbg, &total, &available); }).join();
  EXPECT_EQ(r, GRDBG_ERR_INVALID);

  w.resume_to_end();
}

TEST(Reads, AreRefusedWhileTheGuestIsRunning) {
  ToyWorld w(basic_program());
  ASSERT_EQ(w.attach(), GRDBG_OK);
  struct State { GRDBG_Debugger * d; GRDBG_Result frames; GRDBG_Result step; GRDBG_Result stopped; } state{w.dbg, GRDBG_OK, GRDBG_OK, GRDBG_OK};
  auto fn = [](GRCORE_Context *, void * s) {
    auto * st = static_cast<State *>(s);
    size_t t, a;
    GRDBG_Stop stop;
    st->frames = grdbg_debugger_frames(st->d, &t, &a);
    st->step = grdbg_debugger_step(st->d, GRDBG_STEP_IN);
    st->stopped = grdbg_debugger_stopped(st->d, &stop);
    return GRCORE_STEP_FINISHED;
  };
  GRCORE_Outcome outcome;
  ASSERT_EQ(grcore_run(w.ctx, fn, &state, &outcome), GRCORE_OK);
  EXPECT_EQ(state.frames, GRDBG_ERR_INVALID);
  EXPECT_EQ(state.step, GRDBG_ERR_INVALID);
  EXPECT_EQ(state.stopped, GRDBG_ERR_INVALID);
  EXPECT_FALSE(grdbg_debugger_armed(w.dbg));  // the refused step armed nothing
}

TEST(Reads, ANonOwnerThatTheContextWasReleasedToReadsAfterAcquiringIt) {
  ToyWorld w(basic_program());
  ASSERT_EQ(w.attach(), GRDBG_OK);
  int line = 2;
  uint64_t id;
  ASSERT_EQ(grdbg_debugger_set_breakpoints(w.dbg, "a.toy", &line, 1, &id), GRDBG_OK);
  w.run_to_pause();
  ASSERT_EQ(grcore_context_release(w.ctx), GRCORE_OK);
  size_t total = 0, available = 0;
  GRDBG_Result before = GRDBG_OK, after = GRDBG_ERR_INVALID;
  std::thread([&] {
    before = grdbg_debugger_frames(w.dbg, &total, &available);  // not held yet
    EXPECT_EQ(grcore_context_acquire(w.ctx), GRCORE_OK);
    after = grdbg_debugger_frames(w.dbg, &total, &available);
    EXPECT_EQ(grcore_context_release(w.ctx), GRCORE_OK);
  }).join();
  EXPECT_EQ(before, GRDBG_ERR_INVALID);
  EXPECT_EQ(after, GRDBG_OK);
  ASSERT_EQ(grcore_context_acquire(w.ctx), GRCORE_OK);
}

// ---------------------------------------------------------------------------
// The snapshot of a stop
// ---------------------------------------------------------------------------

namespace {

/// main calls f, which calls g: stopped in g, three frames deep.
toy::Program three_deep() {
  toy::Program p;
  p.fn("main", "a.toy", {"x"}).set(1, "x", 5).call(2, "f").print(3, "x");
  p.fn("f", "a.toy", {"a", "b"}).set(10, "a", 7).call(11, "g").print(12, "a");
  p.fn("g", "a.toy", {"n"}).set(20, "n", 9).add(21, "n", 1).print(22, "n");
  return p;
}

}  // namespace

TEST(Snapshot, FramesAreInnermostFirstWithTheirNamesFilesLinesAndEngine) {
  ToyWorld w(three_deep());
  ASSERT_EQ(w.attach(), GRDBG_OK);
  int line = 21;
  uint64_t id;
  ASSERT_EQ(grdbg_debugger_set_breakpoints(w.dbg, "a.toy", &line, 1, &id), GRDBG_OK);
  w.run_to_pause();
  size_t total = 0, available = 0;
  ASSERT_EQ(grdbg_debugger_frames(w.dbg, &total, &available), GRDBG_OK);
  EXPECT_EQ(total, 3u);
  EXPECT_EQ(available, 3u);
  const int expected_line[] = {21, 11, 2};
  for (size_t i = 0; i < 3; ++i) {
    GRDBG_Frame frame;
    ASSERT_EQ(grdbg_debugger_frame(w.dbg, i, &frame), GRDBG_OK);
    EXPECT_EQ(frame.depth, i);
    EXPECT_EQ(frame.name, "frame " + std::to_string(i + 1));
    EXPECT_STREQ(frame.file, "a.toy");
    EXPECT_EQ(frame.line, expected_line[i]);
    EXPECT_STREQ(frame.engine, "toy");
  }
  GRDBG_Frame frame;
  EXPECT_EQ(grdbg_debugger_frame(w.dbg, 3, &frame), GRDBG_ERR_INVALID);
}

TEST(Snapshot, ScopesAndVariablesAreReadThroughTheDescriptorPerFrame) {
  ToyWorld w(three_deep());
  ASSERT_EQ(w.attach(), GRDBG_OK);
  int line = 21;
  uint64_t id;
  ASSERT_EQ(grdbg_debugger_set_breakpoints(w.dbg, "a.toy", &line, 1, &id), GRDBG_OK);
  w.run_to_pause();
  EXPECT_EQ(scope_names(w.dbg, 0), (std::vector<std::string>{"Locals", "Globals"}));

  GRDBG_Scope scope;
  ASSERT_EQ(grdbg_debugger_scope(w.dbg, 0, 0, &scope), GRDBG_OK);
  EXPECT_EQ(scope.kind, GRDBG_SCOPE_LOCAL);
  EXPECT_EQ(scope.variable_count, 1u);
  ASSERT_EQ(grdbg_debugger_scope(w.dbg, 0, 1, &scope), GRDBG_OK);
  EXPECT_EQ(scope.kind, GRDBG_SCOPE_GLOBAL);

  GRDBG_Variable v;
  ASSERT_EQ(grdbg_debugger_variable(w.dbg, 0, 0, 0, &v), GRDBG_OK);
  EXPECT_STREQ(v.name, "n");
  EXPECT_STREQ(v.text, "9");
  EXPECT_EQ(v.kind, GRDBG_VALUE_ENGINE);
  // Frame 2 (index 1) shows its own variables.
  ASSERT_EQ(grdbg_debugger_scope(w.dbg, 1, 0, &scope), GRDBG_OK);
  EXPECT_EQ(scope.variable_count, 2u);
  ASSERT_EQ(grdbg_debugger_variable(w.dbg, 1, 0, 0, &v), GRDBG_OK);
  EXPECT_STREQ(v.name, "a");
  EXPECT_STREQ(v.text, "7");
  ASSERT_EQ(grdbg_debugger_variable(w.dbg, 1, 0, 1, &v), GRDBG_OK);
  EXPECT_STREQ(v.name, "b");
  EXPECT_STREQ(v.text, "0");
  ASSERT_EQ(grdbg_debugger_variable(w.dbg, 2, 0, 0, &v), GRDBG_OK);
  EXPECT_STREQ(v.name, "x");
  EXPECT_STREQ(v.text, "5");
  // Out of range anywhere is a refusal, not a read.
  EXPECT_EQ(grdbg_debugger_variable(w.dbg, 0, 0, 1, &v), GRDBG_ERR_INVALID);
  EXPECT_EQ(grdbg_debugger_variable(w.dbg, 0, 2, 0, &v), GRDBG_ERR_INVALID);
  EXPECT_EQ(grdbg_debugger_variable(w.dbg, 3, 0, 0, &v), GRDBG_ERR_INVALID);
  EXPECT_EQ(grdbg_debugger_scope(w.dbg, 0, 2, &scope), GRDBG_ERR_INVALID);
  size_t n = 5;
  EXPECT_EQ(grdbg_debugger_scope_count(w.dbg, 9, &n), GRDBG_ERR_INVALID);
  EXPECT_EQ(n, 5u);
}

TEST(Snapshot, CompiledFramesRemainReadableThroughTheirNativeSite) {
  CompiledSnapshotCode code;
  CompiledSnapshotState state;
  CompiledSnapshotRun run{&state, &code};
  toy::Program program;
  program.fn("main", "compiled.toy", {"x"}).nop(40);
  ToyWorld w(std::move(program));
  ASSERT_EQ(grcore_context_register(w.ctx, &compiled_snapshot_key, &state),
      GRCORE_OK);
  ASSERT_EQ(grcore_engine_register(w.ctx, &compiled_snapshot_engine,
      &state.engine), GRCORE_OK);
  ASSERT_EQ(code.register_with(w.ctx, state.engine), GRCORE_OK);
  ASSERT_EQ(w.attach(), GRDBG_OK);

  const GRCORE_PollIdentity target[] = {{10, 0, state.engine}};
  uint64_t breakpoint = 0;
  ASSERT_EQ(grdbg_debugger_set_instruction_breakpoints(w.dbg,
      "compiled.toy", target, 1, &breakpoint), GRDBG_OK);

  GRCORE_Outcome outcome;
  ASSERT_EQ(grcore_run(w.ctx, run_compiled_snapshot_frame, &run, &outcome),
      GRCORE_OK);
  ASSERT_EQ(outcome, GRCORE_OUTCOME_PAUSED);

  size_t total = 0, available = 0;
  ASSERT_EQ(grdbg_debugger_frames(w.dbg, &total, &available), GRDBG_OK);
  ASSERT_EQ(total, 1u);
  ASSERT_EQ(available, 1u);
  GRDBG_Frame frame{};
  ASSERT_EQ(grdbg_debugger_frame(w.dbg, 0, &frame), GRDBG_OK);
  EXPECT_EQ(frame.depth, 0u);
  EXPECT_EQ(frame.line, 40);
  EXPECT_STREQ(frame.engine, "compiled-snapshot-test");
  GRDBG_FrameIdentity identity = GRDBG_FRAME_IDENTITY_INIT;
  ASSERT_EQ(grdbg_debugger_frame_identity(w.dbg, 0, &identity), GRDBG_OK);
  EXPECT_EQ(identity.function, 10u);
  EXPECT_EQ(identity.offset, 0u);
  EXPECT_EQ(identity.engine, state.engine);

  size_t scopes = 0;
  ASSERT_EQ(grdbg_debugger_scope_count(w.dbg, 0, &scopes), GRDBG_OK);
  ASSERT_EQ(scopes, 1u);
  GRDBG_Scope scope{};
  ASSERT_EQ(grdbg_debugger_scope(w.dbg, 0, 0, &scope), GRDBG_OK);
  EXPECT_STREQ(scope.name, "Locals");
  ASSERT_EQ(scope.variable_count, 1u);
  GRDBG_Variable variable{};
  ASSERT_EQ(grdbg_debugger_variable(w.dbg, 0, 0, 0, &variable), GRDBG_OK);
  EXPECT_STREQ(variable.name, "x");
  EXPECT_STREQ(variable.text, "1234");

  size_t memories = 0;
  ASSERT_EQ(grdbg_debugger_memory_count(w.dbg, 0, &memories), GRDBG_OK);
  ASSERT_EQ(memories, 1u);
  GRDBG_Memory memory{};
  ASSERT_EQ(grdbg_debugger_memory(w.dbg, 0, 0, &memory), GRDBG_OK);
  EXPECT_STREQ(memory.name, "memory");
  EXPECT_EQ(memory.size_bytes, 4u);
  std::array<char, 4> contents{};
  ASSERT_EQ(grdbg_debugger_read_memory(w.dbg, 0, 0, 0, contents.data(),
      contents.size()), GRDBG_OK);
  EXPECT_EQ(contents, (std::array<char, 4>{{'W', 'A', 'S', 'M'}}));
}

TEST(Snapshot, ResumeEpochRejectsSameCompiledPollBeforeDebuggerStopRefresh) {
  CompiledSnapshotCode code;
  CompiledSnapshotState state;
  CompiledSnapshotRun run{&state, &code};
  toy::Program program;
  program.fn("main", "compiled.toy", {"x"}).nop(40);
  ToyWorld w(std::move(program));
  ASSERT_EQ(grcore_context_register(w.ctx, &compiled_snapshot_key, &state),
      GRCORE_OK);
  ASSERT_EQ(grcore_engine_register(w.ctx, &compiled_snapshot_engine,
      &state.engine), GRCORE_OK);
  ASSERT_EQ(code.register_with(w.ctx, state.engine), GRCORE_OK);
  ASSERT_EQ(w.attach(), GRDBG_OK);
  const GRCORE_PollIdentity target[] = {{10, 0, state.engine}};
  uint64_t breakpoint = 0;
  ASSERT_EQ(grdbg_debugger_set_instruction_breakpoints(w.dbg,
      "compiled.toy", target, 1, &breakpoint), GRDBG_OK);
  GRCORE_Outcome outcome;
  ASSERT_EQ(grcore_run(w.ctx, run_compiled_snapshot_frame, &run, &outcome),
      GRCORE_OK);
  ASSERT_EQ(outcome, GRCORE_OUTCOME_PAUSED);
  EXPECT_EQ(grcore_context_run_epoch(w.ctx), 1u);
  GRDBG_FrameIdentity saved = GRDBG_FRAME_IDENTITY_INIT;
  ASSERT_EQ(grdbg_debugger_frame_identity(w.dbg, 0, &saved), GRDBG_OK);

  const uint64_t fuel_used = grcore_context_fuel_used(w.ctx);
  ASSERT_EQ(grcore_context_set_fuel(w.ctx, fuel_used), GRCORE_OK);
  ASSERT_EQ(grdbg_debugger_set_instruction_breakpoints(w.dbg,
      "compiled.toy", nullptr, 0, nullptr), GRDBG_OK);
  ASSERT_EQ(grcore_resume(w.ctx, &outcome), GRCORE_OK);
  ASSERT_EQ(outcome, GRCORE_OUTCOME_PAUSED);
  EXPECT_EQ(grcore_context_run_epoch(w.ctx), 2u);
  ASSERT_EQ(grcore_context_pause_key_count(w.ctx), 1u);
  EXPECT_EQ(grcore_context_pause_key(w.ctx, 0),
      grcore_core_key(GRCORE_REQUEST_FUEL));

  GRCORE_FrameWalk walk;
  GRCORE_AbstractFrame current{};
  ASSERT_EQ(grcore_frame_walk_begin(w.ctx, &walk), GRCORE_OK);
  ASSERT_TRUE(grcore_frame_walk_next(&walk, &current));
  EXPECT_EQ(current.native_base, reinterpret_cast<uintptr_t>(
      &run.native_words[6]));
  EXPECT_EQ(current.site, &code.site);
  EXPECT_EQ(current.identity.function, saved.function);
  EXPECT_EQ(current.identity.offset, saved.offset);
  EXPECT_EQ(current.identity.engine, saved.engine);
  GRDBG_Frame frame{};
  EXPECT_EQ(grdbg_debugger_frame(w.dbg, 0, &frame), GRDBG_ERR_INVALID);

  GRDBG_Stop stop{};
  ASSERT_EQ(grdbg_debugger_stopped(w.dbg, &stop), GRDBG_OK);
  EXPECT_EQ(stop.reason, GRDBG_STOP_NONE);
  ASSERT_NE(stop.other_key, nullptr);
  EXPECT_STREQ(stop.other_key, "fuel");
  ASSERT_EQ(grdbg_debugger_frame_identity(w.dbg, 0, &saved), GRDBG_OK);
}

TEST(Snapshot, AValueLongerThanTheDisplayCapIsCutOutsideAUtf8SequenceAndMarked) {
  toy::Program p;
  p.fn("main", "a.toy", {"big", "small"}).set(1, "big", static_cast<int64_t>(toy::kLongValue)).set(2, "small", 7).nop(3);
  ToyWorld w(std::move(p));
  ASSERT_EQ(w.attach(), GRDBG_OK);
  int line = 3;
  uint64_t id;
  ASSERT_EQ(grdbg_debugger_set_breakpoints(w.dbg, "a.toy", &line, 1, &id), GRDBG_OK);
  w.run_to_pause();
  GRDBG_Variable v;
  ASSERT_EQ(grdbg_debugger_variable(w.dbg, 0, 0, 0, &v), GRDBG_OK);
  std::string text = v.text;
  // 9,000 bytes of three-byte characters, cut at 8,192: 8,190 is the last whole
  // character, and an ellipsis (three bytes) says it was cut.
  EXPECT_EQ(text.size(), 8190u + 3u);
  EXPECT_EQ(text.substr(8190), "\xe2\x80\xa6");
  EXPECT_EQ(text.substr(0, 3), "\xe2\x82\xac");
  ASSERT_EQ(grdbg_debugger_variable(w.dbg, 0, 0, 1, &v), GRDBG_OK);
  EXPECT_STREQ(v.text, "7");  // and a short one is untouched
}

TEST(Snapshot, AVariableCanBeFoundByNameInnermostScopeFirst) {
  ToyWorld w(three_deep());
  ASSERT_EQ(w.attach(), GRDBG_OK);
  int line = 21;
  uint64_t id;
  ASSERT_EQ(grdbg_debugger_set_breakpoints(w.dbg, "a.toy", &line, 1, &id), GRDBG_OK);
  w.run_to_pause();
  bool found = false;
  GRDBG_Variable v;
  ASSERT_EQ(grdbg_debugger_find_variable(w.dbg, 0, "n", &found, &v), GRDBG_OK);
  EXPECT_TRUE(found);
  EXPECT_STREQ(v.text, "9");
  ASSERT_EQ(grdbg_debugger_find_variable(w.dbg, 0, "g", &found, &v), GRDBG_OK);
  EXPECT_TRUE(found);  // in the Globals scope
  ASSERT_EQ(grdbg_debugger_find_variable(w.dbg, 0, "a", &found, &v), GRDBG_OK);
  EXPECT_FALSE(found);  // f's variable, not g's
  ASSERT_EQ(grdbg_debugger_find_variable(w.dbg, 1, "a", &found, nullptr), GRDBG_OK);
  EXPECT_TRUE(found);
  EXPECT_EQ(grdbg_debugger_find_variable(w.dbg, 0, nullptr, &found, &v), GRDBG_ERR_INVALID);
}

TEST(Snapshot, ATenThousandFrameStackRecordsTheCapAndCountsTheRest) {
  toy::Program p;
  p.fn("main", "a.toy").gset(1, 10000).call(2, "deep");
  p.fn("deep", "d.toy").gadd(5, -1).jg(6, 3).jmp(7, 4).call(8, "deep").nop(9);
  ToyWorld w(std::move(p));
  ASSERT_EQ(w.attach(), GRDBG_OK);
  int line = 9;
  uint64_t id;
  ASSERT_EQ(grdbg_debugger_set_breakpoints(w.dbg, "d.toy", &line, 1, &id), GRDBG_OK);
  w.run_to_pause();
  size_t total = 0, available = 0;
  ASSERT_EQ(grdbg_debugger_frames(w.dbg, &total, &available), GRDBG_OK);
  EXPECT_EQ(total, 10001u);  // main and 10,000 calls of deep
  EXPECT_EQ(available, 1000u);
  GRDBG_Frame frame;
  EXPECT_EQ(grdbg_debugger_frame(w.dbg, 999, &frame), GRDBG_OK);
  EXPECT_EQ(grdbg_debugger_frame(w.dbg, 1000, &frame), GRDBG_ERR_INVALID);
}

TEST(Snapshot, IsDroppedByAContinueAndTheGenerationSaysSo) {
  ToyWorld w(three_deep());
  ASSERT_EQ(w.attach(), GRDBG_OK);
  int lines[] = {21, 22};
  uint64_t ids[2];
  ASSERT_EQ(grdbg_debugger_set_breakpoints(w.dbg, "a.toy", lines, 2, ids), GRDBG_OK);
  w.run_to_pause();
  uint64_t g1 = grdbg_debugger_generation(w.dbg);
  GRDBG_Frame frame;
  ASSERT_EQ(grdbg_debugger_frame(w.dbg, 0, &frame), GRDBG_OK);
  EXPECT_EQ(grdbg_debugger_generation(w.dbg), g1);  // reads change nothing
  ASSERT_EQ(grdbg_debugger_continue(w.dbg), GRDBG_OK);
  EXPECT_NE(grdbg_debugger_generation(w.dbg), g1);
  w.resume_to_pause();
  EXPECT_EQ(here(w.dbg).line, 22);  // a fresh stop, a fresh snapshot
  EXPECT_EQ(grdbg_debugger_generation(nullptr), 0u);
}

TEST(Snapshot, AStaleSnapshotIsRefusedNotMisread) {
  ToyWorld w(three_deep());
  ASSERT_EQ(w.attach(), GRDBG_OK);
  int line = 21;
  uint64_t id;
  ASSERT_EQ(grdbg_debugger_set_breakpoints(w.dbg, "a.toy", &line, 1, &id), GRDBG_OK);
  w.run_to_pause();
  GRDBG_Frame frame;
  ASSERT_EQ(grdbg_debugger_frame(w.dbg, 2, &frame), GRDBG_OK);  // records the stack
  // The host resumes without telling the debugger, and the program pauses
  // again on its fuel budget, one statement on. The debugger's handler did not
  // run for that pause (YIELD runs only when nothing else paused), so nothing
  // told it that its snapshot is old.
  ASSERT_EQ(grcore_context_set_fuel(w.ctx, grcore_context_fuel_used(w.ctx)), GRCORE_OK);
  w.resume_to_pause();
  EXPECT_EQ(grcore_context_pause_key(w.ctx, 0), grcore_core_key(GRCORE_REQUEST_FUEL));
  // The innermost frame moved: the old record is refused, not misread.
  EXPECT_EQ(grdbg_debugger_frame(w.dbg, 0, &frame), GRDBG_ERR_INVALID);
  // Beginning the stop, as the host must at every pause, takes a new snapshot.
  GRDBG_Stop stop;
  ASSERT_EQ(grdbg_debugger_stopped(w.dbg, &stop), GRDBG_OK);
  EXPECT_EQ(stop.reason, GRDBG_STOP_NONE);
  ASSERT_NE(stop.other_key, nullptr);
  EXPECT_STREQ(stop.other_key, "fuel");
  ASSERT_EQ(grdbg_debugger_frame(w.dbg, 0, &frame), GRDBG_OK);
  EXPECT_EQ(frame.line, 22);
}

GRDBG_TEST_MAIN()
