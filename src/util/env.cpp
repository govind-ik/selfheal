#include "util/env.hpp"

#include <chrono>
#include <cstdlib>
#include <fstream>

namespace selfheal {

static std::string trim(const std::string& text) {
    const char* whitespace = " \t\r\n";
    size_t start = text.find_first_not_of(whitespace);
    if (start == std::string::npos) {
        return "";
    }
    size_t end = text.find_last_not_of(whitespace);
    return text.substr(start, end - start + 1);
}

void loadDotEnv(const std::string& path) {
    std::ifstream file(path);
    if (!file.is_open()) {
        return;
    }

    std::string line;
    while (std::getline(file, line)) {
        std::string cleanLine = trim(line);
        if (cleanLine.empty() || cleanLine[0] == '#') {
            continue;
        }

        size_t equalsPosition = cleanLine.find('=');
        if (equalsPosition == std::string::npos) {
            continue;
        }

        std::string key = trim(cleanLine.substr(0, equalsPosition));
        std::string value = trim(cleanLine.substr(equalsPosition + 1));

        // Strip one pair of surrounding quotes: KEY="value"
        bool hasDoubleQuotes = value.size() >= 2 && value.front() == '"' && value.back() == '"';
        bool hasSingleQuotes = value.size() >= 2 && value.front() == '\'' && value.back() == '\'';
        if (hasDoubleQuotes || hasSingleQuotes) {
            value = value.substr(1, value.size() - 2);
        }

        const int doNotOverwrite = 0;
        setenv(key.c_str(), value.c_str(), doNotOverwrite);
    }
}

std::string envOr(const char* name, const std::string& fallback) {
    const char* value = std::getenv(name);
    if (value == nullptr || value[0] == '\0') {
        return fallback;
    }
    return value;
}

int envIntOr(const char* name, int fallback) {
    const char* value = std::getenv(name);
    if (value == nullptr || value[0] == '\0') {
        return fallback;
    }
    try {
        return std::stoi(value);
    } catch (...) {
        return fallback;
    }
}

long long nowEpochMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

}  // namespace selfheal
