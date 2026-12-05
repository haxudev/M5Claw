FILE(GLOB_RECURSE app_sources ${CMAKE_SOURCE_DIR}/src/*.c ${CMAKE_SOURCE_DIR}/src/*.cpp)

idf_component_register(
    SRCS ${app_sources}
    INCLUDE_DIRS "."
    REQUIRES arduino esp-openclaw-node spiffs nvs_flash mbedtls esp_timer driver
    EMBED_FILES "../data/cert/x509_crt_bundle.bin"
)
