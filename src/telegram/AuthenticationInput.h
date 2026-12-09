#pragma once

#include "util/Environment.h"
#include <set>

/** One environment credential per authorization state. Rejected OTP/password input is never resubmitted in a loop. */
class AuthenticationInput {
public:
    enum class Action { Environment, Interactive, Unavailable };
    struct Decision {
        Action action;
        std::string value;
    };

    Decision next(std::string_view variable, bool interactive, const util::Environment& environment) {
        if (mConsumed.emplace(variable).second) {
            if (auto value = environment.get(variable); value && !value->empty())
                return { Action::Environment, std::move(*value) };
        }
        return { interactive ? Action::Interactive : Action::Unavailable, {} };
    }

private:
    std::set<std::string, std::less<>> mConsumed;
};
