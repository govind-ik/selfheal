#include "sandbox/sandbox_manager.hpp"

#include <fcntl.h>
#include <grp.h>
#include <pwd.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <deque>
#include <fstream>
#include <iostream>

namespace selfheal {

// ---------------------------------------------------------------------------
// Helpers that run in the CHILD between fork() and execve().
// The server is multithreaded, so after fork the child may only make
// async-signal-safe calls: plain syscalls, no malloc, no locks, no iostream.
// ---------------------------------------------------------------------------
static void childSetLimit(int resource, rlim_t softValue, rlim_t hardValue) {
    struct rlimit limit;
    limit.rlim_cur = softValue;
    limit.rlim_max = hardValue;
    setrlimit(resource, &limit);
}

// Kill a sandbox's whole process group and reap it WITHOUT ever blocking
// forever. A blocking waitpid here held the manager's mutex: if the kill did
// not land, every worker froze (seen on the live deployment as build timeouts).
static void killAndReap(pid_t processGroupId) {
    if (::kill(-processGroupId, SIGKILL) != 0) {
        int killError = errno;
        if (killError != ESRCH) {
            std::cerr << "[sandbox] kill(-" << processGroupId << ") failed: "
                      << std::strerror(killError) << ", trying the single pid\n";
        }
        ::kill(processGroupId, SIGKILL);
    }
    const int pollIntervalMs = 50;
    const int maxWaitMs = 2000;
    for (int waitedMs = 0; waitedMs < maxWaitMs; waitedMs += pollIntervalMs) {
        int status = 0;
        pid_t result = waitpid(processGroupId, &status, WNOHANG);
        bool reaped = result == processGroupId;
        bool alreadyGone = result < 0 && errno == ECHILD;
        if (reaped || alreadyGone) {
            return;
        }
        usleep(pollIntervalMs * 1000);
    }
    std::cerr << "[sandbox] pid " << processGroupId
              << " still alive 2 s after SIGKILL; moving on without it\n";
}

SandboxManager::SandboxManager(SandboxConfig config) : config_(std::move(config)) {
    if (!config_.sandboxUserName.empty()) {
        // Look the user up once, at startup, never in the child.
        struct passwd* userEntry = getpwnam(config_.sandboxUserName.c_str());
        if (userEntry == nullptr) {
            std::cerr << "[sandbox] user '" << config_.sandboxUserName
                      << "' not found, running apps as the current user\n";
        } else {
            sandboxUid_ = userEntry->pw_uid;
            sandboxGid_ = userEntry->pw_gid;
            useSandboxUser_ = true;
        }
    }
}

SandboxManager::~SandboxManager() {
    killAll();
}

std::optional<int> SandboxManager::takeFreePortLocked() {
    for (int offset = 0; offset < config_.portCount; ++offset) {
        int candidatePort = config_.firstPort + offset;
        if (portsInUse_.count(candidatePort) == 0) {
            portsInUse_.insert(candidatePort);
            return candidatePort;
        }
    }
    return std::nullopt;
}

void SandboxManager::evictLeastRecentlyUsedLocked() {
    if (sandboxes_.empty()) {
        return;
    }
    auto oldestIt = sandboxes_.begin();
    for (auto it = sandboxes_.begin(); it != sandboxes_.end(); ++it) {
        if (it->second.lastUsedAt < oldestIt->second.lastUsedAt) {
            oldestIt = it;
        }
    }
    std::cerr << "[sandbox] at capacity, evicting " << oldestIt->first << "\n";
    killLocked(oldestIt->first);
}

std::optional<SandboxInfo> SandboxManager::spawn(const std::string& sandboxId,
                                                 const std::string& workDir,
                                                 std::string& errorMessage) {
    std::lock_guard<std::mutex> lock(mutex_);

    // Same id = a new attempt for the same run: the old process must go first.
    killLocked(sandboxId);
    while (sandboxes_.size() >= config_.maxLiveSandboxes) {
        evictLeastRecentlyUsedLocked();
    }

    std::optional<int> port = takeFreePortLocked();
    if (!port.has_value()) {
        errorMessage = "no free port in the sandbox pool";
        return std::nullopt;
    }

    SandboxInfo sandbox;
    sandbox.sandboxId = sandboxId;
    sandbox.port = *port;
    sandbox.workDir = workDir;
    sandbox.logPath = workDir + "/app.log";

    // ---- 1. Prepare EVERYTHING before fork (see the comment at the top). ----
    std::string portEnv = "PORT=" + std::to_string(sandbox.port);
    std::string pathEnv = "PATH=/usr/local/bin:/usr/bin:/bin";
    std::string homeEnv = "HOME=" + workDir;
    std::string unbufferedEnv = "PYTHONUNBUFFERED=1";      // logs appear immediately
    std::string mallocArenaEnv = "MALLOC_ARENA_MAX=2";     // glibc reserves 64 MB of virtual
                                                           // memory per thread arena; without
                                                           // this a threaded app can hit
                                                           // RLIMIT_AS while using little RAM
    std::string scriptName = "app.py";

    std::vector<char*> childArgv = {
        const_cast<char*>(config_.pythonPath.c_str()),
        scriptName.data(),
        nullptr,
    };
    // Fresh, minimal environment: the app never sees our API key.
    std::vector<char*> childEnv = {
        portEnv.data(),
        pathEnv.data(),
        homeEnv.data(),
        unbufferedEnv.data(),
        mallocArenaEnv.data(),
        nullptr,
    };

    // The sandbox user must be able to write its SQLite file in workDir.
    if (useSandboxUser_) {
        if (chown(workDir.c_str(), sandboxUid_, sandboxGid_) != 0) {
            perror("[sandbox] chown workDir");
        }
    }

    // O_CLOEXEC: no OTHER exec'd program (another sandbox) inherits this fd.
    int logFd = open(sandbox.logPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (logFd < 0) {
        portsInUse_.erase(sandbox.port);
        errorMessage = "could not open app.log";
        return std::nullopt;
    }

    const rlim_t cpuSoft = config_.limits.cpuSeconds;
    const rlim_t cpuHard = config_.limits.cpuSeconds + 1;
    const rlim_t memoryLimit = config_.limits.memoryBytes;
    const rlim_t fileLimit = config_.limits.maxFileBytes;
    const rlim_t processLimit = config_.limits.maxProcesses;
    const bool switchUser = useSandboxUser_;
    const uid_t targetUid = sandboxUid_;
    const gid_t targetGid = sandboxGid_;
    const char* workDirPath = workDir.c_str();

    // ---- 2. fork: duplicate this process. ----
    pid_t childPid = fork();
    if (childPid < 0) {
        close(logFd);
        portsInUse_.erase(sandbox.port);
        errorMessage = "fork failed";
        return std::nullopt;
    }

    if (childPid == 0) {
        // ======================== CHILD ========================
        // Own process group (id == our pid): kill(-pid) later reaches the
        // app and every process it starts.
        setpgid(0, 0);

        // The server blocks SIGINT/SIGTERM in all threads (a signal thread
        // handles them). A blocked mask survives fork AND exec, so clear it,
        // or the app could never be stopped politely.
        sigset_t emptySet;
        sigemptyset(&emptySet);
        sigprocmask(SIG_SETMASK, &emptySet, nullptr);

        // Soft CPU limit sends SIGXCPU (clear verdict); hard limit 1 s later
        // sends SIGKILL in case the app catches SIGXCPU.
        childSetLimit(RLIMIT_CPU, cpuSoft, cpuHard);
        childSetLimit(RLIMIT_AS, memoryLimit, memoryLimit);
        childSetLimit(RLIMIT_FSIZE, fileLimit, fileLimit);

        if (switchUser) {
            // RLIMIT_NPROC counts ALL processes/threads of a user, so it only
            // makes sense for a dedicated sandbox user (fork-bomb protection).
            childSetLimit(RLIMIT_NPROC, processLimit, processLimit);
            // Order matters: drop groups and gid while still root, uid last.
            if (setgroups(0, nullptr) != 0 || setgid(targetGid) != 0 || setuid(targetUid) != 0) {
                _exit(125);
            }
        }

        if (chdir(workDirPath) != 0) {
            _exit(126);
        }

        // stdout + stderr -> app.log (a dup2'd fd does not keep O_CLOEXEC).
        dup2(logFd, STDOUT_FILENO);
        dup2(logFd, STDERR_FILENO);

        // ---- 3. exec: replace this process with python app.py. ----
        execve(childArgv[0], childArgv.data(), childEnv.data());
        _exit(127);  // only reached if execve failed
    }

    // ======================== PARENT ========================
    // Also set the group from the parent: avoids a race where we kill the
    // group before the child has run its own setpgid.
    setpgid(childPid, childPid);
    close(logFd);

    sandbox.pid = childPid;
    std::cerr << "[sandbox] started " << sandboxId << " (pid " << childPid << ", port "
              << sandbox.port << (useSandboxUser_ ? ", as sandbox user" : "") << ")\n";
    sandbox.startedAt = std::chrono::steady_clock::now();
    sandbox.lastUsedAt = sandbox.startedAt;
    sandboxes_[sandboxId] = sandbox;
    return sandbox;
}

void SandboxManager::killLocked(const std::string& sandboxId) {
    auto it = sandboxes_.find(sandboxId);
    if (it == sandboxes_.end()) {
        return;
    }
    std::cerr << "[sandbox] stopping " << sandboxId << " (pid " << it->second.pid
              << ", port " << it->second.port << ")\n";
    killAndReap(it->second.pid);            // whole group, bounded wait
    portsInUse_.erase(it->second.port);
    sandboxes_.erase(it);
}

void SandboxManager::kill(const std::string& sandboxId) {
    std::lock_guard<std::mutex> lock(mutex_);
    killLocked(sandboxId);
}

std::optional<std::string> SandboxManager::checkExited(const std::string& sandboxId) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = sandboxes_.find(sandboxId);
    if (it == sandboxes_.end()) {
        return std::string("not running");
    }
    int status = 0;
    pid_t result = waitpid(it->second.pid, &status, WNOHANG);  // never blocks
    if (result == it->second.pid) {
        // The app is gone; make sure nothing it started survives either.
        ::kill(-it->second.pid, SIGKILL);
        portsInUse_.erase(it->second.port);
        sandboxes_.erase(it);
        return describeExitStatus(status);
    }
    return std::nullopt;
}

std::optional<SandboxInfo> SandboxManager::find(const std::string& sandboxId) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = sandboxes_.find(sandboxId);
    if (it == sandboxes_.end()) {
        return std::nullopt;
    }
    return it->second;
}

void SandboxManager::touch(const std::string& sandboxId) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = sandboxes_.find(sandboxId);
    if (it != sandboxes_.end()) {
        it->second.lastUsedAt = std::chrono::steady_clock::now();
    }
}

void SandboxManager::cleanUp(std::chrono::seconds maxIdle) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto now = std::chrono::steady_clock::now();

    std::vector<std::string> idsToKill;
    for (auto& [sandboxId, sandbox] : sandboxes_) {
        int status = 0;
        bool hasExited = waitpid(sandbox.pid, &status, WNOHANG) == sandbox.pid;
        bool isIdle = (now - sandbox.lastUsedAt) > maxIdle;
        if (hasExited || isIdle) {
            idsToKill.push_back(sandboxId);
        }
    }
    for (const std::string& sandboxId : idsToKill) {
        std::cerr << "[sandbox] cleaning up " << sandboxId << "\n";
        auto it = sandboxes_.find(sandboxId);
        killAndReap(it->second.pid);
        portsInUse_.erase(it->second.port);
        sandboxes_.erase(it);
    }
}

void SandboxManager::killAll() {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::string> allIds;
    for (auto& [sandboxId, sandbox] : sandboxes_) {
        allIds.push_back(sandboxId);
    }
    for (const std::string& sandboxId : allIds) {
        killLocked(sandboxId);
    }
}

size_t SandboxManager::liveCount() {
    std::lock_guard<std::mutex> lock(mutex_);
    return sandboxes_.size();
}

std::string describeExitStatus(int status) {
    if (WIFEXITED(status)) {
        int exitCode = WEXITSTATUS(status);
        if (exitCode == 125) {
            return "could not switch to the sandbox user (exit 125)";
        }
        if (exitCode == 126) {
            return "could not enter the work directory (exit 126)";
        }
        if (exitCode == 127) {
            return "could not start python (exec failed, exit 127)";
        }
        return "exited with code " + std::to_string(exitCode);
    }
    if (WIFSIGNALED(status)) {
        int signalNumber = WTERMSIG(status);
        if (signalNumber == SIGXCPU) {
            return "killed: CPU time limit hit (SIGXCPU)";
        }
        if (signalNumber == SIGKILL) {
            return "killed: SIGKILL";
        }
        if (signalNumber == SIGSEGV) {
            return "crashed: segmentation fault";
        }
        if (signalNumber == SIGXFSZ) {
            return "killed: file size limit hit (SIGXFSZ)";
        }
        return "killed by signal " + std::to_string(signalNumber);
    }
    return "unknown exit";
}

std::string readLogTail(const std::string& logPath, size_t maxLines) {
    std::ifstream file(logPath);
    if (!file.is_open()) {
        return "";
    }
    std::deque<std::string> lastLines;
    std::string line;
    while (std::getline(file, line)) {
        lastLines.push_back(line);
        if (lastLines.size() > maxLines) {
            lastLines.pop_front();
        }
    }
    std::string tail;
    for (const std::string& kept : lastLines) {
        tail += kept;
        tail += "\n";
    }
    return tail;
}

}  // namespace selfheal
