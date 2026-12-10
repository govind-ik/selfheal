# selfheal

**selfheal turns a one-line idea into a running web app, then fixes it until its checks pass.**

You type *"expense tracker with categories"*. A model writes a small FastAPI app plus three
HTTP checks. A C++ platform runs the app inside a resource-limited sandbox, checks it, and when
something fails it sends the code, the failing check and the app's own error log back to the
model for a fix, up to 4 attempts. When every check passes, the app is live in a preview pane.

Everything you build on top of the model is C++20: sandbox, agent loop, HTTP server, preview
proxy. The only Python is the generated apps, which run inside the sandboxes.

## Why this project

Emergent listed six hard problems between an idea and a working business. selfheal is a
very small app builder; this is where it touches each one (security only partly):

| Problem | Where selfheal hits it |
| --- | --- |
| Agent building | Model turns a prompt into a running app |
| Agent harness | Generate → run → test → read logs → patch loop with retry limits and stopping rules |
| Evals | Each run records attempts, tokens, cold start and total time |
| Compute | C++ sandbox manager: fork/exec, rlimits, port pool, LRU eviction, idle reaper |
| Shipping | Generated code is tested automatically before anyone sees it |
| Security and scale | Partly: clean env, resource limits, rate limits, bounded queue. Separate unprivileged user only in Docker/local runs; no namespaces or seccomp |

## Architecture

```
Browser ──► C++ server (cpp-httplib)
              ├── POST /api/runs ──► bounded queue ──► 2 worker threads (Agent)
              │                                        ├── LLM client (libcurl → Gemini)
              │                                        └── Sandbox manager ──► python app.py (own port, own user, rlimits)
              ├── GET /api/runs/<id>?after=N  (UI polls the event log)
              └── /preview/<id>/*  ──► reverse proxy ──► 127.0.0.1:<app port>
```

One build, end to end:

1. `POST /api/runs` creates a run, queues it, returns its id at once (HTTP 202).
2. A worker asks the model for `{"code": ..., "checks": [...]}` under a strict contract
   (one file, FastAPI, `$PORT`, relative URLs, sqlite in the working directory).
3. `app.py` is written to a fresh directory per attempt (fresh database every time).
4. The sandbox manager forks, applies limits, switches user, and execs the app on a free port.
5. The agent waits for `GET /` to return 200 (records cold start), then runs the checks.
6. On failure it sends code + failed checks + last 60 log lines back for a fix. The checks are
   **frozen after the first reply**, so a fix cannot pass by weakening its own tests.
7. On success the app is live at `/preview/<id>/`; the proxy injects `<base href>` so the app's
   relative URLs work under the prefix.
8. Idle apps are killed after 10 minutes; at most 3 apps live at once (least recently used goes first).

## Sandbox: what it does and does not do

| Does | How |
| --- | --- |
| Separate process, killable as a group | `fork` + `execve`, `setpgid`, `kill(-pgid, SIGKILL)`, `waitpid` reaping |
| CPU limit | `RLIMIT_CPU` soft (SIGXCPU) + hard (SIGKILL 1 s later) |
| Memory limit | `RLIMIT_AS` 1 GB, `MALLOC_ARENA_MAX=2` so threads don't burn virtual memory |
| File size limit | `RLIMIT_FSIZE` 50 MB |
| Fork-bomb limit | `RLIMIT_NPROC` for the dedicated `sandbox` user (Docker/local only, off on Render) |
| No secrets | clean environment: the app never sees the API key |
| Not root | `setgroups` / `setgid` / `setuid` to `sandbox` before exec (Docker/local only, off on Render) |
| Hang protection | wall-clock health timeout (the CPU limit cannot catch a sleeping app) |

**Not done (known gaps):**
- No network, filesystem or PID namespaces and no seccomp: an app can make outbound calls
  and read world-readable files. Production would use namespaces + seccomp, gVisor or Firecracker.
- On the Render deploy apps run as the server's user (see BUILD_LOG), so no separate user
  and no RLIMIT_NPROC there.
- RLIMIT_NPROC counts every process of a user, so even with the `sandbox` user it caps all
  apps together, not each one. cgroups (pids.max) would give a per-app limit.
- An app can call setsid() and leave its process group, so kill(-pgid) would miss it.
- Apps must use relative URLs; one that calls fetch("/x") bypasses <base href> and breaks in preview.

## Run it locally (Linux / WSL)

```bash
sudo apt install -y build-essential cmake libcurl4-openssl-dev python3 python3-venv
python3 -m venv .venv-apps && .venv-apps/bin/pip install fastapi uvicorn   # inside the repo folder

cmake -S . -B build && cmake --build build -j
cp .env.example .env   # add GEMINI_API_KEY and GEMINI_MODEL

./build/selfheal llm "say hi"              # one model call
./build/selfheal build "todo list app"     # one build in the terminal
./build/selfheal serve                     # UI at http://localhost:8080
```

No API key? `SELFHEAL_LLM=mock ./build/selfheal serve` uses a scripted model that writes a
buggy todo app and then fixes it, so the whole loop can be seen offline.

Sandbox tests: `./build/sandbox_test test_apps/infinite_loop 10` (also `memory_hog`, `crash`,
`sleeper`, `hello`).

## Deploy

The `Dockerfile` builds the C++ binary, installs Python + FastAPI for the apps, and creates the
`sandbox` user. Any Docker host works (Render, Railway, Fly.io); set `GEMINI_API_KEY` and
`GEMINI_MODEL` as environment variables there.

## Limits on the public demo

15 builds per IP per hour, 8 queued builds, 2 builds at a time, 3 live apps, 10-minute idle stop.

## Files

| Path | What |
| --- | --- |
| `src/sandbox/` | Sandbox manager (all the Linux process work) |
| `src/agent/agent.cpp` | The heal loop and the prompts |
| `src/agent/llm_client.cpp` | Gemini over libcurl, retries, token counts; scripted mock |
| `src/store/` | In-memory runs and their event logs |
| `src/server/` | HTTP API, worker threads, preview proxy |
| `web/index.html` | The whole UI (no framework) |
| `tools/sandbox_test.cpp` + `test_apps/` | Sandbox tests against misbehaving apps |
| `DECISIONS.md`, `BUILD_LOG.md` | Why things are the way they are, and what broke |

## Results (live deployment on Render free tier, 10 Dec 2026)

Model chain: gemini-3.7-flash → 3.6-flash → 3.5-flash → 2.5-flash → flash-lite-latest → flash-latest

| App | Result | Attempts | Tokens | Cold start (ms) | Total (s) |
| --- | --- | --- | --- | --- | --- |
| Todo list with due dates and a filter for overdue items | first try | 1 | 2792 | 2423 | 9 |
| Expense tracker with categories and a monthly total | first try | 1 | 2154 | 2852 | 8 |
| URL shortener that counts clicks | healed (attempt 2) | 2 | 6533 | 2837 | 25 |
| Guestbook where visitors leave a name and a message | first try | 1 | 1937 | 2623 | 12 |
| Habit tracker with a daily streak counter | first try | 1 | 2812 | 2693 | 20 |

**5/5 live: 4 on the first try, 1 healed by the repair loop, 0 failed.** Average cold start 2.7 s.

Earlier runs the same day found two platform bugs (an eviction that could block forever,
and killed apps surviving on Render and answering on reused ports); both are in BUILD_LOG.md.
One run of 5 prompts is a small sample: it shows the loop works end to end, not a success rate.
