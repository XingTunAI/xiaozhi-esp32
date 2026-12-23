#include <esp_eth.h>

// The P4 default initializer in IDF 6.0.1 designates fields out of C++ declaration order.
// Compile it as C to keep the SDK's complete defaults across IDF revisions.
eth_esp32_emac_config_t BoardEmacDefaults(void) {
    eth_esp32_emac_config_t config = ETH_ESP32_EMAC_DEFAULT_CONFIG();
    return config;
}
