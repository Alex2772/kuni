#pragma once

#include "config.h"
#include "util/Environment.h"

/** Apply only in memory, after writing TOML defaults. Never serialize this result back to disk. */
void applyEnvironment(Config& config, const util::Environment& environment);
void validateConfig(const Config& config, bool requireTelegramCredentials = true);
