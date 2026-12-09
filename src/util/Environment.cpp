#include "Environment.h"

#include <cstdlib>
#include <fstream>

namespace {
std::string_view trim(std::string_view value) {
    const auto first = value.find_first_not_of(" \t\r");
    if (first == std::string_view::npos)
        return {};
    return value.substr(first, value.find_last_not_of(" \t\r") - first + 1);
}

bool validKey(std::string_view key) {
    if (!key.starts_with("KUNI_") || key.size() == 5)
        return false;
    for (const auto c : key)
        if (!(c >= 'A' && c <= 'Z') && !(c >= '0' && c <= '9') && c != '_')
            return false;
    return true;
}
} // namespace

util::Environment::Values util::Environment::parse(std::istream& input) {
    Values values;
    std::string line;
    size_t lineNumber = 0;
    size_t total = 0;
    while (std::getline(input, line)) {
        ++lineNumber;
        total += line.size() + 1;
        // Errors deliberately contain no input, paths, or credential values.
        const auto invalid = [&] {
            return std::runtime_error("Invalid KUNI_ENV_FILE entry at line " + std::to_string(lineNumber));
        };
        if (line.size() > 65536 || total > 1024 * 1024 || line.find('\0') != std::string::npos)
            throw invalid();
        auto entry = trim(line);
        if (entry.empty() || entry.front() == '#')
            continue;
        if (entry.starts_with("export "))
            entry = trim(entry.substr(7));
        const auto equals = entry.find('=');
        if (equals == std::string_view::npos)
            throw invalid();
        const auto key = trim(entry.substr(0, equals));
        if (!validKey(key) || values.contains(key))
            throw invalid();
        auto value = trim(entry.substr(equals + 1));
        if (!value.empty() && (value.front() == '\'' || value.front() == '"')) {
            const auto end = value.find(value.front(), 1);
            if (end == std::string_view::npos)
                throw invalid();
            const auto suffix = trim(value.substr(end + 1));
            if (!suffix.empty() && suffix.front() != '#')
                throw invalid();
            value = value.substr(1, end - 1);
        } else {
            // '#' is literal inside an unquoted value unless preceded by whitespace.
            for (size_t i = 0; i < value.size(); ++i) {
                if (value[i] == '#' && (i == 0 || value[i - 1] == ' ' || value[i - 1] == '\t')) {
                    value = trim(value.substr(0, i));
                    break;
                }
            }
        }
        values.emplace(key, value);
    }
    if (input.bad())
        throw std::runtime_error("Unable to read KUNI_ENV_FILE");
    return values;
}

std::optional<std::string> util::Environment::processVariable(std::string_view key) {
    const std::string name(key);
    if (const auto* value = std::getenv(name.c_str()))
        return std::string(value);
    return std::nullopt;
}

util::Environment util::Environment::load() {
    const auto path = processVariable("KUNI_ENV_FILE");
    if (!path || path->empty())
        return Environment {};
    std::ifstream input(*path, std::ios::binary);
    if (!input)
        throw std::runtime_error("Unable to open explicitly requested KUNI_ENV_FILE");
    return Environment(parse(input));
}

std::optional<std::string> util::Environment::get(std::string_view key) const {
    if (auto value = mLookup(key))
        return value;
    if (const auto found = mValues.find(key); found != mValues.end())
        return found->second;
    return std::nullopt;
}

bool util::Environment::enabled(std::string_view key) const {
    const auto value = get(key);
    if (!value)
        return false;
    if (*value == "1" || *value == "true")
        return true;
    if (*value == "0" || *value == "false" || value->empty())
        return false;
    throw std::runtime_error("Expected 1/0 or true/false in " + std::string(key));
}
