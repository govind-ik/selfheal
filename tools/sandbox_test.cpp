// sandbox_test: run one app from test_apps/ in the sandbox and report what happened.
//
//   ./build/sandbox_test test_apps/infinite_loop 10
//
// Expected: infinite_loop -> CPU limit (SIGXCPU), memory_hog -> exit 1 (MemoryError),
// crash -> exit 1, sleeper -> wall-clock timeout, hello -> serves on its port.

#include <unistd.h>

#include <chrono>
#include <filesystem>
#include <iostream>
#include <thread>

#include "sandbox/sandbox_manager.hpp"
#include "util/env.hpp"

using namespace selfheal;

int main(int argc, char** argv) {
    if (argc < 3) {
        std::cerr << "usage: " << argv[0] << " <app_dir> <wall_seconds>\n";
        return 1;
    }
    const std::string appDir = std::filesystem::absolute(argv[1]).string();
    const int wallSeconds = std::stoi(argv[2]);

    SandboxConfig config;
    std::string defaultPython = std::filesystem::current_path().string() + "/.venv-apps/bin/python";
    config.pythonPath = envOr("SELFHEAL_PYTHON", defaultPython);
    if (access(config.pythonPath.c_str(), X_OK) != 0) {
        config.pythonPath = access("/usr/bin/python3", X_OK) == 0 ? "/usr/bin/python3" : "/usr/local/bin/python3";
    }
    config.limits.cpuSeconds = 5;                     // short, so the CPU test finishes fast
    config.limits.memoryBytes = 512ul * 1024 * 1024;
    config.maxLiveSandboxes = 1;

    SandboxManager sandboxes(config);

    const auto startTime = std::chrono::steady_clock::now();
    std::string spawnError;
    std::optional<SandboxInfo> sandbox = sandboxes.spawn("test", appDir, spawnError);
    if (!sandbox.has_value()) {
        std::cerr << "spawn failed: " << spawnError << "\n";
        return 1;
    }
    std::cout << "spawned pid " << sandbox->pid << " on port " << sandbox->port << "\n";

    std::string verdict;
    while (true) {
        std::optional<std::string> exitVerdict = sandboxes.checkExited("test");
        if (exitVerdict.has_value()) {
            verdict = *exitVerdict;
            break;
        }
        auto elapsed = std::chrono::steady_clock::now() - startTime;
        if (elapsed >= std::chrono::seconds(wallSeconds)) {
            sandboxes.kill("test");
            verdict = "killed: wall-clock timeout (" + std::to_string(wallSeconds) + "s)";
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - startTime).count();
    std::cout << "result:  " << verdict << "\n";
    std::cout << "elapsed: " << elapsedMs << " ms\n";
    std::cout << "log:     " << sandbox->logPath << "\n";
    return 0;
}
