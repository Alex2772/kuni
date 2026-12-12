#pragma once
#include "AppBase.h"
#include "OpenAIChatMeasurable.h"

namespace prometheus {

class IExporter {
public:
    virtual ~IExporter() = default;

    virtual void registerOpenAI(OpenAIChatMeasurable& chat) = 0;
    virtual void registerAppBase(AppBase& app) = 0;
};

/**
 * @param listenAddress Address and port of the metrics endpoint, "host:port".
 */
_<IExporter> setup(_<MetricsBreadcumbs> metricBreadcumbs, AString listenAddress = "0.0.0.0:9464");
}