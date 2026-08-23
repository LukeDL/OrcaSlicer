#ifndef slic3r_ResinSupport_hpp_
#define slic3r_ResinSupport_hpp_

#include <functional>

namespace Slic3r {

class PrintObject;

// Resin style supports (milestone 1 prototype).
//
// Reuses the SLA support tree generator (libslic3r/SLA) to produce thin vertical
// pillars with a conical pinhead, then slices the resulting mesh into the FFF
// support layer pipeline the same way organic supports do.
//
// Gated by the ORCA_RESIN_SUPPORT environment variable until the support_style
// enum value and the UI exist. Returns true when it produced the support layers,
// false when the caller shall fall back to the regular generators.
bool resin_support_requested();

bool generate_resin_support(PrintObject &print_object, const std::function<void()> &throw_on_cancel);

} // namespace Slic3r

#endif /* slic3r_ResinSupport_hpp_ */
