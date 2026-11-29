# ESP-IDF component entry point. Host builds use core/CMakeLists.txt directly.
if(NOT ESP_PLATFORM)
    message(FATAL_ERROR "Build the host core with: cmake -S core -B build")
endif()

idf_component_register(
    SRCS "core/src/crc32.c" "core/src/wire.c" "core/src/record.c" "core/src/segment.c" "core/src/batch.c"
         "core/src/protocol.c" "core/src/document.c" "core/src/pipe.c" "core/src/gatt.c"
         "core/src/alloc.c" "core/src/actions.c" "core/src/action_shell.c" "core/src/pipe_actions.c"
         "core/src/json.c" "core/src/relay.c"
         "core/storage/journal.c" "core/storage/volume.c" "core/storage/multi.c"
         "core/storage/buffered.c" "core/storage/custody_store.c"
         "core/posix/peer.c" "core/shared/sender.c" "ports/esp-idf/esp_alloc.c"
    INCLUDE_DIRS "core/include"
    PRIV_REQUIRES json esp_http_client mbedtls esp_hw_support esp_rom pthread bt
)
target_compile_options(${COMPONENT_LIB} PRIVATE -Wall -Wextra -Werror)

if(CONFIG_MICROMEERSCHAUM_HTTPS)
    target_sources(${COMPONENT_LIB} PRIVATE "ports/esp-idf/https.c")
endif()

if(CONFIG_MICROMEERSCHAUM_SQLITE)
    include(core/sqlite/engine.cmake)
    target_sources(${COMPONENT_LIB} PRIVATE "core/sqlite/instance.c" "core/sqlite/write.c"
        "core/sqlite/rows.c" "core/sqlite/outbox.c")
    target_link_libraries(${COMPONENT_LIB} PUBLIC mm_sqlite_engine)
endif()

if(CONFIG_MICROMEERSCHAUM_NIMBLE)
    target_sources(${COMPONENT_LIB} PRIVATE "ports/esp-idf/nimble.c")
endif()

if(CONFIG_MICROMEERSCHAUM_NIMBLE_COC)
    target_sources(${COMPONENT_LIB} PRIVATE "ports/esp-idf/nimble_coc.c")
endif()

if(CONFIG_MICROMEERSCHAUM_DEVICE_SESSION)
    target_sources(${COMPONENT_LIB} PRIVATE "ports/esp-idf/device_session.c")
endif()

if(CONFIG_MICROMEERSCHAUM_SESSION_GATT)
    target_sources(${COMPONENT_LIB} PRIVATE "ports/esp-idf/session_gatt.c")
endif()
