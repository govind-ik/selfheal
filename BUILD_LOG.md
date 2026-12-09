# Build log

What broke while building, and how it was fixed. Newest first.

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
