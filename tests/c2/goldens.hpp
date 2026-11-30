// tests/c2/goldens.hpp: every C2 render in one translation unit (each document's guard lets two
// headers carry one document), and the list of their descriptions in a fixed order: the order of the
// corpus's description indices and of the list the Nim verdict program reads. The packaged
// descriptions' renders are the committed goldens; the SDK-only test descriptions' are rendered by the
// build (nix/c2.nix's renderedExtra) as extra coverage.
#ifndef LOGOS_SDK_TESTS_C2_GOLDENS_HPP
#define LOGOS_SDK_TESTS_C2_GOLDENS_HPP

#include <logos/sdk/gen/logos_common.hpp>
#include <logos/sdk/gen/lcn_NS_storage_fetch.hpp>
#include <logos/sdk/gen/logos_runtime_control.hpp>

#include "lcn_NS_description.hpp"

#include "beacon_module.hpp"
#include "conform_probe.hpp"
#include "conform_probe_module.hpp"
#include "coverage_module.hpp"
#include "fetch_fake_module.hpp"
#include "ledger_module.hpp"
#include "meter_module.hpp"
#include "sensor_module.hpp"
#include "shapes_module.hpp"
#include "tuner_module.hpp"

#include "demo.hpp"
#include "gauge_module.hpp"
#include "idle_module.hpp"
#include "metrics_only_module.hpp"
#include "metrics_provider.hpp"
#include "quiet_module.hpp"
#include "recursive.hpp"
#include "tally_module.hpp"

// X(stem, description file)
#define LOGOS_C2_DESCRIPTIONS(X)                              \
    X(logos, "logos_common.lcnbd")                            \
    X(lcn_NS_description, "lcn_NS_description.lcnbd")        \
    X(lcn_NS_storage_fetch, "lcn_NS_storage_fetch.lcnbd")     \
    X(logos_runtime_control, "logos_runtime_control.lcnbd")   \
    X(beacon_module, "beacon_module.lcnbd")                   \
    X(conform_probe, "conform_probe.lcnbd")                   \
    X(conform_probe_module, "conform_probe_module.lcnbd")     \
    X(coverage_module, "coverage_module.lcnbd")               \
    X(fetch_fake_module, "fetch_fake_module.lcnbd")           \
    X(ledger_module, "ledger_module.lcnbd")                   \
    X(meter_module, "meter_module.lcnbd")                     \
    X(sensor_module, "sensor_module.lcnbd")                   \
    X(shapes_module, "shapes_module.lcnbd")                   \
    X(tuner_module, "tuner_module.lcnbd")                     \
    X(demo, "demo.lcnbd")                                     \
    X(gauge_module, "gauge_module.lcnbd")                     \
    X(idle_module, "idle_module.lcnbd")                       \
    X(metrics_only_module, "metrics_only_module.lcnbd")       \
    X(metrics_provider, "metrics_provider.lcnbd")             \
    X(quiet_module, "quiet_module.lcnbd")                     \
    X(recursive, "recursive.lcnbd")                           \
    X(tally_module, "tally_module.lcnbd")

#endif  // LOGOS_SDK_TESTS_C2_GOLDENS_HPP
