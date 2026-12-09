// sandbox_test.cpp
// Minimal Forge sandbox: run an untrusted Python app in its own process,
// with resource limits, and be able to kill it cleanly.
//
// Build:  g++ -std=c++20 -O2 -Wall -Wextra -o sandbox_test sandbox_test.cpp
// Run:    ./sandbox_test <app_dir> <wall_seconds>
//
// Linux only (fork, setrlimit, process groups). On Windows use WSL2.

#include <fcntl.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

// ---------------------------------------------------------------------------
// Limits applied to every sandboxed app.
// ---------------------------------------------------------------------------
struct SandboxLimits {
    rlim_t cpuSeconds = 5;                          // RLIMIT_CPU: CPU time, not wall time
    rlim_t memoryBytes = 512ull * 1024 * 1024;      // RLIMIT_AS: virtual memory
    rlim_t maxFileBytes = 50ull * 1024 * 1024;      // RLIMIT_FSIZE: largest file it may write
};

// ---------------------------------------------------------------------------
// One running sandbox.
// ---------------------------------------------------------------------------
struct SandboxProcess {
    pid_t pid = -1;              // also the process-group id (see setpgid below)
    std::string workDir;
    std::string logPath;
};

// Find python3 BEFORE fork. After fork the child should not search or allocate.
static std::string findPython() {
    const std::vector<std::string> candidates = {
        "/usr/bin/python3",
        "/usr/local/bin/python3",
    };
    for (const std::string& candidatePath : candidates) {
        if (access(candidatePath.c_str(), X_OK) == 0) {
            return candidatePath;
        }
    }
    return "";
}

// Runs inside the child only. Sets soft and hard limit to the same value,
// so the app cannot raise its own limit back up.
static void applyLimit(int resource, rlim_t value) {
    struct rlimit limit;
    limit.rlim_cur = value;
    limit.rlim_max = value;
    setrlimit(resource, &limit);
}

// ---------------------------------------------------------------------------
// spawnSandbox: start `python3 app.py` inside workDir with limits.
// ---------------------------------------------------------------------------
SandboxProcess spawnSandbox(const std::string& workDir, int port, const SandboxLimits& limits) {
    SandboxProcess sandbox;
    sandbox.workDir = workDir;
    sandbox.logPath = workDir + "/app.log";

    // 1. Prepare EVERYTHING before fork.
    //    In a multithreaded server, the child after fork may only make
    //    async-signal-safe calls: no malloc, no locks, no std::string building.
    const std::string pythonPath = findPython();
    if (pythonPath.empty()) {
        std::cerr << "python3 not found\n";
        return sandbox;
    }

    std::string portEnv = "PORT=" + std::to_string(port);
    std::string pathEnv = "PATH=/usr/bin:/bin:/usr/local/bin";
    std::string pythonNoBufferEnv = "PYTHONUNBUFFERED=1";   // logs appear immediately

    std::string scriptName = "app.py";
    std::vector<char*> childArgv = {
        const_cast<char*>(pythonPath.c_str()),
        scriptName.data(),
        nullptr,
    };
    // A fresh, minimal environment: the app never sees our API keys.
    std::vector<char*> childEnv = {
        portEnv.data(),
        pathEnv.data(),
        pythonNoBufferEnv.data(),
        nullptr,
    };

    // O_CLOEXEC: this fd closes automatically in any OTHER exec'd program,
    // so sandboxes never inherit each other's log files.
    int logFd = open(sandbox.logPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (logFd < 0) {
        perror("open app.log");
        return sandbox;
    }

    // 2. fork: duplicate this process.
    pid_t childPid = fork();
    if (childPid < 0) {
        perror("fork");
        close(logFd);
        return sandbox;
    }

    if (childPid == 0) {
        // ===================== CHILD =====================
        // New process group with id == our pid. Later, kill(-pid) kills the
        // app AND anything it spawned.
        setpgid(0, 0);

        // CPU: soft limit sends SIGXCPU (clear verdict), hard limit 1 s later
        // sends SIGKILL in case the app catches SIGXCPU.
        struct rlimit cpuLimit;
        cpuLimit.rlim_cur = limits.cpuSeconds;
        cpuLimit.rlim_max = limits.cpuSeconds + 1;
        setrlimit(RLIMIT_CPU, &cpuLimit);
        applyLimit(RLIMIT_AS, limits.memoryBytes);
        applyLimit(RLIMIT_FSIZE, limits.maxFileBytes);
        // RLIMIT_NPROC (fork-bomb protection) is NOT set here on purpose:
        // it counts ALL processes of the user, so on your laptop it breaks
        // things. In Docker the app runs as a separate `sandbox` user, and
        // that is where we set it.

        if (chdir(sandbox.workDir.c_str()) != 0) {
            _exit(126);
        }

        // stdout and stderr -> app.log (dup2'd fds do NOT keep O_CLOEXEC).
        dup2(logFd, STDOUT_FILENO);
        dup2(logFd, STDERR_FILENO);

        // 3. exec: replace this process with python3 app.py.
        execve(childArgv[0], childArgv.data(), childEnv.data());

        // Only reached if execve failed.
        _exit(127);
    }

    // ===================== PARENT =====================
    // Set the group from the parent too: avoids a race where we try to kill
    // the group before the child has run setpgid.
    setpgid(childPid, childPid);
    close(logFd);

    sandbox.pid = childPid;
    return sandbox;
}

// ---------------------------------------------------------------------------
// killSandbox: kill the whole process group, then reap it (no zombies).
// ---------------------------------------------------------------------------
void killSandbox(const SandboxProcess& sandbox) {
    if (sandbox.pid <= 0) {
        return;
    }
    kill(-sandbox.pid, SIGKILL);       // negative pid = the whole process group
    int status = 0;
    waitpid(sandbox.pid, &status, 0);  // collect exit status so it is not a zombie
}

// Turn a waitpid status into a human-readable verdict.
std::string describeExit(int status) {
    if (WIFEXITED(status)) {
        int exitCode = WEXITSTATUS(status);
        if (exitCode == 127) {
            return "exec failed (exit 127)";
        }
        return "exited with code " + std::to_string(exitCode);
    }
    if (WIFSIGNALED(status)) {
        int signalNumber = WTERMSIG(status);
        if (signalNumber == SIGXCPU) {
            return "killed: CPU limit hit (SIGXCPU)";
        }
        if (signalNumber == SIGKILL) {
            return "killed: SIGKILL (CPU hard limit or killed by us)";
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

// ---------------------------------------------------------------------------
// Test driver: run one app, wait up to wall_seconds, report what happened.
// ---------------------------------------------------------------------------
int main(int argc, char** argv) {
    if (argc < 3) {
        std::cerr << "usage: " << argv[0] << " <app_dir> <wall_seconds>\n";
        return 1;
    }

    const std::string appDir = argv[1];
    const int wallSeconds = std::stoi(argv[2]);
    const int port = 20001;

    SandboxLimits limits;

    const auto startTime = std::chrono::steady_clock::now();
    SandboxProcess sandbox = spawnSandbox(appDir, port, limits);
    if (sandbox.pid <= 0) {
        std::cerr << "spawn failed\n";
        return 1;
    }
    std::cout << "spawned pid " << sandbox.pid << " on port " << port << "\n";

    std::string verdict;
    while (true) {
        int status = 0;
        pid_t finishedPid = waitpid(sandbox.pid, &status, WNOHANG);  // non-blocking check

        if (finishedPid == sandbox.pid) {
            verdict = describeExit(status);
            break;
        }

        const auto elapsed = std::chrono::steady_clock::now() - startTime;
        if (elapsed >= std::chrono::seconds(wallSeconds)) {
            killSandbox(sandbox);
            verdict = "killed: wall-clock timeout (" + std::to_string(wallSeconds) + "s)";
            break;
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - startTime).count();

    std::cout << "result:  " << verdict << "\n";
    std::cout << "elapsed: " << elapsedMs << " ms\n";
    std::cout << "log:     " << sandbox.logPath << "\n";
    return 0;
}
