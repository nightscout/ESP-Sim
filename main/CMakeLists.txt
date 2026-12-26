idf_component_register(
    SRCS main.c ble.c cgm_app.c medtrum_app.c ypso_app.c tandem_app.c panel.c store.c remote.c
         pages.c settings_app.c pump_app.c captive.c dns.c dns_answer.c bond_half.c display.c screen.c adv_watch.c
         wifi_fallback.c
    INCLUDE_DIRS .
    EMBED_FILES favicon.svg
    PRIV_REQUIRES dashpod cgmsim medtrumpatch ypsosim tandemsim portalsim bt nvs_flash esp_wifi esp_netif esp_event esp_http_server esp_timer lwip app_update bootloader_support esp_driver_i2c esp_app_format
)

# A crash's reason, backtrace and last log lines, kept for the next boot
# (remote.c): the panic handler is wrapped.
target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=esp_panic_handler")

# The pages, gzipped at build time and served with Content-Encoding: gzip
# (pages.c): a quarter of the bytes over a radio the board shares with
# Bluetooth. Python, because ESP-IDF always has it. The page_gz/ prefix keeps
# the embedded symbol names apart: _binary_pump_html_gz_start.
idf_build_get_property(python PYTHON)
foreach(page panel setup settings pump)
    set(page_src "${CMAKE_CURRENT_SOURCE_DIR}/${page}.html")
    set(page_gz "${CMAKE_CURRENT_BINARY_DIR}/${page}.html.gz")
    add_custom_command(
        OUTPUT "${page_gz}"
        COMMAND "${python}" -c "import gzip,sys; d=open(sys.argv[1],'rb').read(); open(sys.argv[2],'wb').write(gzip.compress(d, 9, mtime=0))" "${page_src}" "${page_gz}"
        DEPENDS "${page_src}"
        VERBATIM)
    add_custom_target(${page}_html_gz DEPENDS "${page_gz}")
    target_add_binary_data(${COMPONENT_LIB} "${page_gz}" BINARY DEPENDS ${page}_html_gz)
endforeach()

# A recorded CareSens Air session for the simulated Air to replay
# (components/cgmsim/include/air_replay.h). It is never kept in this
# repository: AIR_REPLAY_DIR names a folder outside it that holds
# air-replay.bin, which is copied into the build. Unset: synthetic values only.
# After changing it, run `idf.py reconfigure`.
if(DEFINED ENV{AIR_REPLAY_DIR} AND EXISTS "$ENV{AIR_REPLAY_DIR}/air-replay.bin")
    set(AIR_REPLAY_BIN "${CMAKE_CURRENT_BINARY_DIR}/air-replay.bin")
    configure_file("$ENV{AIR_REPLAY_DIR}/air-replay.bin" "${AIR_REPLAY_BIN}" COPYONLY)
    target_add_binary_data(${COMPONENT_LIB} "${AIR_REPLAY_BIN}" BINARY)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE AIR_REPLAY_EMBEDDED=1)
    message(STATUS "CareSens Air: a replay recording is built in (from AIR_REPLAY_DIR)")
elseif(DEFINED ENV{AIR_REPLAY_DIR})
    message(WARNING "AIR_REPLAY_DIR has no air-replay.bin: the Air stays synthetic")
endif()
