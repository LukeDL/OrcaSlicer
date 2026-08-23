#ifndef slic3r_ResinSupport_hpp_
#define slic3r_ResinSupport_hpp_

#include <functional>

#include "../PrintConfig.hpp"

namespace Slic3r {

class PrintObject;

// The resin generator only runs for this exact combination, and every other site that
// changes behaviour for the resin style has to agree with it: with a raft configured the
// regular generators produce the support layers instead, and extruding those as if they
// were thin pillars would wipe them out.
inline bool resin_supports_active(const PrintObjectConfig &config)
{
    return config.support_style == smsResin
        && (config.enable_support || config.enforce_support_layers > 0)
        && ! is_tree(config.support_type.value)
        && config.raft_layers == 0;
}

// Resin style supports (milestone 1 prototype).
//
// Reuses the SLA support tree generator (libslic3r/SLA) to produce thin vertical
// pillars with a conical pinhead, then slices the resulting mesh into the FFF
// support layer pipeline the same way organic supports do.
//
// Selected by support_style == smsResin. Returns true when it produced the support
// layers, false when the caller shall fall back to the regular generators.
bool generate_resin_support(PrintObject &print_object, const std::function<void()> &throw_on_cancel);

} // namespace Slic3r

#endif /* slic3r_ResinSupport_hpp_ */
