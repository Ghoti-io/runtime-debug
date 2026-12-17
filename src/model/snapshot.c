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
 * The state of a stop: frames recorded from the abstract frame walk, and
 * scopes and variables read on demand through the engine's descriptor.
 *
 * Reading is allowed only while the context is paused or at-poll and held by
 * the calling thread (AD-20). The frames are copied by value, innermost first,
 * up to `max_frames`; the total is counted all the same. Scopes and variables
 * are not recorded: they are read when asked, and the strings they produce live
 * in an arena that is freed, with the frames, at the next resume. A recorded
 * frame is checked against the stack before it is used, so a snapshot that has
 * outlived its stop is refused instead of misread.
 */

#include <ghoti.io/runtime-debug/macros.h>

#include "model_internal.h"

#include <stdio.h>
#include <string.h>

/* A displayed value is cut here. An inspector can return an arbitrarily long
 * text, and a debugger shows a value, it does not dump one. */
#define VALUE_TEXT_MAX 8192u
#define CHUNK_MIN 2048u

void grdbg_invalidate(GRDBG_Debugger * d) {
  d->generation++;
  if (!d->have_snapshot && d->chunks == NULL && d->name_chunks == NULL) {
    return;
  }
  d->have_snapshot = false;
  d->frame_count = 0;
  d->frame_total = 0;
  while (d->chunks != NULL) {
    GRDBG_Chunk * next = d->chunks->next;
    grdbg_free(d, d->chunks);
    d->chunks = next;
  }
  while (d->name_chunks != NULL) {
    GRDBG_Chunk * next = d->name_chunks->next;
    grdbg_free(d, d->name_chunks);
    d->name_chunks = next;
  }
}

GRDBG_ArenaMark grdbg_arena_mark(const GRDBG_Debugger * d) {
  GRDBG_ArenaMark mark = {d->chunks, d->chunks != NULL ? d->chunks->used : 0};
  return mark;
}

void grdbg_arena_release(GRDBG_Debugger * d, GRDBG_ArenaMark mark) {
  if (mark.chunk != NULL) {
    bool found = false;
    for (const GRDBG_Chunk * c = d->chunks; c != NULL; c = c->next) {
      if (c == mark.chunk) {
        found = true;
        break;
      }
    }
    if (!found) {
      return; /* the stop ended since: the arena was emptied, not extended */
    }
  }
  /* The chunks taken since the mark are in front of the marked one. */
  while (d->chunks != mark.chunk) {
    GRDBG_Chunk * next = d->chunks->next;
    grdbg_free(d, d->chunks);
    d->chunks = next;
  }
  if (d->chunks != NULL) {
    d->chunks->used = mark.used;
  }
}

static void * arena_alloc(
    GRDBG_Debugger * d, GRDBG_Chunk ** head, size_t size) {
  size = (size + 7u) & ~(size_t)7u;
  GRDBG_Chunk * chunk = *head;
  if (chunk == NULL || chunk->capacity - chunk->used < size) {
    size_t capacity = size > CHUNK_MIN ? size : CHUNK_MIN;
    chunk = grdbg_alloc(d, sizeof *chunk + capacity);
    if (chunk == NULL) {
      return NULL;
    }
    chunk->capacity = capacity;
    chunk->used = 0;
    chunk->next = *head;
    *head = chunk;
  }
  void * p = (char *)(chunk + 1) + chunk->used;
  chunk->used += size;
  return p;
}

static char * arena_string(GRDBG_Debugger * d, GRDBG_Chunk ** head,
    const char * text, size_t length) {
  char * copy = arena_alloc(d, head, length + 1);
  if (copy != NULL) {
    if (length > 0) {
      memcpy(copy, text, length);
    }
    copy[length] = '\0';
  }
  return copy;
}

char * grdbg_arena_string(
    GRDBG_Debugger * d, const char * text, size_t length) {
  return arena_string(d, &d->chunks, text, length);
}

char * grdbg_snapshot_string(
    GRDBG_Debugger * d, const char * text, size_t length) {
  return arena_string(d, &d->name_chunks, text, length);
}

GRDBG_Result grdbg_snapshot_ensure(GRDBG_Debugger * d) {
  if (!grdbg_owned(d) || !grdbg_readable(d)) {
    return GRDBG_ERR_INVALID;
  }
  if (d->have_snapshot) {
    if (d->snapshot_run_epoch != grcore_context_run_epoch(d->context)) {
      return GRDBG_ERR_INVALID;
    }
    return GRDBG_OK;
  }
  GRCORE_FrameWalk walk;
  if (grcore_frame_walk_begin(d->context, &walk) != GRCORE_OK) {
    return GRDBG_ERR_INVALID;
  }
  d->frame_count = 0;
  d->frame_total = 0;
  d->snapshot_run_epoch = grcore_context_run_epoch(d->context);
  GRCORE_AbstractFrame frame;
  while (grdbg_frame_next(d->context, &walk, &frame)) {
    if (d->frame_total < d->limits.max_frames) {
      if (d->frame_count == d->frame_capacity) {
        size_t capacity = d->frame_capacity == 0 ? 16 : d->frame_capacity * 2;
        if (capacity > d->limits.max_frames) {
          capacity = d->limits.max_frames;
        }
        GRDBG_SnapFrame * grown = grdbg_alloc(d, capacity * sizeof *grown);
        if (grown == NULL) {
          d->frame_count = 0;
          d->frame_total = 0;
          return GRDBG_ERR_OOM;
        }
        if (d->frame_count > 0) {
          memcpy(grown, d->frames, d->frame_count * sizeof *grown);
        }
        grdbg_free(d, d->frames);
        d->frames = grown;
        d->frame_capacity = capacity;
      }
      GRDBG_SnapFrame * slot = &d->frames[d->frame_count++];
      slot->frame = frame;
      snprintf(slot->name, sizeof slot->name, "frame %zu", d->frame_total + 1);
      const char * function_name=grcore_frame_function_name(&frame);
      slot->function_name=function_name!=NULL?
          grdbg_snapshot_string(d,function_name,strlen(function_name)):NULL;
      if(function_name!=NULL&&slot->function_name==NULL){
        grdbg_invalidate(d);
        return GRDBG_ERR_OOM;
      }
    }
    d->frame_total++;
  }
  d->have_snapshot = true;
  return GRDBG_OK;
}

/* Compare the recorded frame with the same position in a fresh abstract walk.
 * Interpreter frames have a stack reference; compiled frames instead have a
 * native base and code site, and their guest-frame reference is only the
 * pairing anchor (its slots are stale). */
static bool same_live_frame(const GRCORE_AbstractFrame * saved,
    const GRCORE_AbstractFrame * current) {
  /* `depth` is the walk's, which counts the records a debugger passes over. */
  if (saved->context != current->context || saved->depth != current->depth ||
      saved->identity.function !=
          current->identity.function || saved->identity.engine !=
          current->identity.engine || saved->identity.offset !=
          current->identity.offset || saved->slot_count !=
          current->slot_count)
    return false;
  if (saved->native_base != 0) {
    return saved->frame.offset == 0 && saved->site != NULL &&
        current->native_base == saved->native_base &&
        current->frame.offset == 0 && current->site == saved->site &&
        current->guest_frame.offset == saved->guest_frame.offset;
  }
  return saved->site == NULL && saved->frame.offset != 0 &&
      current->native_base == 0 && current->frame.offset ==
          saved->frame.offset && current->site == NULL &&
      current->guest_frame.offset == 0;
}

/* A recorded frame, after checking that it is still a frame of this stack
 * where the stop left it. Re-walking also validates compiled frames, for which
 * `frame.frame` is intentionally the null reference. */
static GRDBG_Result frame_at(
    GRDBG_Debugger * d, size_t index, GRDBG_SnapFrame ** out) {
  if (d == NULL) {
    return GRDBG_ERR_INVALID;
  }
  GRDBG_Result r = grdbg_snapshot_ensure(d);
  if (r != GRDBG_OK) {
    return r;
  }
  if (index >= d->frame_count) {
    return GRDBG_ERR_INVALID;
  }
  GRDBG_SnapFrame * f = &d->frames[index];
  const GRCORE_Stack * stack = grcore_context_stack(d->context);
  GRCORE_FrameWalk walk;
  GRCORE_AbstractFrame current;
  if (stack == NULL || grcore_frame_walk_begin(d->context, &walk) !=
      GRCORE_OK) {
    return GRDBG_ERR_INVALID;
  }
  for (size_t depth = 0; depth <= index; ++depth) {
    if (!grdbg_frame_next(d->context, &walk, &current)) return GRDBG_ERR_INVALID;
  }
  if (!same_live_frame(&f->frame, &current)) return GRDBG_ERR_INVALID;
  if (f->frame.native_base == 0) {
    GRCORE_PollIdentity now;
    if (!grcore_stack_frame_valid(stack, f->frame.frame) ||
        grcore_stack_identity(stack, f->frame.frame, &now) != GRCORE_OK ||
        now.function != f->frame.identity.function ||
        now.engine != f->frame.identity.engine ||
        now.offset != f->frame.identity.offset)
      return GRDBG_ERR_INVALID;
  }
  *out = f;
  return GRDBG_OK;
}

GRDBG_Result grdbg_debugger_frames(GRDBG_Debugger * d, size_t * out_total,
    size_t * out_available) {
  if (d == NULL) {
    return GRDBG_ERR_INVALID;
  }
  GRDBG_Result r = grdbg_snapshot_ensure(d);
  if (r != GRDBG_OK) {
    return r;
  }
  if (out_total != NULL) {
    *out_total = d->frame_total;
  }
  if (out_available != NULL) {
    *out_available = d->frame_count;
  }
  return GRDBG_OK;
}

GRDBG_Result grdbg_debugger_frame(
    GRDBG_Debugger * d, size_t index, GRDBG_Frame * out) {
  GRDBG_SnapFrame * f;
  if (out == NULL) {
    return GRDBG_ERR_INVALID;
  }
  GRDBG_Result r = frame_at(d, index, &f);
  if (r != GRDBG_OK) {
    return r;
  }
  out->depth = index;  // The walk's own depth counts the records passed over.
  out->name = f->name;
  out->file = f->frame.location.file;
  out->line = f->frame.location.line;
  out->engine = f->frame.descriptor != NULL ? f->frame.descriptor->name : NULL;
  return GRDBG_OK;
}

GRDBG_Result grdbg_debugger_frame_identity(GRDBG_Debugger *d,size_t index,
    GRDBG_FrameIdentity *out) {
  if(out==NULL||out->size<offsetof(GRDBG_FrameIdentity,engine))
    return GRDBG_ERR_INVALID;
  size_t output_size=out->size;
  GRDBG_SnapFrame *f;
  GRDBG_Result result=frame_at(d,index,&f);
  if(result!=GRDBG_OK)return result;
  out->function_name=f->function_name;
  out->function=f->frame.identity.function;
  out->offset=f->frame.identity.offset;
  if(output_size>=offsetof(GRDBG_FrameIdentity,engine)+sizeof(out->engine))
    out->engine=f->frame.identity.engine;
  return GRDBG_OK;
}

GRDBG_Result grdbg_debugger_scope_count(
    GRDBG_Debugger * d, size_t frame, size_t * out_count) {
  GRDBG_SnapFrame * f;
  if (out_count == NULL) {
    return GRDBG_ERR_INVALID;
  }
  GRDBG_Result r = frame_at(d, frame, &f);
  if (r != GRDBG_OK) {
    return r;
  }
  *out_count = grcore_frame_scope_count(&f->frame);
  return GRDBG_OK;
}

static GRDBG_ScopeKind scope_kind(GRCORE_ScopeKind kind) {
  switch (kind) {
    case GRCORE_SCOPE_CLOSURE:
      return GRDBG_SCOPE_CLOSURE;
    case GRCORE_SCOPE_GLOBAL:
      return GRDBG_SCOPE_GLOBAL;
    case GRCORE_SCOPE_LOCAL:
      break;
  }
  return GRDBG_SCOPE_LOCAL;
}

GRDBG_Result grdbg_debugger_scope(GRDBG_Debugger * d, size_t frame,
    size_t scope, GRDBG_Scope * out) {
  GRDBG_SnapFrame * f;
  if (out == NULL) {
    return GRDBG_ERR_INVALID;
  }
  GRDBG_Result r = frame_at(d, frame, &f);
  if (r != GRDBG_OK) {
    return r;
  }
  GRCORE_ScopeInfo info;
  if (grcore_frame_scope(&f->frame, scope, &info) != GRCORE_OK) {
    return GRDBG_ERR_INVALID;
  }
  const char * name = info.name != NULL ? info.name : "";
  char * copy = grdbg_arena_string(d, name, strlen(name));
  if (copy == NULL) {
    return GRDBG_ERR_OOM;
  }
  out->kind = scope_kind(info.kind);
  out->name = copy;
  out->variable_count = info.variable_count;
  return GRDBG_OK;
}

/* The engine's text for a value, cut at VALUE_TEXT_MAX, in the arena. */
static GRDBG_Result value_text(GRDBG_Debugger * d, const GRCORE_AbstractFrame * f,
    const GRCORE_Variable * v, const char ** out) {
  char small[256];
  size_t length = 0;
  if (grcore_engine_inspect(d->context, f->engine, v->kind, v->value, small,
          sizeof small, &length) != GRCORE_OK) {
    return GRDBG_ERR_INVALID;
  }
  if (length < sizeof small) {
    char * copy = grdbg_arena_string(d, small, length);
    if (copy == NULL) {
      return GRDBG_ERR_OOM;
    }
    *out = copy;
    return GRDBG_OK;
  }
  /* Ask for no more than will be shown, and four bytes past it, so that the
   * cut can see whether it falls inside a UTF-8 sequence. */
  size_t shown = length < VALUE_TEXT_MAX ? length : VALUE_TEXT_MAX;
  size_t room = shown + 5;
  char * big = grdbg_alloc(d, room);
  if (big == NULL) {
    return GRDBG_ERR_OOM;
  }
  size_t again = 0;
  GRDBG_Result r = GRDBG_OK;
  if (grcore_engine_inspect(d->context, f->engine, v->kind, v->value, big,
          room, &again) != GRCORE_OK) {
    r = GRDBG_ERR_INVALID;
  } else {
    size_t have = again < room - 1 ? again : room - 1;
    size_t keep = have < shown ? have : shown;
    bool cut = again > keep;
    if (cut) {
      while (keep > 0 && ((unsigned char)big[keep] & 0xC0u) == 0x80u) {
        keep--; /* not inside a sequence */
      }
    }
    static const char mark[] = "\xE2\x80\xA6"; /* an ellipsis says it was cut */
    char * copy = grdbg_arena_string(d, big, keep + (cut ? sizeof mark - 1 : 0));
    if (copy == NULL) {
      r = GRDBG_ERR_OOM;
    } else {
      if (cut) {
        memcpy(copy + keep, mark, sizeof mark - 1);
      }
      *out = copy;
    }
  }
  grdbg_free(d, big);
  return r;
}

static GRDBG_Result fill_variable(GRDBG_Debugger * d,
    const GRCORE_AbstractFrame * f, const GRCORE_Variable * v,
    GRDBG_Variable * out) {
  const char * name = v->name != NULL ? v->name : "";
  char * name_copy = grdbg_arena_string(d, name, strlen(name));
  if (name_copy == NULL) {
    return GRDBG_ERR_OOM;
  }
  const char * text;
  GRDBG_Result r = value_text(d, f, v, &text);
  if (r != GRDBG_OK) {
    return r;
  }
  out->name = name_copy;
  out->text = text;
  out->kind = v->kind == GRCORE_SLOT_VALUE ? GRDBG_VALUE_ENGINE : GRDBG_VALUE_RAW;
  return GRDBG_OK;
}

GRDBG_Result grdbg_debugger_variable(GRDBG_Debugger * d, size_t frame,
    size_t scope, size_t index, GRDBG_Variable * out) {
  GRDBG_SnapFrame * f;
  if (out == NULL) {
    return GRDBG_ERR_INVALID;
  }
  GRDBG_Result r = frame_at(d, frame, &f);
  if (r != GRDBG_OK) {
    return r;
  }
  GRCORE_Variable v;
  if (grcore_frame_variable(&f->frame, scope, index, &v) != GRCORE_OK) {
    return GRDBG_ERR_INVALID;
  }
  return fill_variable(d, &f->frame, &v, out);
}

GRDBG_Result grdbg_debugger_find_variable(GRDBG_Debugger * d, size_t frame,
    const char * name, bool * out_found, GRDBG_Variable * out) {
  GRDBG_SnapFrame * f;
  if (name == NULL || out_found == NULL) {
    return GRDBG_ERR_INVALID;
  }
  GRDBG_Result r = frame_at(d, frame, &f);
  if (r != GRDBG_OK) {
    return r;
  }
  size_t scopes = grcore_frame_scope_count(&f->frame);
  for (size_t s = 0; s < scopes; s++) {
    GRCORE_ScopeInfo info;
    if (grcore_frame_scope(&f->frame, s, &info) != GRCORE_OK) {
      continue;
    }
    for (size_t i = 0; i < info.variable_count; i++) {
      GRCORE_Variable v;
      if (grcore_frame_variable(&f->frame, s, i, &v) != GRCORE_OK ||
          v.name == NULL || strcmp(v.name, name) != 0) {
        continue;
      }
      if (out != NULL) {
        r = fill_variable(d, &f->frame, &v, out);
        if (r != GRDBG_OK) {
          return r;
        }
      }
      *out_found = true;
      return GRDBG_OK;
    }
  }
  *out_found = false;
  return GRDBG_OK;
}

GRDBG_Result grdbg_debugger_memory_count(GRDBG_Debugger * d, size_t frame,
    size_t * out_count) {
  GRDBG_SnapFrame *snapshot;
  if (out_count == NULL) {
    return GRDBG_ERR_INVALID;
  }
  GRDBG_Result result = frame_at(d, frame, &snapshot);
  if (result != GRDBG_OK) {
    return result;
  }
  *out_count = grcore_frame_memory_count(&snapshot->frame);
  return GRDBG_OK;
}
GRDBG_Result grdbg_debugger_memory(GRDBG_Debugger * d, size_t frame,
    size_t index, GRDBG_Memory * out_memory) {
  GRDBG_SnapFrame *snapshot;
  if (out_memory == NULL) {
    return GRDBG_ERR_INVALID;
  }
  GRDBG_Result result = frame_at(d, frame, &snapshot);
  if (result != GRDBG_OK) {
    return result;
  }
  GRCORE_MemoryInfo info;
  GRCORE_Result memory_result = grcore_frame_memory(&snapshot->frame, index,
      &info);
  if (memory_result == GRCORE_ERR_OOM) {
    return GRDBG_ERR_OOM;
  }
  if (memory_result == GRCORE_ERR_LIMIT) {
    return GRDBG_ERR_LIMIT;
  }
  if (memory_result != GRCORE_OK) {
    return GRDBG_ERR_INVALID;
  }
  out_memory->name = info.name != NULL ? info.name : "";
  out_memory->size_bytes = info.size_bytes;
  return GRDBG_OK;
}
GRDBG_Result grdbg_debugger_read_memory(GRDBG_Debugger * d, size_t frame,
    size_t index, uint64_t offset, void * buffer, size_t size) {
  GRDBG_SnapFrame *snapshot;
  if (size > 0 && buffer == NULL) {
    return GRDBG_ERR_INVALID;
  }
  GRDBG_Result result = frame_at(d, frame, &snapshot);
  if (result != GRDBG_OK) {
    return result;
  }
  GRCORE_Result memory_result = grcore_frame_memory_read(&snapshot->frame,
      index, offset, buffer, size);
  if (memory_result == GRCORE_ERR_OOM) {
    return GRDBG_ERR_OOM;
  }
  if (memory_result == GRCORE_ERR_LIMIT) {
    return GRDBG_ERR_LIMIT;
  }
  return memory_result == GRCORE_OK ? GRDBG_OK : GRDBG_ERR_INVALID;
}
