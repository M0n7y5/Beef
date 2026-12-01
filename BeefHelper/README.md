# BeefHelper

BeefHelper is BeefBuild kept running. It loads one workspace for one configuration and platform, builds it on request,
and keeps the compiler's state between builds, so a build after a one-line change compiles that change instead of the
whole workspace. It has no resolve compiler: completion, go to definition and classification are not served yet.

It is built beside BeefBuild into `IDE/dist` (`bin/build.sh`) and must run from there: the compiler it drives, `corlib`
and the runtime libraries come from that install, as for BeefBuild. Linux only (a Unix domain socket).

## Starting and finding a helper

```
BeefHelper -workspace=<path> [-config=Debug] [-platform=Linux64] [-idle=1800] [-maxmem=8192] [-socket=<path>]
```

- A client starts the helper detached from itself (`setsid BeefHelper ... </dev/null >log 2>&1 &`), so the helper
  outlives the client. Once it listens it prints `BeefHelper ready <socket path>` to its standard output. When it
  ends it prints `BeefHelper ended: <reason>` there. Everything else goes to the clients.
- The socket is `$XDG_RUNTIME_DIR/beefhelper/<name>-<config>-<platform>-<hash>.sock` (`/tmp/beefhelper-<uid>/` without
  `XDG_RUNTIME_DIR`). `<name>` is the workspace folder's name, at most 24 characters, with characters other than
  letters, digits, `.` and `_` replaced by `-`. `<hash>` is the first 16 upper-case hex digits of the MD5 of
  `<workspace>\n<config>\n<platform>`, the workspace as an absolute path without a trailing `/`.
  `BeefHelper -socketpath -workspace=<path> -config=<config>` prints it, so a client need not compute it.
- A client connects to that path. When nothing listens (no file, or connection refused) it starts a helper and
  connects again until the socket answers.
- One helper serves one socket. A second helper for the same workspace, configuration and platform finds the lock file
  beside the socket taken, prints `BeefHelper: another helper serves <path>` to its standard error and exits with 3.
  A socket left by a helper that crashed has no lock behind it: the next helper replaces it.
- Nothing stops a cold BeefBuild from building the same `build/` folder. The helper notices at its next build
  (a `Compiler cache invalid` line), drops its compiler state and builds the whole workspace again. Clients should
  not run both on one folder at once, and should use one of them for a configuration rather than both in turn.

## Protocol

Lines of UTF-8 text ending in `\n`, both ways. Lines the helper writes that start with `@@ ` are the protocol's.
Every other line is the build's output.

On connect the helper sends one line:

```
@@ beefhelper protocol=1 version=0.43.6 built=<seconds since 1970, UTC> pid=<pid> config=<config> platform=<platform> workspace=<path>
```

`protocol` changes when this contract changes. `built` is the helper executable's modification time: a client that
wants the helper built with its own BeefBuild compares it with the `BeefHelper` beside that BeefBuild and, when they
differ, sends `quit` and starts the right one. `workspace` is last and runs to the end of the line.

Requests, one per line:

| Request | Reply |
|---|---|
| `build` | The build's output, then `@@ end exit=<0 or 1> errors=<n> warnings=<n> ms=<n>` |
| `cancel` | `@@ cancel sent` while a build runs (its own reply then ends with `@@ end exit=1 ...`), else `@@ cancel idle` |
| `status` | `@@ status state=<idle or building> queued=<n> builds=<n> clients=<n> rss=<kB> idle=<s>` |
| `quit` | `@@ bye quit` to every client, then the helper ends |
| `open`, `complete`, `goto`, `classify` | `@@ error unsupported <request>` (reserved for the resolve compiler) |
| anything else | `@@ error unknown <request>` |

- `build` builds the whole workspace, as `BeefBuild -workspace=<path> -config=<config>` does. Its output is BeefBuild's
  own, line for line: `ERROR: <text> at line L:C in <file>` with the source line and `^` marks after it,
  `while specializing`, `WARNING(N): ...`, `Errors: N. Warnings: M.`, `ERROR-SOFT: ...`, the timing lines. The
  compiler's messages arrive when the compile ends rather than as it runs: a compile that takes a second pass takes
  back the first pass's messages, so the helper holds them until it knows which stand.
- `errors` and `warnings` in the end line are the counts of `Errors: N. Warnings: M.` when the compiler printed it,
  else the number of `ERROR:` and `WARNING` lines (a file that could not be read, a link failure). `exit` is 1 when
  the build failed or was cancelled, as BeefBuild's exit code.
- `status` and `cancel` are answered at once, also during a build. Other requests wait their turn: builds from several
  clients run one after the other, in the order they arrived, and a `quit` sent during a build ends the helper after
  that build. SIGTERM cancels the build instead.
- A build that the compiler refused to start ends with `@@ end exit=1`.
- A client that disconnects during its build does not cancel it. The build runs to its end and its output is dropped,
  so the next build starts from that state. A client that wants it stopped sends `cancel` first.

## What a build picks up

Before each build the helper compares the workspace with what it saw at its last build:

- a source file whose text changed is compiled again, incrementally, when only bodies and members changed,
- a new or deleted Beef source file, or a changed `BeefSpace.toml` or `BeefProj.toml`, ends the helper instead of
  building (`@@ bye restart <path> added`, `@@ bye restart <path> removed`, `@@ bye restart <path> changed`),
- a source file whose declaration lines changed ends the helper the same way (`@@ bye restart <path> declarations
  changed`): a line that declares a type (`class`, `struct`, `enum`, `interface`, `extension`, `typealias`,
  `delegate`, `function`) or carries an attribute (starts with `[`),
- a build after which the compiler's list of type declarations differs from the one before ends the helper after the
  build (`@@ bye restart type declarations changed`, with no `@@ end` when the build succeeded).

The compiler's incremental build is not trusted after declarations come, go or change their attributes: it can keep
generic code built for the old size of a type that comptime sizes from the declarations, and the program it links then
crashes. A new helper builds as a fresh BeefBuild does, reusing the objects whose code did not change, in about the time
of a cold BeefBuild. The client starts it and sends `build` again.

## When the helper ends

It sends `@@ bye <reason>` to every connected client, removes its socket and exits with 0:

| Reason | When |
|---|---|
| `quit` | a client asked |
| `idle` | no request for `-idle` seconds (default 1800) |
| `memory` | its resident size passed `-maxmem` megabytes (default 8192) after a build |
| `restart <path> ...` | a source came, went or changed its declarations, or a workspace or project file changed (above) |
| `terminate`, `interrupt` | SIGTERM, SIGINT (a build in progress is cancelled first) |

A client that receives `@@ bye` instead of the `@@ end` of its build starts a new helper and builds again. A client
that receives `@@ end` and then `@@ bye` has its build's result, and starts a new helper for the next one.

## Trying it by hand

```
BeefHelper -connect [-workspace=<path>] [-config=<config>] [-wait=<seconds>] <request>...
```

sends each request in turn and prints the replies. Its exit code is the last build's, 2 when no helper answered within
`-wait`, 4 when the helper ended.

`BeefHelper/test/test_helper.sh` builds a small workspace in a temporary folder and checks the above.
