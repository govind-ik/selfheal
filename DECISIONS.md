# Decisions

Each entry: what we chose, what else we considered, and why.

## Platform in C++, generated apps in Python
- Considered: everything in Python; generated apps in C++.
- Chose: C++20 platform (sandbox, agent loop, server, proxy), Python apps.
- Why: the hard part of an app builder is running untrusted code safely and fast, which is
  systems work. Models write small Python web apps far more reliably than C++ ones, and Python
  needs no compile step inside the fix loop.

## fork + execve, not posix_spawn or system()
- Why: the child must call setrlimit, setpgid, setuid and chdir between fork and exec.
  posix_spawn cannot set resource limits or switch user. system() goes through a shell.
- Rule: everything the child needs (argv, envp, paths) is built before fork; the child only
  makes async-signal-safe calls, because the server is multithreaded.

## Kill the process group, not the pid
- Why: an app can start its own subprocesses. setpgid(0,0) in the child + kill(-pgid, SIGKILL)
  reaches all of them. waitpid afterwards so no zombies are left.

## CPU limit soft < hard
- Soft limit sends SIGXCPU (a clear verdict for the model), hard limit 1 s later sends SIGKILL
  in case the app catches SIGXCPU.

## Wall-clock timeout in addition to the CPU limit
- Why: an app that sleeps or blocks uses no CPU, so RLIMIT_CPU never fires (test_apps/sleeper).

## RLIMIT_NPROC only with a dedicated sandbox user
- Why: RLIMIT_NPROC counts every process and thread of the whole user. On a developer laptop it
  breaks unrelated programs; with a dedicated `sandbox` user it caps all sandboxed apps together (not each one).

## MALLOC_ARENA_MAX=2 in the app environment
- Why: glibc reserves ~64 MB of virtual memory per thread arena; a threaded FastAPI app could
  hit RLIMIT_AS (virtual memory) while using little real memory.

## Clean environment for apps
- Why: apps get only PORT, PATH, HOME and two Python settings, so they never see GEMINI_API_KEY.

## Custom agent loop, no framework
- Why: the retry, context and stopping logic is the product. ~300 lines we own and can change
  live, instead of a framework hiding them.

## Checks are written by the model once, then frozen
- Why: if each fix could rewrite its checks, the cheapest "fix" is a weaker test.
- Known weakness: the same model writes the code and the checks.

## Fresh directory (and database) per attempt
- Why: checks assume an empty database; leftover rows from a failed attempt would make
  a correct fix fail (or a wrong one pass).

## What goes back to the model on failure
- The current code, the failed checks with actual status/body, and the last 60 lines of the
  app's own stdout/stderr (usually the Python traceback). Enough to find the root cause,
  small enough to stay cheap.

## Queue + worker threads
- Why: a build takes 10-60 s of model time. HTTP threads return 202 immediately; 2 workers
  run builds; a full queue returns 429 instead of piling up.

## Polling instead of SSE
- Why: simpler and robust behind hosting proxies. The event log is append-only, so the UI asks
  "events after N" every second.

## Reverse proxy with <base href> injection
- Why: generated apps listen only on 127.0.0.1 inside the server; the proxy is the only way in.
  Apps must use relative URLs; the injected <base href="/preview/<id>/"> makes them resolve.

## Gemini via libcurl, key in a header
- Why: the key in x-goog-api-key never appears in URLs or logs. One curl handle per request
  because handles must not be shared between threads. Retry and fallback rules: see "Model fallback list" below.

## LlmClient interface + scripted mock
- Why: the heal loop can be tested end to end without an API key (SELFHEAL_LLM=mock writes a
  buggy todo app, then the fix).

## Model fallback list, and which errors are worth retrying
- 503 (provider overloaded): may clear in seconds, so 2 short retries, then the next model.
- 429 per-minute: one short wait is reasonable. 429 per-day: never retry, it cannot clear
  soon and every retry spends quota. Go to the next model.
- 404: this key cannot use that model; next model.
- 400/401/403: bad key or bad request; every model would fail the same way, so stop.
