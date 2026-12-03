// SPDX-License-Identifier: AGPL-3.0-only
#include "sdkconfig.h"
#include "esp_log.h"
#include "hcp_bus_esp32.hpp"

#if !defined(CONFIG_SUPRAMATIC_HCP_RESPONDER)
#error "HCP responder must be enabled in every supported profile"
#endif
#if defined(SUPRAMATIC_PROFILE_BUS_ONLY) && defined(CONFIG_SUPRAMATIC_HOMEKIT)
#error "Profile/config mismatch: bus_only"
#endif
#if defined(SUPRAMATIC_PROFILE_HOMEKIT) && !defined(CONFIG_SUPRAMATIC_HOMEKIT)
#error "Profile/config mismatch: homekit"
#endif
#if defined(CONFIG_SUPRAMATIC_MATTER_SETUP) &&                                                     \
    (!defined(SUPRAMATIC_PROFILE_HOMEKIT) || !defined(SUPRAMATIC_PROFILE_HOMEKIT_MATTER))
#error "Profile/config mismatch: homekit_matter required for CONFIG_SUPRAMATIC_MATTER_SETUP"
#endif
#if defined(SUPRAMATIC_PROFILE_HOMEKIT_MATTER) && !defined(CONFIG_SUPRAMATIC_MATTER_SETUP)
#error "Profile/config mismatch: homekit_matter requires CONFIG_SUPRAMATIC_MATTER_SETUP"
#endif
#if CONFIG_SUPRAMATIC_HOMEKIT
#include "homekit_adapter.hpp"
#include "diagnostics.hpp"
#include "ota.hpp"
#include "monitoring.hpp"
#endif

extern "C" void app_main() {
    // First service, before NVS or any network work. A late-starting bus
    // may recover independently after this bounded wait expires.
    const bool bus_ready = supramatic::start_hcp_responder();
#if CONFIG_SUPRAMATIC_HOMEKIT
    supramatic::diagnostics::initialize();
    supramatic::ota::initialize();
    supramatic::monitoring::start();
#endif
    if (!bus_ready) ESP_LOGE("startup", "HCP responder not ready; no restart/retry loop");
#if CONFIG_SUPRAMATIC_HOMEKIT
    supramatic::run_homekit();
#endif
}
