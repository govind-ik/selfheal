#pragma once

#include <string>

namespace selfheal {

// Reads KEY=VALUE lines from a .env file into the process environment.
// Existing environment variables win, so a real deployment can override
// anything in the file. Missing file is not an error.
void loadDotEnv(const std::string& path);

// getenv with a default, returning std::string.
std::string envOr(const char* name, const std::string& fallback);

// getenv parsed as int, with a default when missing or invalid.
int envIntOr(const char* name, int fallback);

// Milliseconds since the Unix epoch (for event timestamps).
long long nowEpochMs();

}  // namespace selfheal
