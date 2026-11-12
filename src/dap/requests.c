/*
 * SPDX-License-Identifier: LGPL-3.0-only
 *
 * Copyright (C) 2026 Corey Pennycuff
 *
 * This file is part of Ghoti.io Runtime-debug.
 *
 * Ghoti.io Runtime-debug is free software: you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public License version
 * 3 as published by the Free Software Foundation.
 *
 * Ghoti.io Runtime-debug is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU Lesser
 * General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

/**
 * @file
 *
 * The requests: each is read, turned into a call on the model, and answered.
 *
 * The adapter holds no debug logic beyond id mapping and the shapes of
 * messages (AD-15). A frame id is the model's frame index plus a base that advances at every stop; a
 * variablesReference names a (frame, scope) pair and is issued by `scopes`
 * and forgotten when the model says what it returned earlier is stale. Lines
 * are converted at the edge: the model is 1-based.
 *
 * Every response is written before the request that asked for it is
 * considered handled, and a request that asks the host to proceed records that
 * in `dap->proceed` only after its response is out.
 */

#include <ghoti.io/runtime-debug/macros.h>

#include "dap_internal.h"

#include <limits.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#define MAX_REFS (1u << 20)

typedef GRDBG_Result (*Handler)(GRDBG_Dap *, const GRDBG_Request *);

/* ---- arguments ---------------------------------------------------------- */

static const GTEXT_JSON_Value * arg(const GRDBG_Request * rq, const char * key) {
  return gtext_json_object_get(rq->arguments, key, strlen(key));
}

/* 1 if present and an integer, 0 if absent, -1 if present and not one. */
static int arg_int(const GRDBG_Request * rq, const char * key, int64_t * out) {
  const GTEXT_JSON_Value * v = arg(rq, key);
  if (v == NULL) {
    return 0;
  }
  return gtext_json_get_i64(v, out) == GTEXT_JSON_OK ? 1 : -1;
}

static int arg_bool(const GRDBG_Request * rq, const char * key, bool * out) {
  const GTEXT_JSON_Value * v = arg(rq, key);
  if (v == NULL) {
    return 0;
  }
  return gtext_json_get_bool(v, out) == GTEXT_JSON_OK ? 1 : -1;
}

/* A string argument, copied and terminated on the session's allocator. NULL
 * with *bad set for a string that is not usable (wrong type, or holding a
 * NUL); NULL with *bad clear for absent or out of memory. */
static char * arg_string(GRDBG_Dap * dap, const GTEXT_JSON_Value * v, bool * bad,
    bool * oom) {
  *bad = false;
  *oom = false;
  if (v == NULL) {
    return NULL;
  }
  const char * s;
  size_t n;
  if (gtext_json_get_string(v, &s, &n) != GTEXT_JSON_OK ||
      memchr(s, '\0', n) != NULL) {
    *bad = true;
    return NULL;
  }
  char * copy = dap->allocator->malloc_fn(dap->allocator->ctx, n + 1);
  if (copy == NULL) {
    *oom = true;
    return NULL;
  }
  memcpy(copy, s, n);
  copy[n] = '\0';
  return copy;
}

static void free_string(GRDBG_Dap * dap, char * s) {
  if (s != NULL) {
    dap->allocator->free_fn(dap->allocator->ctx, s);
  }
}

static int64_t to_client_line(const GRDBG_Dap * dap, int line) {
  return dap->lines_from_1 ? line : (int64_t)line - 1;
}

/* A client line to the model's, or zero if there is none. */
static int to_model_line(const GRDBG_Dap * dap, int64_t line) {
  int64_t model = dap->lines_from_1 ? line : line + 1;
  return model >= 1 && model <= INT_MAX ? (int)model : 0;
}

static int64_t client_column(const GRDBG_Dap * dap) {
  return dap->columns_from_1 ? 1 : 0;
}

/* ---- ids ---------------------------------------------------------------- */

/* Forgets what the model says is gone. When the generation has moved, the
 * variablesReferences are forgotten, and the frame ids move on: ids are numbered
 * from 1 and never reused, so the stop that follows starts above every id the
 * earlier one could have issued, and a stale id is unknown, not a wrong frame.
 * `available` is how many frames this stop has, which the ids it issues span. */
static void sync_ids(GRDBG_Dap * dap, size_t available) {
  uint64_t now = grdbg_debugger_generation(dap->debugger);
  if (now != dap->generation) {
    /* (The first stop spends nothing: ids start at 1.) */
    if (dap->generation != 0) {
      dap->frame_base += dap->frame_span > 0 ? dap->frame_span : 1;
    }
    dap->ref_count = 0;
    dap->generation = now;
    dap->frame_span = 0;
  }
  if (available > dap->frame_span) {
    dap->frame_span = available;
  }
}

/* The variablesReference for (frame, scope), issued if it is new. Zero if the
 * table is full or memory is short. */
static size_t ref_for(GRDBG_Dap * dap, size_t frame, size_t scope) {
  for (size_t i = 0; i < dap->ref_count; i++) {
    if (dap->refs[i].frame == frame && dap->refs[i].scope == scope) {
      return i + 1;
    }
  }
  if (dap->ref_count >= MAX_REFS) {
    return 0;
  }
  if (dap->ref_count == dap->ref_capacity) {
    size_t capacity = dap->ref_capacity == 0 ? 8 : dap->ref_capacity * 2;
    GRDBG_Ref * grown = dap->allocator->realloc_fn(
        dap->allocator->ctx, dap->refs, capacity * sizeof *grown);
    if (grown == NULL) {
      return 0;
    }
    dap->refs = grown;
    dap->ref_capacity = capacity;
  }
  dap->refs[dap->ref_count].frame = frame;
  dap->refs[dap->ref_count].scope = scope;
  return ++dap->ref_count;
}

/* ---- common replies ----------------------------------------------------- */

static GRDBG_Result not_stopped(GRDBG_Dap * dap, const GRDBG_Request * rq) {
  return grdbg_response_error(dap, rq, "the program is not stopped");
}

/* Whether the program is stopped, as the model sees it: ::GRDBG_OK, or
 * ::GRDBG_ERR_OOM when the model could not even read the stop (the program may
 * well be stopped, and "it is not" would be a wrong answer), or another result
 * for a program that is not. */
static GRDBG_Result stop_state(GRDBG_Dap * dap) {
  size_t total;
  return grdbg_debugger_frames(dap->debugger, &total, NULL);
}

/* Answers "the program is not stopped" for a result that says so, and passes
 * an out-of-memory result up unanswered so that it is reported as one. */
static GRDBG_Result refuse_unless_stopped(
    GRDBG_Dap * dap, const GRDBG_Request * rq, GRDBG_Result state) {
  return state == GRDBG_ERR_OOM ? state : not_stopped(dap, rq);
}

/* The frame id of an argument, as a model index, or SIZE_MAX if there is none
 * (the caller says whether absent is an error). */
static GRDBG_Result frame_arg(GRDBG_Dap * dap, const GRDBG_Request * rq,
    const char * key, bool required, size_t * out_index, bool * out_replied) {
  *out_replied = false;
  int64_t id = 0;
  int have = arg_int(rq, key, &id);
  size_t total, available;
  GRDBG_Result state = grdbg_debugger_frames(dap->debugger, &total, &available);
  if (state != GRDBG_OK) {
    *out_replied = true;
    return refuse_unless_stopped(dap, rq, state);
  }
  if (have == 0 && !required) {
    *out_index = 0;
    return GRDBG_OK;
  }
  sync_ids(dap, available);
  if (have != 1 || id < 1 || (uint64_t)id <= dap->frame_base ||
      (uint64_t)id - dap->frame_base > available) {
    *out_replied = true;
    return grdbg_response_error(dap, rq, "unknown frame id");
  }
  *out_index = (size_t)((uint64_t)id - dap->frame_base) - 1;
  return GRDBG_OK;
}

static const char * kind_name(GRDBG_ValueKind kind) {
  return kind == GRDBG_VALUE_ENGINE ? "value" : "raw";
}

/* ---- the requests ------------------------------------------------------- */

static GRDBG_Result do_initialize(GRDBG_Dap * dap, const GRDBG_Request * rq) {
  bool flag;
  if (arg_bool(rq, "linesStartAt1", &flag) == 1) {
    dap->lines_from_1 = flag;
  }
  if (arg_bool(rq, "columnsStartAt1", &flag) == 1) {
    dap->columns_from_1 = flag;
  }
  GRDBG_Out out;
  GRDBG_Result r = grdbg_response_begin(dap, rq, true, &out);
  if (r != GRDBG_OK) {
    return r;
  }
  grdbg_out_key(&out, "supportsConfigurationDoneRequest");
  grdbg_out_bool(&out, true);
  grdbg_out_key(&out, "supportsInstructionBreakpoints");
  grdbg_out_bool(&out, true);
  grdbg_out_key(&out, "supportsSteppingGranularity");
  grdbg_out_bool(&out, true);
  grdbg_out_key(&out, "supportsReadMemoryRequest");
  grdbg_out_bool(&out, true);
  grdbg_out_key(&out, "supportsTerminateRequest");
  grdbg_out_bool(&out, true);
  r = grdbg_response_end(dap, rq, &out);
  if (r != GRDBG_OK) {
    return r;
  }
  r = grdbg_event_begin(dap, "initialized", false, &out);
  if (r != GRDBG_OK) {
    return r;
  }
  return grdbg_event_end(dap, &out);
}

/* launch and attach: the host already started the context. */
static GRDBG_Result do_accept(GRDBG_Dap * dap, const GRDBG_Request * rq) {
  return grdbg_response_ok(dap, rq);
}

static GRDBG_Result do_set_breakpoints(
    GRDBG_Dap * dap, const GRDBG_Request * rq) {
  const GTEXT_JSON_Value * source = arg(rq, "source");
  bool bad, oom;
  char * path = arg_string(dap,
      source == NULL ? NULL : gtext_json_object_get(source, "path", 4), &bad,
      &oom);
  if (oom) {
    return GRDBG_ERR_OOM;
  }
  if (path == NULL) {
    return grdbg_response_error(
        dap, rq, "setBreakpoints needs a source with a string path");
  }

  /* The list: `breakpoints` objects with a line, or the older `lines`. */
  const GTEXT_JSON_Value * list = arg(rq, "breakpoints");
  bool objects = list != NULL;
  if (list == NULL) {
    list = arg(rq, "lines");
  }
  size_t count = 0;
  if (list != NULL) {
    if (gtext_json_typeof(list) != GTEXT_JSON_ARRAY) {
      free_string(dap, path);
      return grdbg_response_error(dap, rq, "breakpoints must be an array");
    }
    count = gtext_json_array_size(list);
  }
  if (count > dap->limits.max_breakpoints) {
    free_string(dap, path);
    return grdbg_response_error(dap, rq, "too many breakpoints");
  }
  int * lines = NULL;
  uint64_t * ids = NULL;
  if (count > 0) {
    lines = dap->allocator->malloc_fn(dap->allocator->ctx, count * sizeof *lines);
    ids = dap->allocator->malloc_fn(dap->allocator->ctx, count * sizeof *ids);
    if (lines == NULL || ids == NULL) {
      dap->allocator->free_fn(dap->allocator->ctx, lines);
      dap->allocator->free_fn(dap->allocator->ctx, ids);
      free_string(dap, path);
      return GRDBG_ERR_OOM;
    }
  }
  GRDBG_Result result = GRDBG_OK;
  const char * problem = NULL;
  for (size_t i = 0; i < count && problem == NULL; i++) {
    const GTEXT_JSON_Value * item = gtext_json_array_get(list, i);
    const GTEXT_JSON_Value * line_value = objects
        ? gtext_json_object_get(item, "line", 4)
        : item;
    int64_t line;
    if (line_value == NULL || gtext_json_get_i64(line_value, &line) != GTEXT_JSON_OK) {
      problem = "a breakpoint needs an integer line";
    } else if ((lines[i] = to_model_line(dap, line)) == 0) {
      problem = "a breakpoint line is out of range";
    }
  }
  if (problem == NULL) {
    GRDBG_Result set = grdbg_debugger_set_breakpoints(
        dap->debugger, path, lines, count, ids);
    if (set == GRDBG_ERR_LIMIT) {
      problem = "too many breakpoints";
    } else if (set == GRDBG_ERR_OOM) {
      result = GRDBG_ERR_OOM;
    } else if (set != GRDBG_OK) {
      problem = "the breakpoints could not be set";
    }
  }
  if (problem != NULL) {
    result = grdbg_response_error(dap, rq, problem);
  } else if (result == GRDBG_OK) {
    GRDBG_Out out;
    result = grdbg_response_begin(dap, rq, true, &out);
    if (result == GRDBG_OK) {
      grdbg_out_key(&out, "breakpoints");
      grdbg_out_arr_begin(&out);
      for (size_t i = 0; i < count; i++) {
        grdbg_out_obj_begin(&out);
        grdbg_out_key(&out, "id");
        grdbg_out_int(&out, (int64_t)ids[i]);
        grdbg_out_key(&out, "verified");
        grdbg_out_bool(&out, true);
        grdbg_out_key(&out, "line");
        grdbg_out_int(&out, to_client_line(dap, lines[i]));
        grdbg_out_obj_end(&out);
      }
      grdbg_out_arr_end(&out);
      result = grdbg_response_end(dap, rq, &out);
    }
  }
  dap->allocator->free_fn(dap->allocator->ctx, lines);
  dap->allocator->free_fn(dap->allocator->ctx, ids);
  free_string(dap, path);
  return result;
}

static bool parse_u64_part(const char **cursor, uint64_t *out, char delimiter) {
  const char *p=*cursor;
  if(*p<'0'||*p>'9')return false;
  uint64_t value=0;
  do {
    unsigned digit=(unsigned)(*p-'0');
    if(value>(UINT64_MAX-digit)/10u)return false;
    value=value*10u+digit;
    p++;
  } while(*p>='0'&&*p<='9');
  if(delimiter?*p!=delimiter:*p!='\0')return false;
  *out=value;
  *cursor=delimiter?p+1:p;
  return true;
}

static bool parse_instruction_reference(const char *text,
    GRCORE_PollIdentity *identity) {
  static const char prefix[]="grdbg:";
  if(!text||strncmp(text,prefix,sizeof(prefix)-1)!=0)return false;
  const char *cursor=text+sizeof(prefix)-1;
  uint64_t first=0,second=0;
  if(!parse_u64_part(&cursor,&first,':')||
      !parse_u64_part(&cursor,&second,':')||first==0||first>UINT32_MAX)
    return false;
  identity->engine=(uint32_t)first;
  identity->function=second;
  return parse_u64_part(&cursor,&identity->offset,'\0');
}

static GRDBG_Result do_set_instruction_breakpoints(
    GRDBG_Dap *dap,const GRDBG_Request *rq) {
  const GTEXT_JSON_Value *list=arg(rq,"breakpoints");
  if(list&&gtext_json_typeof(list)!=GTEXT_JSON_ARRAY)
    return grdbg_response_error(dap,rq,"breakpoints must be an array");
  size_t count=list?gtext_json_array_size(list):0;
  if(count>dap->limits.max_breakpoints||
      count>SIZE_MAX/sizeof(GRCORE_PollIdentity)||
      count>SIZE_MAX/sizeof(uint64_t))
    return grdbg_response_error(dap,rq,"too many instruction breakpoints");
  GRCORE_PollIdentity *identities=count?
      dap->allocator->malloc_fn(dap->allocator->ctx,
          count*sizeof(*identities)):NULL;
  uint64_t *ids=count?dap->allocator->malloc_fn(dap->allocator->ctx,
      count*sizeof(*ids)):NULL;
  GRCORE_PollIdentity *accepted=count?
      dap->allocator->malloc_fn(dap->allocator->ctx,
          count*sizeof(*accepted)):NULL;
  uint64_t *accepted_ids=count?dap->allocator->malloc_fn(dap->allocator->ctx,
      count*sizeof(*accepted_ids)):NULL;
  size_t *accepted_indexes=count?dap->allocator->malloc_fn(dap->allocator->ctx,
      count*sizeof(*accepted_indexes)):NULL;
  GRCORE_InstructionValidity *validation=count?
      dap->allocator->calloc_fn(dap->allocator->ctx,count,
          sizeof(*validation)):NULL;
  char **references=count?dap->allocator->calloc_fn(dap->allocator->ctx,
      count,sizeof(*references)):NULL;
  if(count&&(!identities||!ids||!accepted||!accepted_ids||
      !accepted_indexes||!validation||!references)){
    dap->allocator->free_fn(dap->allocator->ctx,identities);
    dap->allocator->free_fn(dap->allocator->ctx,ids);
    dap->allocator->free_fn(dap->allocator->ctx,accepted);
    dap->allocator->free_fn(dap->allocator->ctx,accepted_ids);
    dap->allocator->free_fn(dap->allocator->ctx,accepted_indexes);
  dap->allocator->free_fn(dap->allocator->ctx,validation);
    dap->allocator->free_fn(dap->allocator->ctx,references);
    return GRDBG_ERR_OOM;
  }
  const char *problem=NULL;
  bool oom=false;
  for(size_t i=0;i<count&&!problem;i++){
    const GTEXT_JSON_Value *item=gtext_json_array_get(list,i);
    const GTEXT_JSON_Value *reference=item?
        gtext_json_object_get(item,"instructionReference",20):NULL;
    bool bad=false,alloc_failed=false;
    references[i]=arg_string(dap,reference,&bad,&alloc_failed);
    if(alloc_failed){oom=true;break;}
    if(bad||!references[i]||
        !parse_instruction_reference(references[i],&identities[i])){
      problem="instructionReference must include grdbg engine, function and offset";
      break;
    }
    int64_t relative=0;
    const GTEXT_JSON_Value *offset=item?
        gtext_json_object_get(item,"offset",6):NULL;
    if(offset&&gtext_json_get_i64(offset,&relative)!=GTEXT_JSON_OK){
      problem="instruction breakpoint offset must be an integer";
      break;
    }
    if(relative<0){
      uint64_t magnitude=(uint64_t)(-(relative+1))+1u;
      if(magnitude>identities[i].offset){
        problem="instruction breakpoint offset is out of range";
        break;
      }
      identities[i].offset-=magnitude;
    }else if((uint64_t)relative>UINT64_MAX-identities[i].offset){
      problem="instruction breakpoint offset is out of range";
      break;
    }else identities[i].offset+=(uint64_t)relative;
    const GTEXT_JSON_Value *condition=item?
        gtext_json_object_get(item,"condition",9):NULL;
    if(condition){
      const char *text=NULL;size_t length=0;
      if(gtext_json_get_string(condition,&text,&length)!=GTEXT_JSON_OK||length){
        problem="instruction breakpoint conditions are not supported";
        break;
      }
    }
    const GTEXT_JSON_Value *hit_condition=item?
        gtext_json_object_get(item,"hitCondition",12):NULL;
    if(hit_condition){
      problem="instruction breakpoint hit conditions are not supported";
      break;
    }
  }
  if(oom){
    for(size_t i=0;i<count;i++)free_string(dap,references?references[i]:NULL);
    dap->allocator->free_fn(dap->allocator->ctx,identities);
    dap->allocator->free_fn(dap->allocator->ctx,ids);
    dap->allocator->free_fn(dap->allocator->ctx,accepted);
    dap->allocator->free_fn(dap->allocator->ctx,accepted_ids);
    dap->allocator->free_fn(dap->allocator->ctx,accepted_indexes);
    dap->allocator->free_fn(dap->allocator->ctx,validation);
    dap->allocator->free_fn(dap->allocator->ctx,references);
    return GRDBG_ERR_OOM;
  }
  size_t accepted_count=0;
  if(!problem){
    const GRCORE_Context *context=grdbg_debugger_context(dap->debugger);
    for(size_t i=0;i<count;i++){
      validation[i]=grcore_engine_check_instruction_for(context,
          identities[i].engine,identities[i].function,identities[i].offset);
      if(validation[i]!=GRCORE_INSTRUCTION_INVALID){
        accepted[accepted_count]=identities[i];
        accepted_indexes[accepted_count]=i;
        accepted_count++;
      }
    }
    GRDBG_Result set=grdbg_debugger_set_instruction_breakpoints(
        dap->debugger,"<instructions>",accepted,accepted_count,accepted_ids);
    if(set==GRDBG_ERR_OOM)oom=true;
    else if(set!=GRDBG_OK)problem="the instruction breakpoints could not be set";
    else for(size_t i=0;i<accepted_count;i++)
      ids[accepted_indexes[i]]=accepted_ids[i];
  }
  if(oom){
    for(size_t i=0;i<count;i++)free_string(dap,references[i]);
    dap->allocator->free_fn(dap->allocator->ctx,identities);
    dap->allocator->free_fn(dap->allocator->ctx,ids);
    dap->allocator->free_fn(dap->allocator->ctx,accepted);
    dap->allocator->free_fn(dap->allocator->ctx,accepted_ids);
    dap->allocator->free_fn(dap->allocator->ctx,accepted_indexes);
    dap->allocator->free_fn(dap->allocator->ctx,validation);
    dap->allocator->free_fn(dap->allocator->ctx,references);
    return GRDBG_ERR_OOM;
  }
  GRDBG_Result result;
  if(problem)result=grdbg_response_error(dap,rq,problem);
  else {
    GRDBG_Out out;
    result=grdbg_response_begin(dap,rq,true,&out);
    if(result==GRDBG_OK){
      grdbg_out_key(&out,"breakpoints");grdbg_out_arr_begin(&out);
      for(size_t i=0;i<count;i++){
        grdbg_out_obj_begin(&out);
        if(validation[i]!=GRCORE_INSTRUCTION_INVALID){
          grdbg_out_key(&out,"id");grdbg_out_int(&out,(int64_t)ids[i]);
        }
        grdbg_out_key(&out,"verified");
        grdbg_out_bool(&out,validation[i]==GRCORE_INSTRUCTION_VALID);
        if(validation[i]!=GRCORE_INSTRUCTION_VALID){
          grdbg_out_key(&out,"message");
          grdbg_out_string(&out,validation[i]==GRCORE_INSTRUCTION_INVALID?
              "instruction identity is not executable":
              "engine cannot verify this instruction identity");
        }
        char canonical[64];
        snprintf(canonical,sizeof(canonical),"grdbg:%u:%" PRIu64 ":%" PRIu64,
            identities[i].engine,identities[i].function,identities[i].offset);
        grdbg_out_key(&out,"instructionReference");
        grdbg_out_string(&out,canonical);
        grdbg_out_obj_end(&out);
      }
      grdbg_out_arr_end(&out);
      result=grdbg_response_end(dap,rq,&out);
    }
  }
  for(size_t i=0;i<count;i++)free_string(dap,references[i]);
  dap->allocator->free_fn(dap->allocator->ctx,identities);
  dap->allocator->free_fn(dap->allocator->ctx,ids);
  dap->allocator->free_fn(dap->allocator->ctx,accepted);
  dap->allocator->free_fn(dap->allocator->ctx,accepted_ids);
  dap->allocator->free_fn(dap->allocator->ctx,accepted_indexes);
    dap->allocator->free_fn(dap->allocator->ctx,validation);
  dap->allocator->free_fn(dap->allocator->ctx,references);
  return result;
}

static GRDBG_Result do_set_exception_breakpoints(
    GRDBG_Dap * dap, const GRDBG_Request * rq) {
  return grdbg_response_ok(dap, rq);
}

static GRDBG_Result do_configuration_done(
    GRDBG_Dap * dap, const GRDBG_Request * rq) {
  GRDBG_Result r = grdbg_response_ok(dap, rq);
  if (r == GRDBG_OK) {
    dap->proceed = (int)GRDBG_SERVE_RESUME + 1;
  }
  return r;
}

static GRDBG_Result do_threads(GRDBG_Dap * dap, const GRDBG_Request * rq) {
  GRDBG_Out out;
  GRDBG_Result r = grdbg_response_begin(dap, rq, true, &out);
  if (r != GRDBG_OK) {
    return r;
  }
  grdbg_out_key(&out, "threads");
  grdbg_out_arr_begin(&out);
  grdbg_out_obj_begin(&out);
  grdbg_out_key(&out, "id");
  grdbg_out_int(&out, 1);
  grdbg_out_key(&out, "name");
  grdbg_out_string(&out, "main");
  grdbg_out_obj_end(&out);
  grdbg_out_arr_end(&out);
  return grdbg_response_end(dap, rq, &out);
}

static GRDBG_Result do_stack_trace(GRDBG_Dap * dap, const GRDBG_Request * rq) {
  size_t total, available;
  GRDBG_Result state = grdbg_debugger_frames(dap->debugger, &total, &available);
  if (state != GRDBG_OK) {
    return refuse_unless_stopped(dap, rq, state);
  }
  sync_ids(dap, available);
  int64_t start = 0, levels = 0;
  if (arg_int(rq, "startFrame", &start) == -1 || start < 0 ||
      arg_int(rq, "levels", &levels) == -1 || levels < 0) {
    return grdbg_response_error(dap, rq, "startFrame and levels must be integers of at least zero");
  }
  size_t first = (uint64_t)start > available ? available : (size_t)start;
  size_t last = available;
  if (levels > 0 && (uint64_t)levels < last - first) {
    last = first + (size_t)levels;
  }
  if (last - first > dap->limits.max_frames) {
    last = first + dap->limits.max_frames;
  }
  GRDBG_Out out;
  GRDBG_Result r = grdbg_response_begin(dap, rq, true, &out);
  if (r != GRDBG_OK) {
    return r;
  }
  grdbg_out_key(&out, "stackFrames");
  grdbg_out_arr_begin(&out);
  for (size_t i = first; i < last; i++) {
    GRDBG_Frame frame;
    if (grdbg_debugger_frame(dap->debugger, i, &frame) != GRDBG_OK) {
      out.problem = "a frame could not be read";
      out.failed = true;
      break;
    }
    GRDBG_FrameIdentity identity=GRDBG_FRAME_IDENTITY_INIT;
    if(grdbg_debugger_frame_identity(dap->debugger,i,&identity)!=GRDBG_OK){
      out.problem="a frame identity could not be read";out.failed=true;break;
    }
    grdbg_out_obj_begin(&out);
    grdbg_out_key(&out, "id");
    grdbg_out_int(&out, (int64_t)(dap->frame_base + i + 1));
    grdbg_out_key(&out, "name");
    grdbg_out_string(&out, identity.function_name != NULL ?
        identity.function_name : frame.name);
    char instruction_reference[80];
    snprintf(instruction_reference,sizeof(instruction_reference),
        "grdbg:%u:%" PRIu64 ":%" PRIu64,identity.engine,
        identity.function,identity.offset);
    grdbg_out_key(&out,"instructionPointerReference");
    grdbg_out_string(&out,instruction_reference);
    if (frame.file != NULL) {
      grdbg_out_key(&out, "source");
      grdbg_out_obj_begin(&out);
      grdbg_out_key(&out, "name");
      grdbg_out_string(&out, frame.file);
      if (frame.line > 0) {
        grdbg_out_key(&out, "path");
        grdbg_out_string(&out, frame.file);
      }
      grdbg_out_obj_end(&out);
    }
    grdbg_out_key(&out, "line");
    grdbg_out_int(&out, frame.file != NULL && frame.line > 0 ?
        to_client_line(dap, frame.line) : 0);
    grdbg_out_key(&out, "column");
    grdbg_out_int(&out, client_column(dap));
    grdbg_out_obj_end(&out);
  }
  grdbg_out_arr_end(&out);
  grdbg_out_key(&out, "totalFrames");
  grdbg_out_int(&out, (int64_t)total);
  return grdbg_response_end(dap, rq, &out);
}

static const char * default_scope_name(GRDBG_ScopeKind kind) {
  switch (kind) {
    case GRDBG_SCOPE_CLOSURE:
      return "Closure";
    case GRDBG_SCOPE_GLOBAL:
      return "Globals";
    case GRDBG_SCOPE_LOCAL:
      break;
  }
  return "Locals";
}

static GRDBG_Result do_scopes(GRDBG_Dap * dap, const GRDBG_Request * rq) {
  size_t frame;
  bool replied;
  GRDBG_Result r = frame_arg(dap, rq, "frameId", true, &frame, &replied);
  if (replied || r != GRDBG_OK) {
    return r;
  }
  size_t count;
  if (grdbg_debugger_scope_count(dap->debugger, frame, &count) != GRDBG_OK) {
    return grdbg_response_error(dap, rq, "the frame could not be read");
  }
  size_t memories=0;
  if(grdbg_debugger_memory_count(dap->debugger,frame,&memories)!=GRDBG_OK)
    return grdbg_response_error(dap,rq,"the frame memory could not be read");
  if(memories>SIZE_MAX-count)
    return grdbg_response_error(dap,rq,"too many scopes");
  size_t total_scopes=count+(memories?1u:0u);
  GRDBG_Out out;
  r = grdbg_response_begin(dap, rq, true, &out);
  if (r != GRDBG_OK) {
    return r;
  }
  grdbg_out_key(&out, "scopes");
  grdbg_out_arr_begin(&out);
  for (size_t i = 0; i < total_scopes; i++) {
    GRDBG_Scope scope={0};
    bool memory_scope=memories&&i==count;
    if (!memory_scope&&grdbg_debugger_scope(dap->debugger, frame, i,
          &scope) != GRDBG_OK) {
      out.problem = "a scope could not be read";out.failed = true;break;
    }
    size_t ref = ref_for(dap, frame, i);
    if (ref == 0) {
      out.problem = "too many scopes have been issued for this stop";
      out.failed = true;
      break;
    }
    grdbg_out_obj_begin(&out);
    grdbg_out_key(&out, "name");
    grdbg_out_string(&out,memory_scope?"Linear memories":
        (scope.name[0] != '\0' ? scope.name:default_scope_name(scope.kind)));
    if (!memory_scope&&scope.kind == GRDBG_SCOPE_LOCAL) {
      grdbg_out_key(&out, "presentationHint");
      grdbg_out_string(&out, "locals");
    }
    grdbg_out_key(&out, "variablesReference");
    grdbg_out_int(&out, (int64_t)ref);
    grdbg_out_key(&out, "namedVariables");
    grdbg_out_int(&out, (int64_t)(memory_scope?memories:scope.variable_count));
    grdbg_out_key(&out, "expensive");
    grdbg_out_bool(&out, false);
    grdbg_out_obj_end(&out);
  }
  grdbg_out_arr_end(&out);
  return grdbg_response_end(dap, rq, &out);
}

static GRDBG_Result do_variables(GRDBG_Dap * dap, const GRDBG_Request * rq) {
  GRDBG_Result state = stop_state(dap);
  if (state != GRDBG_OK) {
    return refuse_unless_stopped(dap, rq, state);
  }
  {
    size_t total, available;
    if (grdbg_debugger_frames(dap->debugger, &total, &available) == GRDBG_OK) {
      sync_ids(dap, available);
    }
  }
  int64_t ref = 0, start = 0, count = 0;
  if (arg_int(rq, "variablesReference", &ref) != 1 || ref < 1 ||
      (uint64_t)ref > dap->ref_count) {
    return grdbg_response_error(dap, rq, "unknown variablesReference");
  }
  if (arg_int(rq, "start", &start) == -1 || start < 0 ||
      arg_int(rq, "count", &count) == -1 || count < 0) {
    return grdbg_response_error(dap, rq, "start and count must be integers of at least zero");
  }
  GRDBG_Ref entry = dap->refs[ref - 1];
  size_t ordinary_scopes=0;
  if(grdbg_debugger_scope_count(dap->debugger,entry.frame,&ordinary_scopes)!=GRDBG_OK)
    return grdbg_response_error(dap,rq,"the scope could not be read");
  if(entry.scope==ordinary_scopes){
    size_t memories=0;
    if(grdbg_debugger_memory_count(dap->debugger,entry.frame,&memories)!=GRDBG_OK||
        memories==0)return grdbg_response_error(dap,rq,"the memory scope is stale");
    size_t first=(uint64_t)start>memories?memories:(size_t)start;
    size_t last=memories;
    if(count>0&&(uint64_t)count<last-first)last=first+(size_t)count;
    if(last-first>dap->limits.max_variables)last=first+dap->limits.max_variables;
    GRDBG_Out out;
    GRDBG_Result r=grdbg_response_begin(dap,rq,true,&out);
    if(r!=GRDBG_OK)return r;
    grdbg_out_key(&out,"variables");grdbg_out_arr_begin(&out);
    for(size_t i=first;i<last;i++){
      GRDBG_Memory memory;
      if(grdbg_debugger_memory(dap->debugger,entry.frame,i,&memory)!=GRDBG_OK){
        out.problem="a memory range could not be read";out.failed=true;break;
      }
      grdbg_out_obj_begin(&out);
      grdbg_out_key(&out,"name");grdbg_out_string(&out,memory.name);
      char value[64];
      snprintf(value,sizeof(value),"%" PRIu64 " bytes",memory.size_bytes);
      grdbg_out_key(&out,"value");grdbg_out_string(&out,value);
      grdbg_out_key(&out,"type");grdbg_out_string(&out,"WebAssembly memory");
      grdbg_out_key(&out,"variablesReference");grdbg_out_int(&out,0);
      char memory_reference[80];
      snprintf(memory_reference,sizeof(memory_reference),"grdbg-memory:%" PRIu64 ":%zu",
          dap->frame_base+entry.frame+1u,i);
      grdbg_out_key(&out,"memoryReference");grdbg_out_string(&out,memory_reference);
      grdbg_out_obj_end(&out);
    }
    grdbg_out_arr_end(&out);
    return grdbg_response_end(dap,rq,&out);
  }
  if(entry.scope>ordinary_scopes)
    return grdbg_response_error(dap,rq,"unknown variablesReference");
  GRDBG_Scope scope;
  if (grdbg_debugger_scope(dap->debugger, entry.frame, entry.scope, &scope) != GRDBG_OK) {
    return grdbg_response_error(dap, rq, "the scope could not be read");
  }
  size_t first = (uint64_t)start > scope.variable_count ? scope.variable_count
                                                        : (size_t)start;
  size_t last = scope.variable_count;
  if (count > 0 && (uint64_t)count < last - first) {
    last = first + (size_t)count;
  }
  if (last - first > dap->limits.max_variables) {
    last = first + dap->limits.max_variables;
  }
  GRDBG_Out out;
  GRDBG_Result r = grdbg_response_begin(dap, rq, true, &out);
  if (r != GRDBG_OK) {
    return r;
  }
  grdbg_out_key(&out, "variables");
  grdbg_out_arr_begin(&out);
  for (size_t i = first; i < last; i++) {
    GRDBG_Variable v;
    if (grdbg_debugger_variable(dap->debugger, entry.frame, entry.scope, i, &v) != GRDBG_OK) {
      out.problem = "a variable could not be read";
      out.failed = true;
      break;
    }
    grdbg_out_obj_begin(&out);
    grdbg_out_key(&out, "name");
    grdbg_out_string(&out, v.name);
    grdbg_out_key(&out, "value");
    grdbg_out_string(&out, v.text);
    grdbg_out_key(&out, "type");
    grdbg_out_string(&out, kind_name(v.kind));
    grdbg_out_key(&out, "variablesReference");
    grdbg_out_int(&out, 0);
    grdbg_out_obj_end(&out);
  }
  grdbg_out_arr_end(&out);
  return grdbg_response_end(dap, rq, &out);
}

static GRDBG_Result do_read_memory(GRDBG_Dap*dap,const GRDBG_Request*rq) {
  static const char prefix[]="grdbg-memory:";
  bool bad=false,oom=false;
  char *reference=arg_string(dap,arg(rq,"memoryReference"),&bad,&oom);
  if(oom)return GRDBG_ERR_OOM;
  if(bad||!reference||strncmp(reference,prefix,sizeof(prefix)-1)!=0){
    free_string(dap,reference);
    return grdbg_response_error(dap,rq,"memoryReference is invalid or stale");
  }
  const char *cursor=reference+sizeof(prefix)-1;
  uint64_t frame_id=0,memory_index=0;
  if(!parse_u64_part(&cursor,&frame_id,':')||
      !parse_u64_part(&cursor,&memory_index,'\0')){
    free_string(dap,reference);
    return grdbg_response_error(dap,rq,"memoryReference is invalid or stale");
  }
  size_t total=0,available=0;
  GRDBG_Result state=grdbg_debugger_frames(dap->debugger,&total,&available);
  if(state!=GRDBG_OK){free_string(dap,reference);return refuse_unless_stopped(dap,rq,state);}
  sync_ids(dap,available);
  if(frame_id<=dap->frame_base||frame_id-dap->frame_base>available){
    free_string(dap,reference);
    return grdbg_response_error(dap,rq,"memoryReference is invalid or stale");
  }
  size_t frame=(size_t)(frame_id-dap->frame_base-1u);
  size_t memory_count=0;
  GRDBG_Memory info;
  if(grdbg_debugger_memory_count(dap->debugger,frame,&memory_count)!=GRDBG_OK||
      memory_index>=memory_count||
      grdbg_debugger_memory(dap->debugger,frame,(size_t)memory_index,&info)!=GRDBG_OK){
    free_string(dap,reference);
    return grdbg_response_error(dap,rq,"memoryReference is invalid or stale");
  }
  int64_t requested_offset=0,requested_count=0;
  int offset_status=arg_int(rq,"offset",&requested_offset);
  if((offset_status!=0&&offset_status!=1)||
      arg_int(rq,"count",&requested_count)!=1||requested_count<0||
      (uint64_t)requested_count>dap->limits.max_message_bytes){
    free_string(dap,reference);
    return grdbg_response_error(dap,rq,
        "offset must be an integer when provided; count must be a nonnegative integer within the read limit");
  }
  /* Every issued reference names the start of its WebAssembly memory, so a
   * negative DAP-relative offset points before that memory's first byte. */
  if(requested_offset<0){
    free_string(dap,reference);
    return grdbg_response_error(dap,rq,"memory read starts outside the memory");
  }
  uint64_t offset=(uint64_t)requested_offset;
  if(offset>info.size_bytes){
    free_string(dap,reference);
    return grdbg_response_error(dap,rq,"memory read starts outside the memory");
  }
  uint64_t remaining=info.size_bytes-offset;
  size_t requested=(uint64_t)requested_count>remaining?
      (size_t)remaining:(size_t)requested_count;
  /* Base64 expands by 4/3 and the DAP response adds a fixed JSON envelope,
   * address and framing fields. Reserve 256 bytes for that envelope so the
   * encoded response body stays within the configured message cap. */
  size_t output_limit=dap->limits.max_message_bytes>256u?
      ((dap->limits.max_message_bytes-256u)/4u)*3u:0u;
  if(requested>output_limit){
    free_string(dap,reference);
    return grdbg_response_error(dap,rq,
        "memory read exceeds the encoded response limit");
  }
  /* A read that runs past the end of the memory succeeds with what is there:
   * DAP's ReadMemoryArguments have no flag to ask for that, and a client
   * reading fixed-size pages sends none. unreadableBytes says how many of the
   * count asked for were not. */
  size_t read_count=requested;
  if(read_count>SIZE_MAX-2u||((read_count+2u)/3u)>SIZE_MAX/4u){
    free_string(dap,reference);
    return grdbg_response_error(dap,rq,"memory read is too large");
  }
  size_t encoded_length=4u*((read_count+2u)/3u);
  uint8_t *bytes=read_count?dap->allocator->malloc_fn(dap->allocator->ctx,
      read_count):NULL;
  char *encoded=dap->allocator->malloc_fn(dap->allocator->ctx,
      encoded_length+1u);
  if((read_count&&!bytes)||!encoded){
    dap->allocator->free_fn(dap->allocator->ctx,bytes);
    dap->allocator->free_fn(dap->allocator->ctx,encoded);
    free_string(dap,reference);
    return GRDBG_ERR_OOM;
  }
  GRDBG_Result result=grdbg_debugger_read_memory(dap->debugger,frame,
      (size_t)memory_index,offset,bytes,read_count);
  if(result!=GRDBG_OK){
    dap->allocator->free_fn(dap->allocator->ctx,bytes);
    dap->allocator->free_fn(dap->allocator->ctx,encoded);
    free_string(dap,reference);
    return grdbg_response_error(dap,rq,"memory could not be read");
  }
  static const char alphabet[]="ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  size_t out=0;
  for(size_t i=0;i<read_count;i+=3){
    uint32_t chunk=(uint32_t)bytes[i]<<16;
    size_t remain=read_count-i;
    if(remain>1)chunk|=(uint32_t)bytes[i+1]<<8;
    if(remain>2)chunk|=bytes[i+2];
    encoded[out++]=alphabet[(chunk>>18)&63u];
    encoded[out++]=alphabet[(chunk>>12)&63u];
    encoded[out++]=remain>1?alphabet[(chunk>>6)&63u]:'=';
    encoded[out++]=remain>2?alphabet[chunk&63u]:'=';
  }
  encoded[out]='\0';
  dap->allocator->free_fn(dap->allocator->ctx,bytes);
  free_string(dap,reference);
  GRDBG_Out response;
  result=grdbg_response_begin(dap,rq,true,&response);
  if(result==GRDBG_OK){
    char address[32];
    snprintf(address,sizeof(address),"0x%" PRIx64,offset);
    grdbg_out_key(&response,"address");grdbg_out_string(&response,address);
    grdbg_out_key(&response,"data");grdbg_out_string(&response,encoded);
    if(read_count!=(size_t)requested_count){
      grdbg_out_key(&response,"unreadableBytes");
      grdbg_out_int(&response,requested_count-(int64_t)read_count);
    }
    result=grdbg_response_end(dap,rq,&response);
  }
  dap->allocator->free_fn(dap->allocator->ctx,encoded);
  return result;
}

static GRDBG_Result do_evaluate(GRDBG_Dap * dap, const GRDBG_Request * rq) {
  size_t frame;
  bool replied;
  GRDBG_Result r = frame_arg(dap, rq, "frameId", false, &frame, &replied);
  if (replied || r != GRDBG_OK) {
    return r;
  }
  bool bad, oom;
  char * name = arg_string(dap, arg(rq, "expression"), &bad, &oom);
  if (oom) {
    return GRDBG_ERR_OOM;
  }
  bool found = false;
  GRDBG_Variable v;
  if (name != NULL) {
    GRDBG_Result looked = grdbg_debugger_find_variable(
        dap->debugger, frame, name, &found, &v);
    free_string(dap, name);
    if (looked == GRDBG_ERR_OOM) {
      return looked;
    }
    if (looked != GRDBG_OK) {
      return grdbg_response_error(dap, rq, "the frame could not be read");
    }
  }
  if (!found) {
    return grdbg_response_error(
        dap, rq, "evaluation of expressions is not supported");
  }
  GRDBG_Out out;
  r = grdbg_response_begin(dap, rq, true, &out);
  if (r != GRDBG_OK) {
    return r;
  }
  grdbg_out_key(&out, "result");
  grdbg_out_string(&out, v.text);
  grdbg_out_key(&out, "type");
  grdbg_out_string(&out, kind_name(v.kind));
  grdbg_out_key(&out, "variablesReference");
  grdbg_out_int(&out, 0);
  return grdbg_response_end(dap, rq, &out);
}

static GRDBG_Result do_continue(GRDBG_Dap * dap, const GRDBG_Request * rq) {
  GRDBG_Result state = stop_state(dap);
  if (state != GRDBG_OK) {
    return refuse_unless_stopped(dap, rq, state);
  }
  if (grdbg_debugger_continue(dap->debugger) != GRDBG_OK) {
    return grdbg_response_error(dap, rq, "the program could not be continued");
  }
  /* The model is already resumed, so the host must be told to resume whether
   * or not the response gets out. */
  dap->proceed = (int)GRDBG_SERVE_RESUME + 1;
  GRDBG_Out out;
  GRDBG_Result r = grdbg_response_begin(dap, rq, true, &out);
  if (r != GRDBG_OK) {
    return r;
  }
  grdbg_out_key(&out, "allThreadsContinued");
  grdbg_out_bool(&out, true);
  return grdbg_response_end(dap, rq, &out);
}

static GRDBG_Result do_step(
    GRDBG_Dap * dap, const GRDBG_Request * rq, GRDBG_StepKind kind) {
  GRDBG_Result state = stop_state(dap);
  if (state != GRDBG_OK) {
    return refuse_unless_stopped(dap, rq, state);
  }
  GRDBG_Result s = grdbg_debugger_step(dap->debugger, kind);
  if (s == GRDBG_ERR_OOM) {
    return s;
  }
  if (s != GRDBG_OK) {
    return grdbg_response_error(dap, rq, "the step could not be started");
  }
  dap->proceed = (int)GRDBG_SERVE_RESUME + 1; /* the step is armed: see do_continue */
  return grdbg_response_ok(dap, rq);
}

static GRDBG_Result do_granular_step(GRDBG_Dap *dap,
    const GRDBG_Request *rq,GRDBG_StepKind ordinary) {
  const GTEXT_JSON_Value *value=arg(rq,"granularity");
  if(!value)return do_step(dap,rq,ordinary);
  const char *text=NULL;size_t length=0;
  if(gtext_json_get_string(value,&text,&length)!=GTEXT_JSON_OK)
    return grdbg_response_error(dap,rq,"granularity must be a string");
  if(length==11&&!memcmp(text,"instruction",11))
    return do_step(dap,rq,ordinary==GRDBG_STEP_OVER?
        GRDBG_STEP_OVER_INSTRUCTION:
        ordinary==GRDBG_STEP_IN?GRDBG_STEP_INSTRUCTION:GRDBG_STEP_OUT);
  if((length==9&&!memcmp(text,"statement",9))||
      (length==4&&!memcmp(text,"line",4)))
    return do_step(dap,rq,ordinary);
  return grdbg_response_error(dap,rq,"granularity must be statement, line, or instruction");
}

static GRDBG_Result do_next(GRDBG_Dap * dap, const GRDBG_Request * rq) {
  return do_granular_step(dap,rq,GRDBG_STEP_OVER);
}

static GRDBG_Result do_step_in(GRDBG_Dap * dap, const GRDBG_Request * rq) {
  return do_granular_step(dap,rq,GRDBG_STEP_IN);
}

static GRDBG_Result do_step_out(GRDBG_Dap * dap, const GRDBG_Request * rq) {
  return do_granular_step(dap, rq, GRDBG_STEP_OUT);
}

static GRDBG_Result do_pause(GRDBG_Dap * dap, const GRDBG_Request * rq) {
  GRDBG_Result state = stop_state(dap);
  if (state == GRDBG_ERR_OOM) {
    return state;
  }
  if (state != GRDBG_OK) {
    return grdbg_response_error(dap, rq,
        "the program is running: pausing it needs the host to post an interrupt");
  }
  return grdbg_response_ok(dap, rq);
}

static GRDBG_Result do_terminate(GRDBG_Dap * dap, const GRDBG_Request * rq) {
  GRDBG_Result r = grdbg_response_ok(dap, rq);
  if (r == GRDBG_OK) {
    dap->proceed = (int)GRDBG_SERVE_TERMINATE + 1;
  }
  return r;
}

static GRDBG_Result do_disconnect(GRDBG_Dap * dap, const GRDBG_Request * rq) {
  bool terminate = false;
  (void)arg_bool(rq, "terminateDebuggee", &terminate);
  GRDBG_Result r = grdbg_response_ok(dap, rq);
  if (r != GRDBG_OK) {
    return r;
  }
  dap->closed = true;
  if (terminate) {
    dap->proceed = (int)GRDBG_SERVE_TERMINATE + 1;
  } else {
    (void)grdbg_debugger_disarm(dap->debugger);
    dap->proceed = (int)GRDBG_SERVE_DETACH + 1;
  }
  return GRDBG_OK;
}

/* ---- dispatch ----------------------------------------------------------- */

static const struct {
  const char * name;
  Handler handler;
} requests[] = {
    {"initialize", do_initialize},
    {"launch", do_accept},
    {"attach", do_accept},
    {"setBreakpoints", do_set_breakpoints},
    {"setInstructionBreakpoints", do_set_instruction_breakpoints},
    {"setExceptionBreakpoints", do_set_exception_breakpoints},
    {"configurationDone", do_configuration_done},
    {"threads", do_threads},
    {"stackTrace", do_stack_trace},
    {"scopes", do_scopes},
    {"variables", do_variables},
    {"readMemory", do_read_memory},
    {"evaluate", do_evaluate},
    {"continue", do_continue},
    {"next", do_next},
    {"stepIn", do_step_in},
    {"stepOut", do_step_out},
    {"pause", do_pause},
    {"terminate", do_terminate},
    {"disconnect", do_disconnect},
};

static GRDBG_Result unsupported(GRDBG_Dap * dap, const GRDBG_Request * rq) {
  static const char prefix[] = "unsupported request: ";
  const size_t echoed = rq->command_length < GRDBG_ECHO_MAX ? rq->command_length : GRDBG_ECHO_MAX;
  size_t size = sizeof prefix + echoed;
  char * message = dap->allocator->malloc_fn(dap->allocator->ctx, size);
  if (message == NULL) {
    return grdbg_response_error(dap, rq, "unsupported request");
  }
  memcpy(message, prefix, sizeof prefix - 1);
  memcpy(message + sizeof prefix - 1, rq->command, echoed);
  message[size - 1] = '\0';
  GRDBG_Result r = grdbg_response_error(dap, rq, message);
  dap->allocator->free_fn(dap->allocator->ctx, message);
  return r;
}

GRDBG_Result grdbg_dap_handle(GRDBG_Dap * dap, const GTEXT_JSON_Value * root) {
  if (gtext_json_typeof(root) != GTEXT_JSON_OBJECT) {
    return GRDBG_OK; /* nothing to answer to */
  }
  GRDBG_Request rq;
  rq.command = "";
  rq.command_length = 0;
  rq.arguments = NULL;
  rq.seq = 0;

  /* What a request is, as far as the bytes say: a string `command` makes an
   * object one, and a `seq` it can be answered by. An object with neither has
   * nothing to answer to and is dropped; an object with a `seq` but no
   * command gets an error response; one with a command but no readable `seq`
   * is answered with request_seq 0, because it is plainly a request and its
   * client should hear that it was not understood. */
  int64_t seq;
  const GTEXT_JSON_Value * seq_value = gtext_json_object_get(root, "seq", 3);
  bool has_seq = seq_value != NULL && gtext_json_get_i64(seq_value, &seq) == GTEXT_JSON_OK;
  const GTEXT_JSON_Value * command = gtext_json_object_get(root, "command", 7);
  bool has_command = command != NULL &&
      gtext_json_get_string(command, &rq.command, &rq.command_length) == GTEXT_JSON_OK;
  if (!has_command) {
    rq.command = "";
    rq.command_length = 0;
  }
  if (!has_seq && !has_command) {
    return GRDBG_OK;
  }
  rq.seq = has_seq ? seq : 0;

  /* An absent `type` is taken as a request; a present one must say so. */
  const GTEXT_JSON_Value * type = gtext_json_object_get(root, "type", 4);
  if (type != NULL) {
    const char * type_text;
    size_t type_length;
    if (gtext_json_get_string(type, &type_text, &type_length) == GTEXT_JSON_OK &&
        ((type_length == 8 && memcmp(type_text, "response", 8) == 0) ||
            (type_length == 5 && memcmp(type_text, "event", 5) == 0))) {
      /* A client's response or event answers nothing this adapter asked: it
       * sends no reverse request, and a reply to a message that is not a
       * request would only be noise to the client. */
      return GRDBG_OK;
    }
    if (gtext_json_get_string(type, &type_text, &type_length) != GTEXT_JSON_OK ||
        type_length != 7 || memcmp(type_text, "request", 7) != 0) {
      return grdbg_response_error(dap, &rq, "not a request");
    }
  }
  if (!has_command) {
    return grdbg_response_error(dap, &rq, "the request has no command");
  }
  const GTEXT_JSON_Value * arguments = gtext_json_object_get(root, "arguments", 9);
  if (arguments != NULL && gtext_json_typeof(arguments) == GTEXT_JSON_OBJECT) {
    rq.arguments = arguments;
  }
  /* What a request reads out of the model is copied into its response, so the
   * strings it took are given back when it is done: a client that asks again
   * and again, within one stop, does not make the arena grow. A response not
   * sent because memory ran out is answered all the same, without allocating,
   * so the client is never left waiting for a reply that will not come. */
  GRDBG_ArenaMark mark = grdbg_arena_mark(dap->debugger);
  int64_t sent_before = dap->out_seq;
  GRDBG_Result result = GRDBG_ERR_INVALID;
  bool dispatched = false;
  for (size_t i = 0; i < sizeof requests / sizeof requests[0]; i++) {
    size_t n = strlen(requests[i].name);
    if (n == rq.command_length && memcmp(requests[i].name, rq.command, n) == 0) {
      /* There is one thread, id 1 (the `threads` reply says so): a request
       * that names another is about something that does not exist. */
      int64_t thread = 1;
      if (arg_int(&rq, "threadId", &thread) == 1 && thread != 1) {
        result = grdbg_response_error(dap, &rq,
            "threadId does not name a thread; the only thread is 1");
      } else {
        result = requests[i].handler(dap, &rq);
      }
      dispatched = true;
      break;
    }
  }
  if (!dispatched) {
    result = unsupported(dap, &rq);
  }
  grdbg_arena_release(dap->debugger, mark);
  if (result == GRDBG_ERR_OOM && dap->out_seq == sent_before) {
    (void)grdbg_response_oom(dap, rq.seq, rq.command, rq.command_length);
  }
  return result;
}
