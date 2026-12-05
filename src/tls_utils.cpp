#include "tls_utils.h"

extern const uint8_t rootca_crt_bundle_start[] asm("_binary_x509_crt_bundle_bin_start");
extern const uint8_t rootca_crt_bundle_end[]   asm("_binary_x509_crt_bundle_bin_end");

void TlsConfig::configureClient(WiFiClientSecure& client, uint32_t timeoutMs) {
    size_t bundleSize = (size_t)(rootca_crt_bundle_end - rootca_crt_bundle_start);
    client.setCACertBundle(rootca_crt_bundle_start, bundleSize);
    client.setTimeout(timeoutMs);
}

const uint8_t* TlsConfig::caBundle() {
    return rootca_crt_bundle_start;
}
