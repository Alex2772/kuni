#pragma once

#include "AUI/Common/AString.h"

struct Endpoint {
    AString baseUrl;
    AString bearerKey;
    // Explicit wire protocol selection. URLs are never used to infer a provider.
    AString apiFormat = "openai_chat";
    AString anthropicVersion = "2023-06-01";
};

struct EndpointAndModel {
    Endpoint endpoint;
    AString model;
};
