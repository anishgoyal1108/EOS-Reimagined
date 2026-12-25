cmake_minimum_required(VERSION 3.16)
project(eos_reimagined CXX)

# C++11, strictly. No compiler extensions.
set(CMAKE_CXX_STANDARD 11)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

# One runtime for everything: eosr_mesh is linked into the SDK, the companion and the manager.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

option(BUILD_TESTING "Build the test suite" ON)
option(BUILD_MANAGER "Build the EOS Reimagined desktop manager" OFF)

include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/compiler_warnings.cmake)
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/shipped_files.cmake)

# A target of its own, so the project's warnings do not apply to the vendored source.
add_subdirectory(third_party/monocypher)

# Version, revision and a -dirty mark for the traces; outside a git checkout only the version.
set(EOSR_VERSION "0.1.0-alpha" CACHE STRING "Release version embedded in runtime metadata")
set(EOSR_BUILD_REVISION "" CACHE STRING "Exact source revision embedded by release builds")
find_package(Git QUIET)
set(EOSR_GIT_REV "")
if(NOT EOSR_BUILD_REVISION STREQUAL "")
    set(EOSR_GIT_REV "${EOSR_BUILD_REVISION}")
elseif(GIT_FOUND)
    execute_process(
        COMMAND ${GIT_EXECUTABLE} describe --always --dirty
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
        OUTPUT_VARIABLE EOSR_GIT_REV
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET)
endif()
if(EOSR_GIT_REV STREQUAL "")
    set(EOSR_BUILD_ID "eosr ${EOSR_VERSION}")
else()
    set(EOSR_BUILD_ID "eosr ${EOSR_VERSION} (${EOSR_GIT_REV})")
endif()

# Identity and sealed channel, shared by the SDK and the manager; no GUI, no EOS interface, no tracer.
add_library(eosr_mesh STATIC
    src/common/crypto.cpp
    src/common/byte_buffer.cpp
    src/common/log.cpp
    src/core/identity.cpp
    src/net/peer_address.cpp
    src/net/wire.cpp
    src/net/secure_channel.cpp
    src/net/peer_channel.cpp
)
target_include_directories(eosr_mesh PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/include/eos
)
target_compile_definitions(eosr_mesh PUBLIC EOS_BUILDING_SDK=1)
# Only src/common/crypto.cpp uses Monocypher.
target_link_libraries(eosr_mesh PRIVATE monocypher)

# Here and not in the core, so the manager can use the sockets without the game's message_router.
if(WIN32)
    target_sources(eosr_mesh PRIVATE
        src/platform/rng_win32.cpp
        src/platform/paths_win32.cpp
        src/platform/socket_win32.cpp
        src/platform/net_iface_win32.cpp
    )
    target_compile_definitions(eosr_mesh PRIVATE _WIN32_WINNT=0x0600)
    # bcrypt is the identity RNG source; ws2_32 is Winsock; iphlpapi enumerates broadcast adapters.
    target_link_libraries(eosr_mesh PUBLIC bcrypt ws2_32 iphlpapi)
else()
    target_sources(eosr_mesh PRIVATE
        src/platform/rng_linux.cpp
        src/platform/paths_linux.cpp
        src/platform/socket_linux.cpp
        src/platform/net_iface_linux.cpp
    )
    # paths_linux locates the loaded module through dladdr.
    target_link_libraries(eosr_mesh PUBLIC ${CMAKE_DL_LIBS})
endif()

eosr_apply_warnings(eosr_mesh)

# It ends up in the shared library, so its code is position-independent and its symbols are hidden.
set_target_properties(eosr_mesh PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    C_VISIBILITY_PRESET hidden
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
)

# The companion's side of the loopback channel; the SDK uses only the protocol of it.
add_library(eosr_control STATIC
    src/control/control_protocol.cpp
    src/control/control_client.cpp
)
target_link_libraries(eosr_control PUBLIC eosr_mesh)
eosr_apply_warnings(eosr_control)
set_target_properties(eosr_control PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    C_VISIBILITY_PRESET hidden
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
)

# The portable core; code for one system belongs in src/platform.
add_library(eosr_core STATIC
    src/common/ids.cpp
    src/common/eos_names.cpp
    src/core/frame_result.cpp
    src/core/callback_manager/callback_manager.cpp
    src/core/callback_manager/leases.cpp
    src/core/callback_manager/retention.cpp
    src/core/callback_manager/notifications.cpp
    src/core/callback_manager/tick.cpp
    src/common/json_writer.cpp
    src/core/trace_event.cpp
    src/core/trace_sink.cpp
    src/core/peer_fp.cpp
    src/core/label_registry.cpp
    src/core/tracer.cpp
    src/core/config.cpp
    src/core/config_file.cpp
    src/core/id_token.cpp
    src/core/bootstrap_descriptor.cpp
    src/core/system_config_source.cpp
    src/core/settings.cpp
    src/core/client.cpp
    src/core/platform.cpp
    src/core/runtime.cpp
    src/core/stub_completion.cpp
    src/core/ui_event_store.cpp
    src/core/join_requests.cpp
    src/control/control_broker.cpp
    src/interfaces/connect.cpp
    src/interfaces/auth.cpp
    src/interfaces/p2p.cpp
    src/interfaces/attribute_compare.cpp
    src/interfaces/regex_match.cpp
    src/interfaces/sessions/sessions.cpp
    src/interfaces/sessions/modification.cpp
    src/interfaces/sessions/search.cpp
    src/interfaces/sessions/details.cpp
    src/interfaces/sessions/join.cpp
    src/interfaces/sessions/join_accept.cpp
    src/interfaces/presence.cpp
    src/interfaces/lobby/lobby.cpp
    src/interfaces/lobby/model.cpp
    src/interfaces/lobby/search.cpp
    src/interfaces/lobby/details.cpp
    src/interfaces/lobby/notifications.cpp
    src/interfaces/lobby/modification.cpp
    src/interfaces/lobby/publications.cpp
    src/interfaces/lobby/authority.cpp
    src/interfaces/lobby/mutations.cpp
    src/interfaces/lobby/join.cpp
    src/interfaces/lobby/join_accept.cpp
    src/interfaces/ui.cpp
    src/interfaces/integratedplatform.cpp
    src/interfaces/friends.cpp
    src/interfaces/userinfo.cpp
    src/net/message_router/message_router.cpp
    src/net/message_router/listeners.cpp
    src/net/message_router/output.cpp
    src/net/message_router/discovery.cpp
    src/net/message_router/datagrams.cpp
    src/net/message_router/handshake.cpp
    src/net/message_router/peers.cpp
    src/net/message_router/frames.cpp
)

# We build the SDK, so expose Epic's headers and select the exporting macro path.
target_include_directories(eosr_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/include/eos
)
target_compile_definitions(eosr_core PUBLIC EOS_BUILDING_SDK=1)
target_compile_definitions(eosr_core PRIVATE
    "EOSR_BUILD_ID=\"${EOSR_BUILD_ID}\""
    "EOSR_BUILD_CONFIG=\"$<CONFIG>\""
    "EOSR_BUILD_COMPILER=\"${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION}\"")

# Public, so the interfaces and the flat ABI get these symbols too.
target_link_libraries(eosr_core PUBLIC eosr_control eosr_mesh)

# For the sources that eosr_core compiles itself.
if(WIN32)
    target_compile_definitions(eosr_core PRIVATE _WIN32_WINNT=0x0600)
endif()

eosr_apply_warnings(eosr_core)

# The same as eosr_mesh: position-independent, and only the EOS_* entry points are exported.
set_target_properties(eosr_core PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    C_VISIBILITY_PRESET hidden
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
)

# Named like the library it replaces, so a game loads it unchanged.
add_library(eos_shared SHARED
    src/flat/eos_init_flat.cpp
    src/flat/eos_platform_flat.cpp
    src/flat/eos_logging_flat.cpp
    src/flat/eos_common_flat.cpp
    src/flat/eos_connect_flat.cpp
    src/flat/eos_auth_flat.cpp
    src/flat/eos_p2p_flat.cpp
    src/flat/eos_sessions_flat.cpp
    src/flat/eos_presence_flat.cpp
    src/flat/eos_lobby_flat.cpp
    src/flat/eos_ui_flat.cpp
    src/flat/eos_integratedplatform_flat.cpp
    src/flat/eos_friends_flat.cpp
    src/flat/eos_userinfo_flat.cpp
    src/flat/generated/eos_stubs_flat.cpp
)
# Mono unwinds through these files as a structured exception, which /EHsc would let pass the catches.
if(MSVC)
    set_property(SOURCE
        src/core/callback_manager/callback_manager.cpp
        src/core/callback_manager/leases.cpp
        src/core/callback_manager/retention.cpp
        src/core/callback_manager/notifications.cpp
        src/core/callback_manager/tick.cpp
        src/core/platform.cpp
        src/flat/eos_platform_flat.cpp
        src/net/message_router/message_router.cpp
        src/net/message_router/listeners.cpp
        src/net/message_router/output.cpp
        src/net/message_router/discovery.cpp
        src/net/message_router/datagrams.cpp
        src/net/message_router/handshake.cpp
        src/net/message_router/peers.cpp
        src/net/message_router/frames.cpp
        APPEND PROPERTY COMPILE_OPTIONS /EHa)
endif()
target_link_libraries(eos_shared PRIVATE eosr_core)
set_target_properties(eos_shared PROPERTIES
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
)
if(WIN32)
    set_target_properties(eos_shared PROPERTIES
        OUTPUT_NAME "EOSSDK-Win64-Shipping" PREFIX "" SUFFIX ".dll")
else()
    set_target_properties(eos_shared PROPERTIES
        OUTPUT_NAME "EOSSDK-Linux-Shipping" PREFIX "lib" SUFFIX ".so")
    # Hidden visibility leaves the weak libstdc++ symbols exported, so a version script does the rest.
    include(CheckCXXSourceCompiles)
    set(eosr_version_script "${CMAKE_CURRENT_SOURCE_DIR}/cmake/eos_exports.map")
    set(CMAKE_REQUIRED_FLAGS "-Wl,--version-script=${eosr_version_script}")
    check_cxx_source_compiles("int main(){return 0;}" EOSR_HAVE_VERSION_SCRIPT)
    unset(CMAKE_REQUIRED_FLAGS)
    if(EOSR_HAVE_VERSION_SCRIPT)
        target_link_options(eos_shared PRIVATE "-Wl,--version-script=${eosr_version_script}")
    endif()
endif()
eosr_drop_debug_data(eos_shared)
eosr_apply_warnings(eos_shared)

# The manager's data folder and its safe way to save a file, without the installer.
add_library(eosr_manager_files STATIC
    src/manager/json.cpp
    src/manager/sha256.cpp
    src/manager/manager_paths.cpp
    src/manager/transaction_files.cpp
    src/manager/document_store.cpp)
if(WIN32)
    target_sources(eosr_manager_files PRIVATE
        src/platform/manager_data_win32.cpp
        src/platform/manager_transactions_win32.cpp
        src/platform/wide_text_win32.cpp)
else()
    target_sources(eosr_manager_files PRIVATE
        src/platform/manager_data_linux.cpp
        src/platform/manager_transactions_linux.cpp)
endif()
target_link_libraries(eosr_manager_files PUBLIC eosr_mesh)
eosr_apply_warnings(eosr_manager_files)

# What the party view knows and does, without a window.
add_library(eosr_party STATIC
    src/companion/party_model.cpp
    src/companion/saved_peer_sender.cpp
    src/companion/settings_file.cpp)
target_link_libraries(eosr_party PUBLIC eosr_control eosr_manager_files)
eosr_apply_warnings(eosr_party)

# The companion only speaks the loopback channel; it never links the SDK.
add_executable(eosr_companion src/companion/main.cpp)
target_link_libraries(eosr_companion PRIVATE eosr_control)
if(WIN32)
    set_target_properties(eosr_companion PROPERTIES
        OUTPUT_NAME "EOSReimaginedCompanion" SUFFIX ".exe")
else()
    set_target_properties(eosr_companion PROPERTIES OUTPUT_NAME "eosr-companion")
endif()
eosr_self_contained(eosr_companion)
eosr_apply_warnings(eosr_companion)

if(BUILD_MANAGER)
    # Only what the manager's window needs of FLTK.
    set(FLTK_BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
    set(FLTK_BUILD_FORMS OFF CACHE BOOL "" FORCE)
    set(FLTK_BUILD_FLUID OFF CACHE BOOL "" FORCE)
    set(FLTK_BUILD_FLTK_OPTIONS OFF CACHE BOOL "" FORCE)
    set(FLTK_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(FLTK_BUILD_TEST OFF CACHE BOOL "" FORCE)
    set(FLTK_BUILD_HTML_DOCS OFF CACHE BOOL "" FORCE)
    set(FLTK_BUILD_PDF_DOCS OFF CACHE BOOL "" FORCE)
    set(FLTK_BUILD_GL OFF CACHE BOOL "" FORCE)
    set(FLTK_OPTION_PRINT_SUPPORT OFF CACHE BOOL "" FORCE)
    set(FLTK_OPTION_SVG OFF CACHE BOOL "" FORCE)
    set(FLTK_BACKEND_WAYLAND OFF CACHE BOOL "" FORCE)
    set(FLTK_USE_DBUS OFF CACHE BOOL "" FORCE)
    set(FLTK_USE_SYSTEM_LIBJPEG OFF CACHE BOOL "" FORCE)
    set(FLTK_USE_SYSTEM_LIBPNG OFF CACHE BOOL "" FORCE)
    set(FLTK_USE_SYSTEM_ZLIB OFF CACHE BOOL "" FORCE)
    set(FLTK_MSVC_RUNTIME_DLL OFF CACHE BOOL "" FORCE)
    add_subdirectory(third_party/fltk EXCLUDE_FROM_ALL)

    # For any window; it knows neither the manager nor the SDK.
    add_library(eosr_party_view STATIC src/ui/party_view.cpp src/ui/companion_window.cpp)
    target_link_libraries(eosr_party_view PUBLIC eosr_party fltk::fltk)
    eosr_apply_warnings(eosr_party_view)

    # On Linux the command line stays apart, because this one needs the libraries of a desktop to start.
    if(WIN32)
        target_sources(eosr_companion PRIVATE src/platform/console_win32.cpp)
        target_compile_definitions(eosr_companion PRIVATE EOSR_COMPANION_WINDOW=1)
        target_link_libraries(eosr_companion PRIVATE eosr_party_view)
        set_target_properties(eosr_companion PROPERTIES WIN32_EXECUTABLE ON)
    else()
        add_executable(eosr_companion_window src/companion/window_main.cpp)
        target_link_libraries(eosr_companion_window PRIVATE eosr_party_view)
        set_target_properties(eosr_companion_window PROPERTIES
            OUTPUT_NAME "eos-reimagined-companion" SKIP_BUILD_RPATH ON INSTALL_RPATH "")
        eosr_self_contained(eosr_companion_window)
        eosr_apply_warnings(eosr_companion_window)
    endif()

    add_library(eosr_manager_core STATIC
        src/manager/manager_info.cpp
        src/manager/steam_launch.cpp
        src/manager/vdf.cpp
        src/manager/steam_discovery.cpp
        src/manager/target_inspection.cpp
        src/manager/release_catalog.cpp
        src/manager/manager_state.cpp
        src/manager/state_store.cpp
        src/manager/install_transaction.cpp
        src/manager/configuration_model.cpp
        src/manager/instance_service.cpp
        src/manager/operation_log.cpp
        src/manager/run_service.cpp
        src/manager/ui_policy.cpp
        src/manager/manager_session/manager_session.cpp
        src/manager/manager_session/discovery.cpp
        src/manager/manager_session/handshake.cpp
        src/manager/manager_session/roster.cpp
        src/manager/manager_session/log_transfer.cpp
        src/manager/manager_session/frames.cpp
        src/manager/zip_writer.cpp
    )
    target_include_directories(eosr_manager_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_definitions(eosr_manager_core PRIVATE
        "EOSR_MANAGER_BUILD_ID=\"${EOSR_BUILD_ID}\"")
    # The sealed channel of the mesh without the game's message_router.
    target_link_libraries(eosr_manager_core PUBLIC eosr_manager_files eosr_mesh)
    eosr_apply_warnings(eosr_manager_core)

    add_library(eosr_manager_platform STATIC
        src/manager/launch_service.cpp
        src/platform/manager_runs.cpp)
    if(WIN32)
        target_sources(eosr_manager_platform PRIVATE
            src/platform/proton_paths_win32.cpp
            src/platform/manager_discovery_win32.cpp
            src/platform/manager_runs_win32.cpp
            src/platform/manager_application_win32.cpp)
        target_link_libraries(eosr_manager_platform PUBLIC advapi32 bcrypt shell32 ole32)
    else()
        target_sources(eosr_manager_platform PRIVATE
            src/platform/proton_paths_linux.cpp
            src/platform/manager_discovery_linux.cpp
            src/platform/manager_runs_linux.cpp
            src/platform/manager_application_linux.cpp)
    endif()
    target_include_directories(eosr_manager_platform PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(eosr_manager_platform PUBLIC eosr_manager_core)
    eosr_apply_warnings(eosr_manager_platform)

    if(WIN32)
        add_executable(eosr_manager WIN32
            src/manager/ui/main.cpp
            src/manager/ui/application/application.cpp
            src/manager/ui/application/jobs.cpp
            src/manager/ui/application/games.cpp
            src/manager/ui/application/launch.cpp
            src/manager/ui/application/instances.cpp
            src/manager/ui/application/configuration_dialog.cpp
            src/manager/ui/application/runs.cpp
            src/manager/ui/application/health.cpp
            src/manager/ui/application/session.cpp
            src/manager/ui/application/wizard.cpp)
        set_target_properties(eosr_manager PROPERTIES OUTPUT_NAME "EOSReimaginedManager")
    else()
        add_executable(eosr_manager
            src/manager/ui/main.cpp
            src/manager/ui/application/application.cpp
            src/manager/ui/application/jobs.cpp
            src/manager/ui/application/games.cpp
            src/manager/ui/application/launch.cpp
            src/manager/ui/application/instances.cpp
            src/manager/ui/application/configuration_dialog.cpp
            src/manager/ui/application/runs.cpp
            src/manager/ui/application/health.cpp
            src/manager/ui/application/session.cpp
            src/manager/ui/application/wizard.cpp)
        set_target_properties(eosr_manager PROPERTIES OUTPUT_NAME "eos-reimagined-manager")
    endif()
    target_link_libraries(eosr_manager PRIVATE
        eosr_manager_core
        eosr_manager_platform
        eosr_party_view
    )
    set_target_properties(eosr_manager PROPERTIES SKIP_BUILD_RPATH ON INSTALL_RPATH "")
    eosr_apply_warnings(eosr_manager)

    add_executable(eosr_manager_cli
        src/manager/cli/main.cpp
        src/manager/cli/typed_target.cpp)
    if(WIN32)
        set_target_properties(eosr_manager_cli PROPERTIES OUTPUT_NAME "EOSReimaginedManagerCLI")
    else()
        set_target_properties(eosr_manager_cli PROPERTIES OUTPUT_NAME "eosr-manager-cli")
    endif()
    target_link_libraries(eosr_manager_cli PRIVATE eosr_manager_core eosr_manager_platform)
    eosr_apply_warnings(eosr_manager_cli)

    eosr_self_contained(eosr_manager)
    eosr_self_contained(eosr_manager_cli)

    # No SDK target may depend on the GUI toolkit.
    get_target_property(eosr_core_links eosr_core LINK_LIBRARIES)
    get_target_property(eos_shared_links eos_shared LINK_LIBRARIES)
    get_target_property(eosr_mesh_links eosr_mesh LINK_LIBRARIES)
    get_target_property(eosr_control_links eosr_control LINK_LIBRARIES)
    if("${eosr_core_links};${eos_shared_links};${eosr_mesh_links};${eosr_control_links}" MATCHES "(^|;)fltk(::|;|$)")
        message(FATAL_ERROR "FLTK must not link into the replacement SDK")
    endif()

    # The companion's window works without the SDK and without the right to change a game's files.
    get_target_property(eosr_party_view_links eosr_party_view LINK_LIBRARIES)
    get_target_property(eosr_party_links eosr_party LINK_LIBRARIES)
    get_target_property(eosr_manager_files_links eosr_manager_files LINK_LIBRARIES)
    if("${eosr_party_view_links};${eosr_party_links};${eosr_manager_files_links};${eosr_control_links}"
            MATCHES "eosr_core|eos_shared|eosr_manager_(core|platform)")
        message(FATAL_ERROR "The companion must not link the SDK or the manager's installer")
    endif()
endif()

if(BUILD_TESTING)
    enable_testing()
    add_subdirectory(tests)
endif()
