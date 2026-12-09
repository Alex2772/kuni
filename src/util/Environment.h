#pragma once

#include <charconv>
#include <functional>
#include <istream>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

namespace util {

/** Explicit, non-executable dotenv input. Process variables always take precedence, including empty values. */
class Environment {
public:
    using Values = std::map<std::string, std::string, std::less<>>;
    using Lookup = std::function<std::optional<std::string>(std::string_view)>;

    explicit Environment(Values values = {}, Lookup lookup = processVariable)
      : mValues(std::move(values)), mLookup(std::move(lookup)) {}

    static Values parse(std::istream& input);
    static Environment load();
    static std::optional<std::string> processVariable(std::string_view key);

    [[nodiscard]] std::optional<std::string> get(std::string_view key) const;
    [[nodiscard]] bool enabled(std::string_view key) const;

    template<typename T>
    [[nodiscard]] std::optional<T> integer(std::string_view key) const {
        const auto value = get(key);
        if (!value)
            return std::nullopt;
        T result {};
        const auto [end, error] = std::from_chars(value->data(), value->data() + value->size(), result);
        if (error != std::errc {} || end != value->data() + value->size() || value->empty())
            throw std::runtime_error("Invalid integer in " + std::string(key));
        return result;
    }

private:
    Values mValues;
    Lookup mLookup;
};

} // namespace util
