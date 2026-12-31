idf_component_register(
    SRCS
        "elotto.c"
        "web.c"
        "web_page.c"
        "web_json.c"
        "web_start.c"
        "start_params.c"
        "sensor.c"
        "stats.c"
        "pool.c"
        "archive.c"
        "scorelog.c"
        "diag.c"
        "softdown.c"
        "nodes.c"
        "focus.c"
    INCLUDE_DIRS
        "."
    REQUIRES
        freertos
        esp_hw_support
        nvs_flash
        esp_timer
        esp_eth
        esp_netif
        esp_event
        esp_http_server
        esp_driver_tsens
        esp_hw_support
        lwip
        elotto_camera
        elotto_gcp
        elotto_link
        elotto_ota
)

# The pages: main/www/*.html -> C string literals, included by web_page.c.
idf_build_get_property(python PYTHON)
set(www "${CMAKE_CURRENT_LIST_DIR}/www")
foreach(page index diag)
    set(inc "${CMAKE_CURRENT_BINARY_DIR}/page_${page}.inc")
    add_custom_command(OUTPUT "${inc}"
        COMMAND ${python} "${www}/gen_page.py" "${www}/${page}.html" "${inc}"
        DEPENDS "${www}/gen_page.py" "${www}/${page}.html" "${www}/nodes.js" "${www}/favicon.svg"
        VERBATIM)
    list(APPEND page_incs "${inc}")
endforeach()
target_sources(${COMPONENT_LIB} PRIVATE ${page_incs})
target_include_directories(${COMPONENT_LIB} PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
set_source_files_properties("${CMAKE_CURRENT_LIST_DIR}/web_page.c" PROPERTIES OBJECT_DEPENDS "${page_incs}")
