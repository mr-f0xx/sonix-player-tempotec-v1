#ifndef WRAPPER_APPLE_PROVISION_HPP
#define WRAPPER_APPLE_PROVISION_HPP

#include <string>

namespace wrapper::apple {

// The ADI machine provisioning: the identity Apple's media services accept.
// The obfuscated entry points live in libstoreservicescore itself; the flow
// is the one libprovision walks -- a URL bag lookup, two dispatch posts and
// the ADI calls between them. After this the login's own anisette calls
// succeed and the credentials loop ends.

// Resolves the ADI entry points from the already-loaded
// libstoreservicescore, points the ADI at the base directory and the device
// id, and provisions when the machine is not. True when the machine is
// provisioned by the end -- false with the reason on stderr otherwise.
bool adi_ensure_provisioned(const std::string& base_dir, const std::string& libs_dir,
                            const std::string& android_id, const std::string& device_info);

}  // namespace wrapper::apple

#endif  // WRAPPER_APPLE_PROVISION_HPP
