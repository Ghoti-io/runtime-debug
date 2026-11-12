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
 * The limits (the debugger's only configuration, AD-13) and the result mapping
 * from runtime-core.
 */

#include <ghoti.io/runtime-debug/macros.h>

#include "model_internal.h"

#define GRDBG_DEFAULT_HEADER_BYTES 1024u
#define GRDBG_DEFAULT_MESSAGE_BYTES (4u * 1024u * 1024u)
#define GRDBG_DEFAULT_JSON_DEPTH 64u
#define GRDBG_DEFAULT_BREAKPOINTS 1024u
#define GRDBG_DEFAULT_FRAMES 1000u
#define GRDBG_DEFAULT_VARIABLES 1000u

void grdbg_limits_default(GRDBG_Limits * limits) {
  if (limits == NULL) {
    return;
  }
  limits->max_header_bytes = GRDBG_DEFAULT_HEADER_BYTES;
  limits->max_message_bytes = GRDBG_DEFAULT_MESSAGE_BYTES;
  limits->max_json_depth = GRDBG_DEFAULT_JSON_DEPTH;
  limits->max_breakpoints = GRDBG_DEFAULT_BREAKPOINTS;
  limits->max_frames = GRDBG_DEFAULT_FRAMES;
  limits->max_variables = GRDBG_DEFAULT_VARIABLES;
}

/* Sane bounds. A header block must hold "Content-Length: N" and its terminator,
 * and a message so large that header and body cannot be added without wrapping
 * (or held in memory at all) is not a cap, it is the absence of one. */
#define GRDBG_HEADER_FLOOR 32u
#define GRDBG_HEADER_CEILING (64u * 1024u)
#define GRDBG_MESSAGE_CEILING (1u << 30)
#define GRDBG_JSON_DEPTH_CEILING 512u

static size_t clamp(size_t value, size_t low, size_t high) {
  return value < low ? low : value > high ? high : value;
}

void grdbg_limits_resolve(const GRDBG_Limits * in, GRDBG_Limits * out) {
  grdbg_limits_default(out);
  if (in == NULL) {
    return;
  }
  if (in->max_header_bytes != 0) {
    out->max_header_bytes = in->max_header_bytes;
  }
  if (in->max_message_bytes != 0) {
    out->max_message_bytes = in->max_message_bytes;
  }
  out->max_header_bytes = clamp(
      out->max_header_bytes, GRDBG_HEADER_FLOOR, GRDBG_HEADER_CEILING);
  out->max_message_bytes = clamp(out->max_message_bytes, 1, GRDBG_MESSAGE_CEILING);
  if (in->max_json_depth != 0) {
    out->max_json_depth = in->max_json_depth;
  }
  /* The JSON parser recurses, one native frame per level of nesting, so a depth
   * a host asks for is held to what the stack can take and not to a figure a
   * peer could use to overflow it. */
  out->max_json_depth = clamp(out->max_json_depth, 1, GRDBG_JSON_DEPTH_CEILING);
  if (in->max_breakpoints != 0) {
    out->max_breakpoints = in->max_breakpoints;
  }
  if (in->max_frames != 0) {
    out->max_frames = in->max_frames;
  }
  if (in->max_variables != 0) {
    out->max_variables = in->max_variables;
  }
}

GRDBG_Result grdbg_from_core(GRCORE_Result result) {
  switch (result) {
    case GRCORE_OK:
      return GRDBG_OK;
    case GRCORE_ERR_IO:
      return GRDBG_ERR_IO;
    case GRCORE_ERR_FORMAT:
      return GRDBG_ERR_FORMAT;
    case GRCORE_ERR_UNSUPPORTED:
      return GRDBG_ERR_UNSUPPORTED;
    case GRCORE_ERR_LIMIT:
      return GRDBG_ERR_LIMIT;
    case GRCORE_ERR_CORRUPT:
      return GRDBG_ERR_CORRUPT;
    case GRCORE_ERR_OOM:
      return GRDBG_ERR_OOM;
    case GRCORE_ERR_INVALID:
      return GRDBG_ERR_INVALID;
    default:
      /* ERR_GUEST is the guest's, not the debugger's, and cannot come from a
       * call the debugger makes. */
      return GRDBG_ERR_INTERNAL;
  }
}
