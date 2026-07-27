#ifndef CONFIG_MANAGER_H
#define CONFIG_MANAGER_H

#include <string>

#ifdef __cplusplus
extern "C" {
#endif

#include "../engine/engine.h"

// Initialize MMKV (if needed from C++, though usually initialized in Kotlin)
// We just provide a bridge to get the config.
void config_manager_init(void);

// Read all configs and fill the TunnelConfig struct
bool config_manager_read_config(TunnelConfig *cfg);

#ifdef __cplusplus
}
#endif

#endif // CONFIG_MANAGER_H
