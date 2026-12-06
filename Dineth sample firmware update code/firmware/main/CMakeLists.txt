# Embed the server root certificate into the final binary
idf_build_get_property(project_dir PROJECT_DIR)
idf_component_register(SRCS "native_ota_example.c" "c4_desc.c"
                    INCLUDE_DIRS "."
                    PRIV_REQUIRES esp_http_client app_update nvs_flash esp_driver_gpio esp_netif esp_wifi mbedtls esp_timer esp_driver_uart
                    EMBED_TXTFILES ${project_dir}/server_certs/ca_cert.pem
                    # WP3 Part 2: public keys that check the update description (python tools\release.py export-pub)
                    EMBED_FILES keys/release_pub.bin keys/test_pub.bin)

# E1: test switches can be set from the build command without editing the source, e.g.
#   idf.py -B build_e1\B_stuck -DC4_USE_ACTUATION_TEST=0 -DC4_FAULT_INJECT_STUCK_RELAY=1 build
# A value given once stays in that build folder's cache, so use a separate build folder per
# variant and never pass these to the normal "build" folder.
foreach(sw USE_ACTUATION_TEST FAULT_INJECT_STUCK_RELAY FAULT_INJECT_CRASH_ON_PROBATION
           FAULT_INJECT_HANG_ON_PROBATION TEST_TIME_MODE MUTANT)
    if(DEFINED C4_${sw})
        target_compile_definitions(${COMPONENT_LIB} PRIVATE ${sw}=${C4_${sw}})
        message(STATUS "C4 test switch from the build command: ${sw}=${C4_${sw}}")
    endif()
endforeach()
