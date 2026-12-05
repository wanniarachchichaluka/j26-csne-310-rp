
idf_component_register(
    SRCS
        "cmd_manager.c"
    INCLUDE_DIRS
        "."
    REQUIRES
        actuator_hal
        sensor_hal
        safety_manager
        state_store
        mqtt_link
        net
        cjson
        freertos
        esp_common
        log
)
