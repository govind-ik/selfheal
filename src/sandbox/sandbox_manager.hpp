#pragma once

// SandboxManager: runs untrusted, AI-generated Python apps as separate Linux
// processes with resource limits, gives each its own port, and kills them.
//
// Isolation used here: separate process + process group, setrlimit (CPU,
// memory, file size, process count), optional separate unprivileged user,
// clean environment, own working directory.
// NOT used (known gap): network/filesystem namespaces, seccomp. See README.

#include <sys/types.h>

#include <chrono>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace selfheal {

struct SandboxLimits {
    unsigned long cpuSeconds = 60;                         // RLIMIT_CPU (CPU time, not wall time)
    unsigned long memoryBytes = 1024ul * 1024 * 1024;      // RLIMIT_AS (virtual memory)
    unsigned long maxFileBytes = 50ul * 1024 * 1024;       // RLIMIT_FSIZE
    unsigned long maxProcesses = 256;                      // RLIMIT_NPROC (only with a sandbox user)
};

struct SandboxConfig {
    std::string pythonPath;            // interpreter that runs app.py
    int firstPort = 20000;             // port pool start
    int portCount = 100;               // port pool size
    size_t maxLiveSandboxes = 3;       // least-recently-used one is evicted beyond this
    SandboxLimits limits;
    std::string sandboxUserName;       // empty = run as the current user
};

struct SandboxInfo {
    std::string sandboxId;
    pid_t pid = -1;                    // also the process-group id
    int port = 0;
    std::string workDir;
    std::string logPath;
    std::chrono::steady_clock::time_point startedAt;
    std::chrono::steady_clock::time_point lastUsedAt;
};

class SandboxManager {
public:
    explicit SandboxManager(SandboxConfig config);
    ~SandboxManager();

    SandboxManager(const SandboxManager&) = delete;
    SandboxManager& operator=(const SandboxManager&) = delete;

    // Starts `<python> app.py` inside workDir. Replaces any sandbox with the
    // same id. On failure returns nullopt and fills errorMessage.
    std::optional<SandboxInfo> spawn(const std::string& sandboxId,
                                     const std::string& workDir,
                                     std::string& errorMessage);

    // Kills the whole process group and reaps it. Safe to call twice.
    void kill(const std::string& sandboxId);

    // Non-blocking. If the process has exited, reaps it, frees its port and
    // returns a human-readable verdict ("exited with code 1", ...).
    std::optional<std::string> checkExited(const std::string& sandboxId);

    std::optional<SandboxInfo> find(const std::string& sandboxId);

    // Marks a sandbox as recently used (the preview proxy calls this).
    void touch(const std::string& sandboxId);

    // Kills sandboxes unused for longer than maxIdle; reaps exited ones.
    void cleanUp(std::chrono::seconds maxIdle);

    void killAll();

    size_t liveCount();

private:
    std::optional<int> takeFreePortLocked();
    void killLocked(const std::string& sandboxId);
    void evictLeastRecentlyUsedLocked();

    SandboxConfig config_;
    uid_t sandboxUid_ = 0;
    gid_t sandboxGid_ = 0;
    bool useSandboxUser_ = false;

    std::mutex mutex_;
    std::map<std::string, SandboxInfo> sandboxes_;
    std::set<int> portsInUse_;
};

// Turns a waitpid() status into a readable verdict.
std::string describeExitStatus(int status);

// Last maxLines lines of a log file (for feeding errors back to the LLM).
std::string readLogTail(const std::string& logPath, size_t maxLines);

}  // namespace selfheal
