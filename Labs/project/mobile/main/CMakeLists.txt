idf_component_register(SRCS "mobile_main.c" "ips_solver.c" "ips_filter.c" "ips_pipeline.c"
                       INCLUDE_DIRS "."
                       PRIV_REQUIRES esp_wifi esp_netif esp_event nvs_flash esp_timer
                                     esp_driver_usb_serial_jtag)

# anchors_config.h is generated from config/anchors.json (the single source
# of truth) into the build folder on every build where the JSON changed.
# Never edit it by hand: edit the JSON and rebuild.
set(IPS_PROJECT_DIR "${COMPONENT_DIR}/../..")
set(IPS_ANCHORS_JSON "${IPS_PROJECT_DIR}/config/anchors.json")
set(IPS_GEN_SCRIPT "${IPS_PROJECT_DIR}/tools/gen_config.py")
set(IPS_GEN_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
set(IPS_GEN_HEADER "${IPS_GEN_DIR}/anchors_config.h")

idf_build_get_property(python PYTHON)
add_custom_command(
    OUTPUT "${IPS_GEN_HEADER}"
    COMMAND ${python} "${IPS_GEN_SCRIPT}" --json "${IPS_ANCHORS_JSON}" --out "${IPS_GEN_HEADER}"
    DEPENDS "${IPS_ANCHORS_JSON}" "${IPS_GEN_SCRIPT}" "${IPS_PROJECT_DIR}/tools/ips_config.py"
    COMMENT "Generating anchors_config.h from config/anchors.json"
    VERBATIM)
add_custom_target(ips_anchors_config DEPENDS "${IPS_GEN_HEADER}")
add_dependencies(${COMPONENT_LIB} ips_anchors_config)
target_include_directories(${COMPONENT_LIB} PRIVATE "${IPS_GEN_DIR}")

# The solver needs double-precision math (the S3 has no double FPU, but the
# solve is only a few hundred operations per update).
target_compile_options(${COMPONENT_LIB} PRIVATE -Wall -Wextra -Wno-unused-parameter)
