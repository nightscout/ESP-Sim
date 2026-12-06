idf_component_register(
    SRCS main.c ble.c cgm_app.c medtrum_app.c ypso_app.c panel.c store.c remote.c
         pages.c settings_app.c pump_app.c captive.c dns.c dns_answer.c bond_half.c adv_watch.c
    INCLUDE_DIRS .
    EMBED_TXTFILES panel.html setup.html settings.html pump.html
    PRIV_REQUIRES dashpod cgmsim medtrumpatch ypsosim portalsim bt nvs_flash esp_wifi esp_netif esp_event esp_http_server esp_timer lwip app_update bootloader_support esp_app_format
)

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
