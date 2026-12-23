# Ghoti.io Runtime-debug

A debugger for the Ghoti.io language engines. Set a breakpoint in a script, step
through it, and look at its variables, from your own C program or from an editor
such as VS Code.

**Just want to debug a script?** The `tang` command of
[Lang-tang](https://github.com/Ghoti-io/lang-tang) has this library built in:
`tang --dap` speaks the protocol editors use. This library is for people who
want debugging in their own program, or in a language of their own.

It is written in C17, works from C++, and is part of the
[Ghoti.io suite](https://github.com/Ghoti-io/suite).

**Contents:** [A first look](#a-first-look) · [Get it](#get-it) · [What's in the box](#whats-in-the-box) · [Connect an editor](#connect-an-editor) · [How it fits with the other runtime libraries](#how-it-fits-with-the-other-runtime-libraries) · [Good to know](#good-to-know) · [Learn more](#learn-more) · [Platforms](#platforms-and-status) · [Working on Runtime-debug](#working-on-runtime-debug)

## A first look

This program, `show.c`, runs a five-line Lang-tang script with a breakpoint on
its third line, and prints the script's variables at every stop:

```c
#include <ghoti.io/lang-tang/compile.h>
#include <ghoti.io/lang-tang/execution.h>
#include <ghoti.io/lang-tang/lang-tang.h>
#include <ghoti.io/runtime-core/runtime-core.h>
#include <ghoti.io/runtime-debug/runtime-debug.h>
#include <ghoti.io/runtime-heap/runtime-heap.h>
#include <stdio.h>

static const char * source =
    "total = 0;\n"
    "for (n : [5, 7]) {\n"
    "  total = total + n;\n"
    "}\n"
    "print(total);\n";

// Prints where the script stopped, and its variables.
static void show_stop(GRDBG_Debugger * debugger) {
  GRDBG_Frame frame;
  GRDBG_Scope scope;
  size_t scopes = 0;
  if (grdbg_debugger_frame(debugger, 0, &frame) != GRDBG_OK
      || grdbg_debugger_scope_count(debugger, 0, &scopes) != GRDBG_OK) {
    return;
  }
  printf("stopped at %s:%d\n", frame.file, frame.line);
  for (size_t s = 0; s < scopes; s++) {
    if (grdbg_debugger_scope(debugger, 0, s, &scope) != GRDBG_OK) {
      return;
    }
    for (size_t v = 0; v < scope.variable_count; v++) {
      GRDBG_Variable variable;
      if (grdbg_debugger_variable(debugger, 0, s, v, &variable) == GRDBG_OK) {
        printf("  %s = %s\n", variable.name, variable.text);
      }
    }
  }
}

int main(void) {
  GLTANG_Tree * tree = NULL;
  GLTANG_Program * program = NULL;
  GRCORE_Group * group = NULL;
  GRCORE_Context * context = NULL;
  GRHEAP_Heap * heap = NULL;
  GLTANG_Execution * execution = NULL;
  GRDBG_Debugger * debugger = NULL;
  GRCORE_Outcome outcome;
  int status = 1;

  // Get a Lang-tang script ready to run.
  if (gltang_parse(source, GLTANG_PARSE_SCRIPT, NULL, &tree) != GLTANG_OK
      || gltang_compile(tree, "sum.tang", NULL, &program) != GLTANG_OK
      || grcore_group_create(NULL, NULL, &group) != GRCORE_OK
      || grcore_context_create(group, NULL, &context) != GRCORE_OK
      || grheap_heap_create(context, NULL, &heap) != GRHEAP_OK
      || gltang_execution_create(context, program, &execution) != GLTANG_OK
      || gltang_execution_set_statement_polls(execution, true) != GLTANG_OK) {
    fprintf(stderr, "could not set up the script\n");
    goto done;
  }

  // Attach a debugger, with a breakpoint on line 3.
  int line = 3;
  uint64_t breakpoint;
  if (grdbg_debugger_attach(context, NULL, &debugger) != GRDBG_OK
      || grdbg_debugger_set_breakpoints(debugger, "sum.tang", &line, 1,
             &breakpoint) != GRDBG_OK) {
    fprintf(stderr, "could not set up the debugger\n");
    goto done;
  }

  // Each stop is an ordinary pause.
  GRCORE_Result result =
      grcore_run(context, gltang_execution_entry, execution, &outcome);
  while (result == GRCORE_OK && outcome == GRCORE_OUTCOME_PAUSED) {
    show_stop(debugger);
    grdbg_debugger_continue(debugger);
    result = grcore_resume(context, &outcome);
  }
  if (result == GRCORE_OK) {
    printf("finished\n");
    status = 0;
  }

done:
  if (context) {
    grcore_context_destroy(context);  // Destroys the debugger too.
  }
  if (group) {
    grcore_group_destroy(group);
  }
  gltang_program_release(program);
  gltang_tree_destroy(tree);
  return status;
}
```

It prints:

```
stopped at sum.tang:3
  total = 0
  n = 5
stopped at sum.tang:3
  total = 5
  n = 7
finished
```

To step instead of running to the next breakpoint, call `grdbg_debugger_step()`
in place of `grdbg_debugger_continue()`.

## Get it

Runtime-debug comes with the Ghoti.io suite. Follow the
[suite's instructions](https://github.com/Ghoti-io/suite) to build and install
the libraries, then compile your program with:

```bash
cc -o show show.c $(pkg-config --cflags --libs ghoti.io-runtime-debug-0 ghoti.io-lang-tang-0)
```

The suite's "Use a library in your program" section covers the setup this
command needs.

`ghoti.io-lang-tang-0` is there for the script. Runtime-debug itself does not
need it.

## What's in the box

`<ghoti.io/runtime-debug/runtime-debug.h>` includes everything.

| I want to... | Header | Start with |
| --- | --- | --- |
| Set breakpoints, step, and read frames and variables | [`model.h`](include/ghoti.io/runtime-debug/model.h) | `grdbg_debugger_attach()` |
| Let an editor do those things | [`dap.h`](include/ghoti.io/runtime-debug/dap.h) | `grdbg_dap_create()` |
| Connect the two ends | [`transport.h`](include/ghoti.io/runtime-debug/transport.h) | `grdbg_transport_create_fd()` |
| Limit what a client can send or ask for | [`limits.h`](include/ghoti.io/runtime-debug/limits.h) | `grdbg_limits_default()` |

## Connect an editor

Editors talk to debuggers in the Debug Adapter Protocol (DAP). Give the library
an open connection and it answers the editor. This is the heart of such a
program, for a `context` that is ready to run:

```c
#include <ghoti.io/runtime-core/runtime-core.h>
#include <ghoti.io/runtime-debug/runtime-debug.h>

// `connection` is a socket you accepted, or any open file descriptor.
GRCORE_Result debug_run(GRCORE_Context * context, GRCORE_EntryFn entry,
    void * state, int connection) {
  GRDBG_Debugger * debugger = NULL;
  GRDBG_Transport * transport = NULL;
  GRDBG_Dap * dap = NULL;
  GRDBG_ServeResult next = GRDBG_SERVE_RESUME;
  GRCORE_Outcome outcome;
  GRCORE_Result result = GRCORE_ERR_INVALID;

  if (grdbg_debugger_attach(context, NULL, &debugger) != GRDBG_OK
      || grdbg_transport_create_fd(connection, connection, NULL, &transport)
          != GRDBG_OK
      || grdbg_dap_create(debugger, transport, NULL, &dap) != GRDBG_OK) {
    goto done;
  }

  grdbg_dap_serve(dap, &next);  // Until the editor has set its breakpoints.
  result = grcore_run(context, entry, state, &outcome);
  while (result == GRCORE_OK && outcome == GRCORE_OUTCOME_PAUSED) {
    grdbg_dap_notify_stopped(dap);
    grdbg_dap_serve(dap, &next);  // Until the editor says to go on.
    if (next == GRDBG_SERVE_TERMINATE) {
      grcore_context_terminate(context);
    }
    result = grcore_resume(context, &outcome);
  }
  grdbg_dap_notify_finished(dap, result == GRCORE_OK ? 0 : 1);
  grdbg_dap_serve(dap, &next);  // Let the editor say goodbye.

done:
  grdbg_dap_destroy(dap);
  grdbg_transport_destroy(transport);
  return result;
}
```

[`examples/dap_session.c`](examples/dap_session.c) is a complete program with a
socket and a client. Your program should also check what `grdbg_dap_serve()`
returns, in case the connection breaks.

## How it fits with the other runtime libraries

| Library | What it adds to a language |
| --- | --- |
| [Runtime-core](https://github.com/Ghoti-io/runtime-core) | Limits, pausing, and the stack of calls a program is in. The other three need it. |
| [Runtime-heap](https://github.com/Ghoti-io/runtime-heap) | Memory for the program's values, with garbage collection |
| [Runtime-jit](https://github.com/Ghoti-io/runtime-jit) | Turning busy functions into machine code |
| **Runtime-debug** (this one) | Breakpoints, stepping and looking at variables |

The debugger does not know which language it is debugging. It asks Runtime-core
what is on the stack, and the engine tells Runtime-core where each call is and
what its variables are called.

## Good to know

- **It stops only where the engine checks in.** Lang-tang does that on every line
  only if you call `gltang_execution_set_statement_polls()`. Without it, a
  breakpoint on an ordinary line may never be reached.
- **File names must match exactly.** A breakpoint's file is compared byte for byte
  with the name the program was compiled under, `sum.tang` above.
- **A stop is a pause like any other.** If you also set a fuel limit, the program
  can pause for that too. `grdbg_debugger_stopped()` tells you which it was.
- **Text and numbers from a stop last until you resume.** Copy what you want to
  keep.
- **It never opens a connection.** You accept the socket, and you decide who may
  connect. Anyone who can reach it can control the program and read its variables.
- **Some things are not there:** conditional breakpoints, breakpoints on data,
  changing a variable, and working out expressions. Asking for the value of an
  expression looks up a variable by name.

## Learn more

[Design](documentation/design.md) covers breakpoints, stepping, the protocol, and
what a language engine must do to be debuggable. For the full reference, run
`make docs` and open `docs/html/index.html`.

## Platforms and status

Runtime-debug has not had its first release, so its API can still change.

| Platform | State |
| --- | --- |
| Linux on x86-64 | The main platform |
| Linux on arm64 | Tested |
| Windows on x86-64 | Built with MinGW and tested under Wine, not on a real Windows machine. `grdbg_transport_create_fd()` does not work there: supply your own `GRDBG_Transport`. |
| macOS | No test results |

## Working on Runtime-debug

Runtime-debug needs [CUtil](https://github.com/Ghoti-io/cutil) for the basics,
[Runtime-core](https://github.com/Ghoti-io/runtime-core) for the programs it
debugs, and [Text](https://github.com/Ghoti-io/text) for the JSON in the
protocol. The suite installs them for you. The tests also need
[GoogleTest](https://github.com/google/googletest), and the fuzzers need Clang.

From the directory that holds `suite/` and `libs/`, after a local install:

```bash
export PKG_CONFIG_PATH="$PWD/.local/share/pkgconfig"
make -C libs/runtime-debug test PREFIX="$PWD/.local"
```

| Command | What it does |
| --- | --- |
| `make test` | Runs the tests, the examples and the build checks |
| `make examples` | Builds and runs the examples |
| `make test-asan` | Runs the tests with memory and undefined-behavior checks |
| `make fuzz` | Feeds the protocol reader random input |
| `make bench` | Runs the benchmarks |
| `make help` | Lists everything else |

## License

LGPL-3.0-only. See [COPYING.LESSER](COPYING.LESSER) for the license, and
[COPYING](COPYING) for the GPL text it is written as additional permissions
on top of.

Contributions are not being accepted at this time; see
[CONTRIBUTING.md](CONTRIBUTING.md) for what is useful instead.
