#pragma once

#include <stdbool.h>
#include "app_config.h"

// ThingsBoard provisioning URL (derived from build-time base URL)
#ifndef THINGSBOARD_BASE_URL
#error "THINGSBOARD_BASE_URL must be defined in build flags"
#endif
#define TB_PROVISION_URL THINGSBOARD_BASE_URL "/api/v1/provision"

// Provision device and get access token
// Returns true if token was obtained successfully
// Token is stored in cfg->token and saved to NVS
bool tb_provision_device(app_config_t *cfg);

// Check if provisioning credentials are available
bool tb_has_prov_credentials(const app_config_t *cfg);

// Check if access token is available
bool tb_has_token(const app_config_t *cfg);
