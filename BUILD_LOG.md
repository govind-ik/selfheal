# Build log

What broke while building, and how it was fixed. Newest first.

## 2026-12-10 (night)
- **Stopped apps kept running on Render and answered on reused ports.** The eval showed a
  1 ms "cold start", impossible for a fresh Python app: the port was still served by an
  old app. Stopping an app on Render did not kill processes owned by the separate `sandbox`
  user (the errno was not captured; running apps as the server's user made the problem
  go away, which points to a permission limit on that host).
  Fix: on this host apps run as the server's user (SELFHEAL_SANDBOX_USER empty); the
  dedicated user stays on for Docker and local runs. Trade-off listed in README known gaps.
- **Builds 4 and 5 of the live eval hung until the eval timed out.** Both started when 3
  apps were already live, so the oldest had to be evicted. Eviction did kill(-pgid) and
  then a blocking waitpid(pid, 0) while holding the sandbox manager's mutex: if the
  process did not die, that call never returned and every worker froze behind the lock.
  Fix: killAndReap() logs a failed kill (with errno), falls back to the single pid, and
  waits at most 2 s with WNOHANG polling. Spawns and stops are now logged so the hosting
  logs show what happened.

## 2026-12-10 (evening, after deploying)
- **First eval on the live URL: 0/5 apps, 0 tokens.** Two different failures:
  `gemini-flash-latest` returned HTTP 503 ("high demand"), and the free tier allows only
  20 requests per day per model, which our own testing had used up (HTTP 429).
  Our retries made it worse: each failed build retried 3 times, burning 4 requests.
  Fix: GEMINI_MODEL now takes an ordered list of models. 503 gets two short retries, then
  the next model; a daily-quota 429 is never retried (it only wastes quota), it goes
  straight to the next model; 404 (model not available to this key) also moves on.
  Each model has its own free quota, so the list multiplies capacity.
  The timeline now shows which model answered.

## 2026-12-10
- **Mock model only healed the first build.** The scripted client used one shared counter,
  so the second build got the "fix" reply (no checks) on its first call and failed.
  Fix: the mock now picks its reply by prompt type (build vs fix), not by call count.
- **Apps survived Ctrl+C of the server.** They run in their own process groups, so the
  terminal's SIGINT never reached them. Fix: block SIGINT/SIGTERM in all threads, a signal
  thread calls killAll(). The blocked mask is inherited across fork+exec, so the child now
  clears it with sigprocmask before exec.

## 2026-12-09
- **Infinite-loop app was reported as SIGKILL, not SIGXCPU.** With soft == hard CPU limit the
  kernel goes straight to SIGKILL. Fix: hard = soft + 1 s.
- **RLIMIT_NPROC would break on a laptop.** It counts all processes of the user, not of the
  sandbox. Decision: only set it when apps run as the dedicated `sandbox` user (Docker).
- **pip could not reach PyPI in WSL.** A campus proxy (172.31.2.4:8080) was still set in the
  environment while on a mobile hotspot. Fix: unset the proxy variables.
- **Windows + fork.** fork/setrlimit are Linux-only; development moved to WSL2 (Debian).
